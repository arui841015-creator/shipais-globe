/*
 * shipais_net.c —— 设备端数据链路
 *
 * 三条链路，全部跑在一个后台任务里（绝不阻塞 LVGL 线程）：
 *   ① 发现：UDP 广播到 255.255.255.255:8766（同时试一次子网广播），中继回
 *      "SHIPAIS-RELAY 1 <httpPort>"，于是设备知道该往哪台机器要数据。
 *   ② 船位：GET /ships?lat&lon&span&sync=N → 32B 头 + N×20B 定长记录，
 *      直接按偏移读，不做 JSON 反序列化（见 docs/RELAY-PROTOCOL.md）。
 *   ③ 档案：GET /vessel?mmsi=… → JSON，只在点了某艘船时拉一次。
 *
 * 线程模型（重要）：
 *   · 本任务写「备用缓冲」，写完在临界区里把发布指针切过去；LVGL 线程只在
 *     临界区里读指针与计数。于是 UI 永远看到一整份自洽的快照，不会撕裂。
 *   · 请求是「置标志」而不是直接发：拖动时 UI 每秒可能请求十几次，任务侧按
 *     800ms 去抖 + 合并，中继不会被刷。
 */

#include "shipais_net.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"

#include "esp_err.h"
#include "esp_heap_caps.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_wifi.h"

#include "esp_netif.h"
#include "lwip/inet.h"
#include "lwip/sockets.h"

#include "cJSON.h"
#include "nvs.h"
#include "sdgoods_wifi.h"

static const char *TAG = "shipais-net";

#define DISCO_PORT      8766
#define HTTP_PORT_DEF   8765
#define NVS_NS          "shipais_net"
#define NVS_KEY_HOST    "host"
#define NVS_KEY_PORT    "port"

#define RX_CAP          (160 * 1024)   /* 50° 视野实测可达 5200 艘 / 105KB */
#define MARK_CAP        SHIPAIS_NET_MAX_SHIPS
#define REQ_DEBOUNCE_US (800 * 1000)
#define REFRESH_US      (60LL * 1000 * 1000)

/* ---- 发布出去的快照（双缓冲，临界区里只切指针） ---- */
static portMUX_TYPE s_mux = portMUX_INITIALIZER_UNLOCKED;
static shipais_ship_t *s_buf[2];
static int s_buf_idx;
static volatile const shipais_ship_t *s_pub;
static volatile int s_pub_n;
static volatile int s_coverage;          /* 0..100 */
static volatile bool s_online;
static volatile bool s_snapshot;         /* 本包来自离线快照（协议 flags bit1） */

/* ---- 后台任务状态 ---- */
static char     s_host[32];
static uint16_t s_port = HTTP_PORT_DEF;
static bool     s_host_known;
static bool     s_task_up;
static uint8_t *s_rx;                    /* PSRAM 接收缓冲 */

/* 待办请求（由 UI 置，任务消费） */
static volatile bool  s_req_pending;
static volatile float s_req_lat, s_req_lon, s_req_span;
static volatile int64_t s_req_at;
static int64_t s_last_fetch;
static int64_t s_last_discover;
/* 保温刷新间隔：默认 REFRESH_US(60s)。瓦片还没填满时自动缩短到 2.5s，
 * 好让「转到一片新海域」后船位尽快补出来 —— 否则拖完一次要等一分钟才见船。
 * 判据用 coverage 而不是船数：空旷大洋上本来就是 0 艘船，若按船数缩短间隔会
 * 变成永远 2.5s 一次地空转；而那种地方瓦片很快填满(cov→100)，自然回到 60s。 */
static int64_t s_refresh_us;
static volatile uint32_t s_vessel_want;
static shipais_vessel_t s_vessel;        /* 最近一条档案（单条足够：同一时刻只有一个浮窗） */
static SemaphoreHandle_t s_vessel_lock;

/* ------------------------------------------------------------------ 小工具 */

static void nvs_load_cfg(void)
{
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READONLY, &h) != ESP_OK) {
        return;
    }
    size_t len = sizeof(s_host);
    if (nvs_get_str(h, NVS_KEY_HOST, s_host, &len) == ESP_OK && s_host[0]) {
        uint16_t port = HTTP_PORT_DEF;
        if (nvs_get_u16(h, NVS_KEY_PORT, &port) == ESP_OK && port) {
            s_port = port;
        }
        s_host_known = true;
        ESP_LOGI(TAG, "relay from NVS: %s:%u", s_host, s_port);
    }
    nvs_close(h);
}

static void nvs_save_cfg(const char *host, uint16_t port)
{
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READWRITE, &h) != ESP_OK) {
        return;
    }
    nvs_set_str(h, NVS_KEY_HOST, host);
    nvs_set_u16(h, NVS_KEY_PORT, port);
    nvs_commit(h);
    nvs_close(h);
}

static void set_host(const char *host, uint16_t port)
{
    if (strcmp(host, s_host) == 0 && port == s_port && s_host_known) {
        return;
    }
    strlcpy(s_host, host, sizeof(s_host));
    s_port = port ? port : HTTP_PORT_DEF;
    s_host_known = true;
    nvs_save_cfg(s_host, s_port);
    s_last_fetch = 0;                    /* 换了中继，立刻重拉一次 */
    ESP_LOGI(TAG, "relay discovered: %s:%u", s_host, s_port);
}

/* ------------------------------------------------------------------ 发现 */

/* 广播一次，收到回包就记下对方 IP。
 * 回包格式（中继 server.js 里实现）："SHIPAIS-RELAY 1 <httpPort>" */
static bool discover_once(void)
{
    int sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (sock < 0) {
        return false;
    }
    int yes = 1;
    setsockopt(sock, SOL_SOCKET, SO_BROADCAST, &yes, sizeof(yes));

    struct timeval tv = { .tv_sec = 0, .tv_usec = 350 * 1000 };
    setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

    const char *msg = "SHIPAIS-DISCOVER 1";

    /* 两种目标都发：全局广播（有些 AP 不转发）+ 子网广播（最可靠） */
    struct sockaddr_in dst = { 0 };
    dst.sin_family = AF_INET;
    dst.sin_port = htons(DISCO_PORT);
    dst.sin_addr.s_addr = htonl(INADDR_BROADCAST);
    sendto(sock, msg, strlen(msg), 0, (struct sockaddr *)&dst, sizeof(dst));

    esp_netif_ip_info_t ip;
    if (esp_netif_get_ip_info(esp_netif_get_handle_from_ifkey("WIFI_STA_DEF"), &ip) == ESP_OK
        && ip.ip.addr && ip.netmask.addr) {
        struct sockaddr_in sub = { 0 };
        sub.sin_family = AF_INET;
        sub.sin_port = htons(DISCO_PORT);
        sub.sin_addr.s_addr = (ip.ip.addr & ip.netmask.addr) | ~ip.netmask.addr;
        sendto(sock, msg, strlen(msg), 0, (struct sockaddr *)&sub, sizeof(sub));
    }

    char buf[64];
    struct sockaddr_in from;
    socklen_t flen = sizeof(from);
    const int n = recvfrom(sock, buf, sizeof(buf) - 1, 0, (struct sockaddr *)&from, &flen);
    close(sock);
    if (n <= 0) {
        return false;
    }
    buf[n] = 0;
    if (strncmp(buf, "SHIPAIS-RELAY", 13) != 0) {
        return false;
    }
    int ver = 1;
    unsigned port = HTTP_PORT_DEF;
    (void)sscanf(buf + 13, "%d %u", &ver, &port);
    char ipstr[32];
    snprintf(ipstr, sizeof(ipstr), "%s", inet_ntoa(from.sin_addr));
    set_host(ipstr, (uint16_t)port);
    return true;
}

/* ------------------------------------------------------------------ /ships */

static void publish(shipais_ship_t *buf, int n, int coverage)
{
    taskENTER_CRITICAL(&s_mux);
    s_pub = buf;
    s_pub_n = n;
    s_coverage = coverage;
    taskEXIT_CRITICAL(&s_mux);
}

/* 返回本次拉到的船数；<0 = 失败 */
static int fetch_ships(float lat, float lon, float span)
{
    if (!s_host_known || !s_rx) {
        return -1;
    }
    char url[192];
    snprintf(url, sizeof(url),
             "http://%s:%u/ships?lat=%.3f&lon=%.3f&span=%.1f&sync=6&max=%d",
             s_host, s_port, lat, lon, span, MARK_CAP);

    esp_http_client_config_t cfg = {
        .url = url,
        .timeout_ms = 6000,
        .buffer_size = 1024,
        .buffer_size_tx = 512,
        .disable_auto_redirect = true,
    };
    esp_http_client_handle_t cli = esp_http_client_init(&cfg);
    if (!cli) {
        return -1;
    }
    const int64_t t0 = esp_timer_get_time();
    int total = -1;
    int cov = 0;
    int n_ships = -1;

    if (esp_http_client_open(cli, 0) == ESP_OK &&
        esp_http_client_fetch_headers(cli) >= 0) {
        const int status = esp_http_client_get_status_code(cli);
        int got = 0;
        while (got < RX_CAP) {
            const int r = esp_http_client_read(cli, (char *)s_rx + got, RX_CAP - got);
            if (r <= 0) {
                break;
            }
            got += r;
        }
        total = got;

        /* 瓦片进度直接读**回包协议头**（u16 @12 tilesTotal / @14 tilesReady），
         * 不再依赖 HTTP 响应头 X-Tiles —— 实测 esp_http_client_get_header() 在这条
         * 路径上拿不到值（设备端 cov 一直是 0%），而协议头本来就有这两个字段，
         * 少一次字符串解析、也少一处跨层耦合。
         * 语义：这是「这一屏的瓦片填了多少」，不是「这里没船」。 */
        if (got >= 32) {
            const int all   = (int)(s_rx[12] | (s_rx[13] << 8));
            const int ready = (int)(s_rx[14] | (s_rx[15] << 8));
            if (all > 0) {
                cov = (ready * 100) / all;
                if (ready > 0 && cov == 0) {
                    cov = 1;            /* 有一片算 1%，别显示成「没数据」 */
                }
                if (cov > 100) {
                    cov = 100;
                }
            }
        }

        const uint8_t *p = s_rx;
        /* 魔数在包线里是 u32 小端写出去的，字节序为 'S','I','A','S'（文档里写作 "SAIS"）。
         * 两种拼法都收，避免以后中继换成大端写入时设备端静默不认。 */
        const bool magic_ok = (memcmp(p, "SIAS", 4) == 0 || memcmp(p, "SAIS", 4) == 0);
        if (status == 200 && got >= 32 && magic_ok && p[4] == 1) {
            int count = (int)(p[6] | (p[7] << 8));
            if (count > MARK_CAP) {
                count = MARK_CAP;
            }
            if (32 + count * 20 > got) {
                count = (got - 32) / 20;   /* 截断保护：只认完整记录 */
            }
            shipais_ship_t *dst = s_buf[s_buf_idx ^ 1];
            for (int i = 0; i < count; i++) {
                const uint8_t *r = p + 32 + i * 20;
                shipais_ship_t *d = &dst[i];
                memcpy(&d->mmsi, r + 0, 4);
                memcpy(&d->latE7, r + 4, 4);
                memcpy(&d->lonE7, r + 8, 4);
                memcpy(&d->sogE1, r + 12, 2);
                memcpy(&d->cogE1, r + 14, 2);
                d->hdg = r[16];
                d->type = r[17];
                d->navstat = r[18];
                d->age15 = r[19];
            }
            s_buf_idx ^= 1;
            /* flags: bit0 截断 / bit1 含过期瓦片（离线快照恒置位）/ bit2 部分瓦片失败。
             * 只关心 bit1：状态栏据此显示 SNAP，避免把历史快照当成实时数据。 */
            s_snapshot = (p[5] & 0x02) != 0;
            publish(dst, count, cov);
            n_ships = count;
            /* 瓦片没填满 → 下一轮 2.5s 后就补；填满了 → 回到 60s 保温 */
            s_refresh_us = (cov < 60) ? 2500 * 1000 : REFRESH_US;
        } else {
            ESP_LOGW(TAG, "ships: status=%d bytes=%d magic=%02x%02x%02x%02x v=%d",
                     status, got, p[0], p[1], p[2], p[3], p[4]);
        }
    } else {
        ESP_LOGW(TAG, "ships: open failed (%s:%u)", s_host, s_port);
        s_host_known = false;             /* 下轮重新发现 */
    }
    esp_http_client_close(cli);
    esp_http_client_cleanup(cli);

    if (n_ships >= 0) {
        ESP_LOGI(TAG, "ships: %d ships, cov %d%%, %d bytes in %lld ms",
                 n_ships, cov, total, (esp_timer_get_time() - t0) / 1000);
    }
    return n_ships;
}

/* ------------------------------------------------------------------ /vessel */

static void fetch_vessel(uint32_t mmsi)
{
    if (!s_host_known) {
        return;
    }
    char url[128];
    snprintf(url, sizeof(url), "http://%s:%u/vessel?mmsi=%lu",
             s_host, s_port, (unsigned long)mmsi);

    esp_http_client_config_t cfg = { .url = url, .timeout_ms = 5000, .buffer_size = 1024 };
    esp_http_client_handle_t cli = esp_http_client_init(&cfg);
    if (!cli) {
        return;
    }

    char *json = heap_caps_malloc(3072, MALLOC_CAP_SPIRAM);
    if (!json) {
        esp_http_client_cleanup(cli);
        return;
    }
    int got = 0;
    if (esp_http_client_open(cli, 0) == ESP_OK &&
        esp_http_client_fetch_headers(cli) >= 0) {
        while (got < 3071) {
            const int r = esp_http_client_read(cli, json + got, 3071 - got);
            if (r <= 0) {
                break;
            }
            got += r;
        }
    }
    json[got] = 0;
    esp_http_client_close(cli);
    esp_http_client_cleanup(cli);

    shipais_vessel_t v = { .mmsi = mmsi, .ready = true, .length = -1, .dwt = -1 };
    cJSON *root = (got > 0) ? cJSON_Parse(json) : NULL;
    heap_caps_free(json);
    if (!root) {
        ESP_LOGW(TAG, "vessel %lu: no/invalid json (%d bytes)", (unsigned long)mmsi, got);
    } else {
        const cJSON *item = NULL;
        const char *cn = NULL, *en = NULL;
        if ((item = cJSON_GetObjectItem(root, "nameCn")) && cJSON_IsString(item)) cn = item->valuestring;
        if ((item = cJSON_GetObjectItem(root, "nameEn")) && cJSON_IsString(item)) en = item->valuestring;
        if ((item = cJSON_GetObjectItem(root, "name")) && cJSON_IsString(item) && !cn && !en) cn = item->valuestring;
        snprintf(v.name, sizeof(v.name), "%s", (cn && cn[0]) ? cn : ((en && en[0]) ? en : ""));
        if ((item = cJSON_GetObjectItem(root, "typeName")) && cJSON_IsString(item)) {
            snprintf(v.type_name, sizeof(v.type_name), "%s", item->valuestring);
        }
        if ((item = cJSON_GetObjectItem(root, "flag")) && cJSON_IsString(item)) {
            snprintf(v.flag, sizeof(v.flag), "%s", item->valuestring);
        }
        if ((item = cJSON_GetObjectItem(root, "length")) && cJSON_IsNumber(item)) {
            v.length = (int32_t)item->valuedouble;
        }
        cJSON_Delete(root);
    }

    if (s_vessel_lock) {
        xSemaphoreTake(s_vessel_lock, portMAX_DELAY);
        s_vessel = v;
        xSemaphoreGive(s_vessel_lock);
    }
    ESP_LOGI(TAG, "vessel %lu: \"%s\" %s", (unsigned long)mmsi, v.name, v.type_name);
}

/* ------------------------------------------------------------------ 任务 */

static void net_task(void *arg)
{
    (void)arg;
    for (;;) {
        const int64_t now = esp_timer_get_time();
        const bool linked = (sdgoods_wifi_state() == SDGOODS_WIFI_ST_CONNECTED);

        if (!linked) {
            if (s_online) {
                s_online = false;
                publish(s_buf[s_buf_idx], 0, 0);
            }
            vTaskDelay(pdMS_TO_TICKS(400));
            continue;
        }

        if (!s_host_known && now - s_last_discover > 3LL * 1000 * 1000) {
            s_last_discover = now;
            if (discover_once()) {
                ESP_LOGI(TAG, "relay found via broadcast");
            }
        }

        if (s_host_known) {
            /* ① 用户要求的视野（拖动松手 / 开机 / 切档） */
            if (s_req_pending && now - s_req_at > REQ_DEBOUNCE_US &&
                now - s_last_fetch > 500 * 1000) {
                s_req_pending = false;
                float lat = s_req_lat, lon = s_req_lon, span = s_req_span;
                s_online = (fetch_ships(lat, lon, span) >= 0);
                s_last_fetch = esp_timer_get_time();
            } else if (now - s_last_fetch > s_refresh_us) {
                /* ② 静止保温刷新（间隔自适应，见 s_refresh_us 的注释） */
                s_online = (fetch_ships(s_req_lat, s_req_lon, s_req_span) >= 0);
                s_last_fetch = esp_timer_get_time();
            }

            /* ③ 单船档案 */
            const uint32_t want = s_vessel_want;
            if (want) {
                s_vessel_want = 0;
                fetch_vessel(want);
            }
        }

        /* 断链判定：只有在「远超一个刷新周期都没成功过」时才判离线。
         * 🔴 阈值必须大于 REFRESH_US(60s)。原来写的是 15s，而保温刷新 60s 一次，
         *    于是每个周期里有 45 秒把在线判成离线 —— 状态栏在 "N SHIPS" 和
         *    "NO RELAY" 之间反复横跳（2026-11-26 真机截图复现）。 */
        if (s_online && now - s_last_fetch > 2 * REFRESH_US) {
            s_online = false;
        }

        /* 100ms 的节拍：足够跟手，又不至于空转烧 CPU */
        vTaskDelay(pdMS_TO_TICKS(100));
    }
}

/* ------------------------------------------------------------------ 对外 */

void shipais_net_start(void)
{
    if (s_task_up) {
        return;
    }
    s_buf[0] = heap_caps_malloc(MARK_CAP * sizeof(shipais_ship_t), MALLOC_CAP_SPIRAM);
    s_buf[1] = heap_caps_malloc(MARK_CAP * sizeof(shipais_ship_t), MALLOC_CAP_SPIRAM);
    s_rx     = heap_caps_malloc(RX_CAP, MALLOC_CAP_SPIRAM);
    s_vessel_lock = xSemaphoreCreateMutex();
    if (!s_buf[0] || !s_buf[1] || !s_rx || !s_vessel_lock) {
        ESP_LOGE(TAG, "PSRAM alloc failed (2x%u + %u)",
                 (unsigned)(MARK_CAP * sizeof(shipais_ship_t)), (unsigned)RX_CAP);
        return;
    }
    publish(s_buf[0], 0, 0);
    nvs_load_cfg();
    s_req_lat = 26.6f;
    s_req_lon = 56.5f;
    s_req_span = 50.0f;
    s_refresh_us = REFRESH_US;
    s_task_up = true;
    /* 栈 6KB：HTTP 客户端 + TLS 用不到（纯 http），6KB 留足余量。
     * 优先级 4 < LVGL 任务，抢不到 CPU 时就让界面先跑。 */
    xTaskCreate(net_task, "shipais_net", 6144, NULL, 4, NULL);
    ESP_LOGI(TAG, "task started (rx %u KB, marks %d x %u B)",
             (unsigned)(RX_CAP / 1024), MARK_CAP, (unsigned)sizeof(shipais_ship_t));
}

void shipais_net_request(float lat, float lon, float span)
{
    s_req_lat = lat;
    s_req_lon = lon;
    s_req_span = span;
    s_req_at = esp_timer_get_time();
    s_req_pending = true;
}

const shipais_ship_t *shipais_net_ships(int *n)
{
    const shipais_ship_t *p;
    int cnt;
    taskENTER_CRITICAL(&s_mux);
    /* s_pub 是 volatile（会被另一个任务在临界区里改写）；这里显式去掉限定符，
     * 因为返回值是「给调用方看的快照指针」，调用方只读不写。 */
    p = (const shipais_ship_t *)s_pub;
    cnt = s_pub_n;
    taskEXIT_CRITICAL(&s_mux);
    if (n) {
        *n = cnt;
    }
    return p;
}

int shipais_net_coverage(void)
{
    return s_coverage;
}

bool shipais_net_online(void)
{
    return s_online;
}

bool shipais_net_snapshot(void)
{
    return s_snapshot;
}

const char *shipais_net_host(void)
{
    return s_host_known ? s_host : "";
}

void shipais_net_request_vessel(uint32_t mmsi)
{
    s_vessel_want = mmsi;
}

bool shipais_net_vessel(uint32_t mmsi, shipais_vessel_t *out)
{
    if (!s_vessel_lock) {
        return false;
    }
    bool ok = false;
    xSemaphoreTake(s_vessel_lock, portMAX_DELAY);
    if (s_vessel.ready && s_vessel.mmsi == mmsi) {
        *out = s_vessel;
        ok = true;
    }
    xSemaphoreGive(s_vessel_lock);
    return ok;
}

void shipais_net_log_status(void)
{
    int n = 0;
    (void)shipais_net_ships(&n);
    ESP_LOGI(TAG, "online=%d host=%s:%u ships=%d cov=%d%% online_wifi=%d",
             (int)s_online, s_host_known ? s_host : "-", s_port, n,
             s_coverage, (int)sdgoods_wifi_state());
}
