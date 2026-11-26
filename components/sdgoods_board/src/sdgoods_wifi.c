/*
 * 谷仓共创计划 · 谷仓 SDGOODS 开放平台基础工程
 * 平台层（板级支持包 BSP）
 * https://github.com/SDGOODS/SDGOODS-ESP32S3
 *
 * Copyright (c) 2026 深圳希德创新网络有限公司 (SDGOODS)
 * 「谷仓共创计划」与「谷仓 SDGOODS 开放平台」项目、谷仓次元屏（谷仓电子徽章）设备，
 *   以及本基础代码的著作权与相关权利，均归深圳希德创新网络有限公司所有。
 * SPDX-License-Identifier: Apache-2.0
 *
 * 本文件属于平台层，以 Apache-2.0 发布：可自由商用、可闭源分发，
 * 只需保留本声明并携带 NOTICE 文件。详见 LICENSING.md。
 */

#include "sdgoods_wifi.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "esp_check.h"
#include "esp_event.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "nvs.h"
#include "nvs_flash.h"

static const char *TAG = "sdgoods_wifi";
static bool s_ready;

/* ============================ 配网：状态与凭据 ============================ */

#define WIFI_NVS_NS   "sdg_wifi"
#define WIFI_NVS_SSID "ssid"
#define WIFI_NVS_PASS "pass"

/* 自动重连次数与退避间隔。为什么是「有上限」而不是无限重试：
 *   无限重试时界面永远停在「正在连接」，用户以为在转圈其实 AP 早就不在了。
 *   5 次（合计约 60 秒）覆盖「路由器刚重启 / 用户刚从远处走近」这类短暂不可达，
 *   之后明确落到 FAILED，界面能给出「重试」按钮 —— 把决定权交回用户。
 *   ⚠️ 密码类错误根本不进这条路径（见 reason_is_auth_fail），否则用户要先干等
 *   一分钟才看到「密码错误」，而原因在第一帧就已经确定了。 */
#define WIFI_RETRY_MAX 5
static const uint32_t k_retry_delay_ms[WIFI_RETRY_MAX] = {2000, 4000, 8000, 16000, 30000};

/* 跨线程访问保护：事件回调跑在 wifi 任务上，getter/connect 跑在 LVGL 任务上。
 * 只用来护「字符串拷贝 + 状态字」这几条极短的临界区，
 * **绝不在临界区里调 esp_wifi_* / nvs_* / esp_timer_***（会阻塞事件任务）。 */
static portMUX_TYPE s_mux = portMUX_INITIALIZER_UNLOCKED;

static volatile sdgoods_wifi_state_t s_state = SDGOODS_WIFI_ST_IDLE;
static volatile int  s_reason;
static char s_want_ssid[SDGOODS_WIFI_NAME_MAX + 1];   /* 目标 SSID（正在连或已连上） */
static char s_want_pass[SDGOODS_WIFI_PASS_MAX];       /* 目标密码（只在 connect 时用） */
static char s_saved_ssid[SDGOODS_WIFI_NAME_MAX + 1];  /* NVS 里记住的 SSID */
static int  s_retry;                                  /* 已重试次数 */
static bool s_user_off;                               /* 用户主动断开：抑制自动重连 */
static bool s_abort;                                  /* 连接超时后主动放弃：下一次 DISCONNECTED 不要重连 */
static esp_timer_handle_t s_retry_timer;
static esp_timer_handle_t s_deadline_timer;
static bool s_evt_bound;
/* 射频是否已 esp_wifi_start()。init 与 start 拆开（2026-11-21 掉电排查）：
 * 没有凭据时 start 出来的是一块**空转的射频** —— 未关联任何 AP 就没有 DTIM 节拍可对齐，
 * 省电逻辑无从下手，待机电流白白多出二三十 mA（实测 21 小时掉 34% 的主因）。
 * 改成「有凭据才点火，其余按需」（扫描页 / 手动连接 / 回连都会先把射频拉起来）。 */
static bool s_started;

/* 定义在文件后半段（要复用到 apply_tx_power 与 s_ready），这里先声明。 */
static esp_err_t radio_up(void);

/* 慢通道等待期把射频熄火（见 arm_slow_retry 的 ③）。 */
static esp_timer_handle_t s_park_timer;
static void park_cb(void *arg)
{
    (void)arg;
    if (s_state == SDGOODS_WIFI_ST_CONNECTED) {
        return;                       /* 这 1 s 内居然连上了，别熄 */
    }
    (void)sdgoods_wifi_radio_hold(false);
}

/* 这些原因码说明「凭据/握手」本身不对，重试也只是再错一次 —— 直接判失败，
 * 让界面立刻显示「密码错误」。取值来自 IDF wifi_err_reason_t。 */
static bool reason_is_auth_fail(int reason)
{
    switch (reason) {
    case WIFI_REASON_AUTH_EXPIRE:             /* 2   —— 本板压低功率前的经典症状 */
    case WIFI_REASON_AUTH_FAIL:               /* 202 */
    case WIFI_REASON_4WAY_HANDSHAKE_TIMEOUT:  /* 15  */
    case WIFI_REASON_HANDSHAKE_TIMEOUT:       /* 204 */
    case WIFI_REASON_MIC_FAILURE:             /* 14  */
    case WIFI_REASON_802_1X_AUTH_FAILED:      /* 23  */
        return true;
    default:
        return false;
    }
}

static void cred_load(void)
{
    nvs_handle_t h;
    if (nvs_open(WIFI_NVS_NS, NVS_READONLY, &h) != ESP_OK) {
        s_saved_ssid[0] = 0;
        return;
    }
    size_t len = sizeof(s_saved_ssid);
    if (nvs_get_str(h, WIFI_NVS_SSID, s_saved_ssid, &len) != ESP_OK) {
        s_saved_ssid[0] = 0;
    }
    nvs_close(h);
}

/* 读回上次成功连上时的密码。返回 "" 表示没有（或读失败，按开放网络处理）——
 * 与 esp_wifi 的行为一致：空密码就是去连开放 AP。 */
static void cred_load_pass(char *out, size_t n)
{
    if (!out || n == 0) {
        return;
    }
    out[0] = 0;
    nvs_handle_t h;
    if (nvs_open(WIFI_NVS_NS, NVS_READONLY, &h) != ESP_OK) {
        return;
    }
    size_t len = n;
    (void)nvs_get_str(h, WIFI_NVS_PASS, out, &len);
    nvs_close(h);
}

static void cred_save(const char *ssid, const char *pass)
{
    nvs_handle_t h;
    esp_err_t err = nvs_open(WIFI_NVS_NS, NVS_READWRITE, &h);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "cred save: nvs_open failed: %s", esp_err_to_name(err));
        return;
    }
    err = nvs_set_str(h, WIFI_NVS_SSID, ssid);
    if (err == ESP_OK) {
        err = nvs_set_str(h, WIFI_NVS_PASS, pass ? pass : "");
    }
    if (err == ESP_OK) {
        err = nvs_commit(h);
    }
    nvs_close(h);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "cred save failed: %s", esp_err_to_name(err));
        return;
    }
    strlcpy(s_saved_ssid, ssid, sizeof(s_saved_ssid));
    ESP_LOGI(TAG, "cred saved for '%s'", ssid);
}

static void cred_erase(void)
{
    nvs_handle_t h;
    if (nvs_open(WIFI_NVS_NS, NVS_READWRITE, &h) != ESP_OK) {
        return;
    }
    nvs_erase_key(h, WIFI_NVS_SSID);
    nvs_erase_key(h, WIFI_NVS_PASS);
    nvs_commit(h);
    nvs_close(h);
    s_saved_ssid[0] = 0;
    ESP_LOGI(TAG, "cred erased");
}

/* 「关联上了但迟迟拿不到 IP」的兜底。
 *
 * 为什么必须有：家电类设备、配网用的临时 AP 经常**只给关联、不开 DHCP**。
 * 这种情况驱动不会报错 —— 它一直停在「已关联、等 IP」，于是界面永远转圈，
 * 用户只会觉得「卡死了」。实测现场：某开放 AP 关联 3 秒内拿到 IP（正常），
 * 而另一个同类 AP 一直不给，30 秒后界面仍然在转。
 * 超时后主动断开并把原因记成 SDGOODS_WIFI_REASON_TIMEOUT，
 * 界面就能明确说「连接超时」而不是无限等待。 */
/* 「放弃」之后的一条慢恢复通道。
 *
 * 为什么需要：AUTH_EXPIRE(2) / 25s 拿不到 IP 这类失败**可能只是 AP 侧一瞬间的事**
 * （实测同一台路由器：上一分钟 reason=2，下一分钟正常拿到 IP）。原来失败即终局，
 * 设备会一直离线，只有人跑到 WIFI 页点「重试」才回来 —— 对「任务状态」这种
 * 靠网络推送的页面等于功能静默失效。
 * 所以终局失败后挂一条慢重试：不打扰用户，也不需要用户操作。
 * 密码真错时同样适用：隔一会儿试一次，直到用户把密码改对为止。
 *
 * 🔴 2026-11-21 掉电根因就在这条通道的**旧参数**上：固定 60 s 重试 + 每轮先等
 *    25000 ms 连接超时，而射频全程开着（未关联状态下没有 DTIM 可对齐，省电逻辑
 *    基本失效）。实测现场 = 已保存热点「yongganzhe」不在范围（reason=201）⇒
 *    每 85 s 里有 25 s 在满功率尝试关联，占空比 ~30%，一天能把电池烧干。
 *    三处修正（都与「掉电快」直接对应）：
 *      ① 201（周边没有这个 AP）**不再等 25 s 超时**，立刻判失败转慢通道
 *         —— 等一个不可能来的 IP 是纯粹的浪费；
 *      ② 慢重试改成指数退避 60→120→300→600→1800 s（上限 30 分钟）；
 *      ③ 慢通道等待期间**把射频熄火**（未关联的射频空转就要二三十 mA，
 *         而这段时间本来什么事都没有），到点再点火。 */
static const uint32_t k_slow_delay_ms[] = {60000u, 120000u, 300000u, 600000u, 1800000u};
#define WIFI_SLOW_STEP_MAX (int)(sizeof(k_slow_delay_ms) / sizeof(k_slow_delay_ms[0]) - 1)
static int s_slow_step;                 /* 已用过的退避档位，连上后清零 */

static void arm_slow_retry(void)
{
    if (s_user_off || !s_retry_timer) {
        return;
    }
    char ssid[SDGOODS_WIFI_NAME_MAX + 1];
    portENTER_CRITICAL(&s_mux);
    strlcpy(ssid, s_want_ssid, sizeof(ssid));
    portEXIT_CRITICAL(&s_mux);
    if (!ssid[0]) {
        return;                 /* 没有目标凭据就别空转 */
    }
    const int step = s_slow_step > WIFI_SLOW_STEP_MAX ? WIFI_SLOW_STEP_MAX : s_slow_step;
    const uint32_t ms = k_slow_delay_ms[step];
    if (s_slow_step < WIFI_SLOW_STEP_MAX) {
        s_slow_step++;
    }
    s_retry = 0;                /* 下一轮重新从 2s 退避开始 */
    esp_timer_stop(s_retry_timer);
    esp_timer_start_once(s_retry_timer, (uint64_t)ms * 1000ull);
    /* 等待期熄火：不在这里（WiFi 事件任务上下文）直接调 esp_wifi_stop —— 那是阻塞
     * 调用，在事件任务里做容易和驱动自身互相等。改成挂一个 1 s 的定时器，回调跑在
     * esp_timer 任务里，熄火是安全的；这 1 s 也留给"最后一次断开"收尾。 */
    if (s_park_timer) {
        esp_timer_stop(s_park_timer);
        esp_timer_start_once(s_park_timer, 1000000ull);
    }
    ESP_LOGW(TAG, "will retry '%s' in %u s (slow re-arm, radio parks meanwhile)",
             ssid, (unsigned)(ms / 1000u));
}

static void deadline_cb(void *arg)
{
    (void)arg;
    if (s_state == SDGOODS_WIFI_ST_CONNECTED) {
        return;
    }
    ESP_LOGW(TAG, "connect timeout (%d ms) without ip -> giving up",
             SDGOODS_WIFI_CONNECT_TIMEOUT_MS);
    s_abort = true;             /* 接下来的 DISCONNECTED 按「超时」处理，不要重连 */
    (void)esp_wifi_disconnect();
    s_state = SDGOODS_WIFI_ST_FAILED;
    s_reason = SDGOODS_WIFI_REASON_TIMEOUT;
    arm_slow_retry();
}

static void retry_cb(void *arg)
{
    (void)arg;
    if (s_user_off) {
        return;
    }
    if (s_state == SDGOODS_WIFI_ST_CONNECTED) {
        return;   /* 定时器到点前已经连上了 */
    }
    char ssid[SDGOODS_WIFI_NAME_MAX + 1];
    portENTER_CRITICAL(&s_mux);
    strlcpy(ssid, s_want_ssid, sizeof(ssid));
    portEXIT_CRITICAL(&s_mux);
    if (!ssid[0]) {
        return;
    }
    /* 慢通道等待期射频是熄火的（省电），到点先点火。
     * 注意：`esp_wifi_stop()` 会丢掉 station 的 SSID/密码配置，所以这里不能直接
     * 裸调 esp_wifi_connect()（会返回 ESP_ERR_WIFI_SSID），要走完整 connect
     * 把凭据重新设进去；connect 自己也会 radio_up。 */
    if (!s_started) {
        char pass[SDGOODS_WIFI_PASS_MAX];
        cred_load_pass(pass, sizeof(pass));
        ESP_LOGI(TAG, "retry: radio was parked, powering up and reconnecting '%s'", ssid);
        (void)sdgoods_wifi_connect(ssid, pass);
        return;
    }
    /* 射频被别的模块停掉时（录音静噪 esp_wifi_stop）这里会返回 NOT_STARTED，
     * 属正常：音频那边恢复射频会再发一次 STA_START，事件里会自己接回去。 */
    esp_err_t err = esp_wifi_connect();
    if (err == ESP_OK) {
        s_state = SDGOODS_WIFI_ST_CONNECTING;   /* 慢重试也要让界面/主页点跟着变 */
    }
    ESP_LOGI(TAG, "retry connect '%s' -> %s", ssid, esp_err_to_name(err));
}

/* ============================ 事件处理 ============================ */

static void wifi_event_handler(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    (void)arg;

    if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        s_retry = 0;
        s_slow_step = 0;        /* 连上了，下次再掉线重新从 60 s 起退避 */
        s_reason = 0;
        s_state = SDGOODS_WIFI_ST_CONNECTED;
        if (s_retry_timer) {
            esp_timer_stop(s_retry_timer);
        }
        if (s_deadline_timer) {
            esp_timer_stop(s_deadline_timer);
        }
        /* 只有真正拿到 IP 才落盘：密码错不会覆盖掉上一次能用的记录。 */
        char ssid[SDGOODS_WIFI_NAME_MAX + 1], pass[SDGOODS_WIFI_PASS_MAX];
        portENTER_CRITICAL(&s_mux);
        strlcpy(ssid, s_want_ssid, sizeof(ssid));
        strlcpy(pass, s_want_pass, sizeof(pass));
        portEXIT_CRITICAL(&s_mux);
        ESP_LOGI(TAG, "got ip, ssid='%s' ip='%s'", ssid, sdgoods_wifi_sta_ip());
        if (ssid[0]) {
            cred_save(ssid, pass);
        }
        return;
    }

    if (base != WIFI_EVENT) {
        return;
    }

    switch (id) {
    case WIFI_EVENT_STA_START: {
        /* 射频每 start 一次都会发这一帧。音频录制的静噪路径是 esp_wifi_stop →
         * esp_wifi_start，回来时必须自己接回去，否则「录一次音就断网」。
         * 这里直接重连，比等重连定时器（可能已退避到 30 秒）快得多。 */
        char ssid[SDGOODS_WIFI_NAME_MAX + 1];
        portENTER_CRITICAL(&s_mux);
        strlcpy(ssid, s_want_ssid, sizeof(ssid));
        portEXIT_CRITICAL(&s_mux);
        /* 🔴 必须排除 CONNECTING：`sdgoods_wifi_connect()` 是先 radio_up 再
         *    set_config 的，radio_up 触发的这一帧如果抢先 esp_wifi_connect()，
         *    随后的 set_config 就会撞上 "sta is connecting" 报
         *    ESP_ERR_WIFI_STATE（2026-11-21 真机日志里就是这么出现的）。
         *    正在显式连接时让 connect() 自己走完，这里别插手。 */
        if (ssid[0] && !s_user_off && s_state != SDGOODS_WIFI_ST_CONNECTED &&
            s_state != SDGOODS_WIFI_ST_CONNECTING) {
            ESP_LOGI(TAG, "sta start: reconnect to '%s'", ssid);
            esp_wifi_connect();
        }
        break;
    }

    case WIFI_EVENT_STA_CONNECTED:
        /* 关联成功但还没 IP：界面文案应是「正在连接」而不是「已连接」。 */
        ESP_LOGI(TAG, "sta associated, waiting for ip");
        s_state = SDGOODS_WIFI_ST_CONNECTING;
        break;

    case WIFI_EVENT_STA_DISCONNECTED: {
        const wifi_event_sta_disconnected_t *d = (const wifi_event_sta_disconnected_t *)data;
        const int reason = d ? (int)d->reason : 0;
        s_reason = reason;

        if (s_abort) {
            /* 是 deadline_cb 主动断的：原因已经定性为「超时」，别被驱动的 reason 覆盖。 */
            s_abort = false;
            s_reason = SDGOODS_WIFI_REASON_TIMEOUT;
            s_state = SDGOODS_WIFI_ST_FAILED;
            ESP_LOGW(TAG, "disconnect after timeout (reason=%d) -> failed", reason);
            break;
        }

        char ssid[SDGOODS_WIFI_NAME_MAX + 1];
        portENTER_CRITICAL(&s_mux);
        strlcpy(ssid, s_want_ssid, sizeof(ssid));
        portEXIT_CRITICAL(&s_mux);

        if (s_user_off || !ssid[0]) {
            ESP_LOGI(TAG, "disconnected (reason=%d), not reconnecting", reason);
            s_state = SDGOODS_WIFI_ST_IDLE;
            break;
        }

        if (reason_is_auth_fail(reason)) {
            ESP_LOGW(TAG, "connect '%s' failed: auth/handshake (reason=%d)", ssid, reason);
            s_state = SDGOODS_WIFI_ST_FAILED;
            arm_slow_retry();   /* 界面上立刻判失败，但别让设备就此永久离线 */
            break;
        }

        /* 201 = NO_AP_FOUND：周边根本没有这个 AP（设备被拿走了 / 路由器关了）。
         * 这和「密码错」「握手抖动」是两回事 —— 再等 25 s 拿 IP 也是白等，
         * 只会让射频多满功率跑 25 s。直接判失败，进慢通道（指数退避 + 熄火）。 */
        if (reason == WIFI_REASON_NO_AP_FOUND) {
            if (s_deadline_timer) {
                esp_timer_stop(s_deadline_timer);
            }
            ESP_LOGW(TAG, "connect '%s': AP not found (201) -> back off", ssid);
            s_state = SDGOODS_WIFI_ST_FAILED;
            arm_slow_retry();
            break;
        }

        if (s_retry < WIFI_RETRY_MAX) {
            const uint32_t ms = k_retry_delay_ms[s_retry];
            s_retry++;
            ESP_LOGW(TAG, "disconnected (reason=%d), retry %d/%d in %u ms",
                     reason, s_retry, WIFI_RETRY_MAX, (unsigned)ms);
            if (s_retry_timer) {
                esp_timer_stop(s_retry_timer);
                esp_timer_start_once(s_retry_timer, (uint64_t)ms * 1000ull);
            }
            s_state = SDGOODS_WIFI_ST_CONNECTING;
        } else {
            ESP_LOGW(TAG, "disconnected (reason=%d): giving up after %d retries",
                     reason, WIFI_RETRY_MAX);
            s_state = SDGOODS_WIFI_ST_FAILED;
            arm_slow_retry();
        }
        break;
    }

    default:
        break;
    }
}

/* ============================ init ============================ */

esp_err_t sdgoods_wifi_init(void)
{
    if (s_ready) {
        return ESP_OK;
    }

    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        err = nvs_flash_init();
    }
    ESP_RETURN_ON_ERROR(err, TAG, "nvs");
    ESP_RETURN_ON_ERROR(esp_netif_init(), TAG, "netif");
    ESP_RETURN_ON_ERROR(esp_event_loop_create_default(), TAG, "event");
    esp_netif_create_default_wifi_sta();

    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_RETURN_ON_ERROR(esp_wifi_init(&cfg), TAG, "wifi_init");
    ESP_RETURN_ON_ERROR(esp_wifi_set_mode(WIFI_MODE_STA), TAG, "mode");
    /* 事件与重连定时器要在 esp_wifi_start() **之前**挂好：
     * start 会立刻发 STA_START，挂晚了就漏掉第一次（音频恢复射频那次也走这条路）。 */
    if (!s_evt_bound) {
        ESP_RETURN_ON_ERROR(esp_event_handler_instance_register(
                                WIFI_EVENT, ESP_EVENT_ANY_ID, wifi_event_handler, NULL, NULL),
                            TAG, "evt wifi");
        ESP_RETURN_ON_ERROR(esp_event_handler_instance_register(
                                IP_EVENT, IP_EVENT_STA_GOT_IP, wifi_event_handler, NULL, NULL),
                            TAG, "evt ip");
        s_evt_bound = true;
    }
    if (!s_retry_timer) {
        const esp_timer_create_args_t ta = {
            .callback = retry_cb,
            .name = "wifi_retry",
        };
        ESP_RETURN_ON_ERROR(esp_timer_create(&ta, &s_retry_timer), TAG, "timer");
    }
    if (!s_deadline_timer) {
        const esp_timer_create_args_t ta = {
            .callback = deadline_cb,
            .name = "wifi_deadline",
        };
        ESP_RETURN_ON_ERROR(esp_timer_create(&ta, &s_deadline_timer), TAG, "timer2");
    }
    if (!s_park_timer) {
        const esp_timer_create_args_t ta = {
            .callback = park_cb,
            .name = "wifi_park",
        };
        ESP_RETURN_ON_ERROR(esp_timer_create(&ta, &s_park_timer), TAG, "timer3");
    }

    /* 🔴 s_ready 必须在 radio_up() **之前**置位：radio_up 内部要补设 tx power，
     * 而 sdgoods_wifi_apply_tx_power() 用 s_ready 判断"驱动是否就绪"，晚置位会
     * 让这次补设直接返回 ESP_ERR_INVALID_STATE，射频就停在 PHY 上限 20 dBm。 */
    s_ready = true;

    /* 先把凭据读出来（下面决定要不要点火要用），再按需 start。
     * 🔴 没有凭据就**不** start：一块未关联任何 AP 的射频没有 DTIM 节拍可对齐，
     *    省电逻辑形同虚设，21 小时能白烧掉 34% 电量（2026-11-21 实测）。
     *    扫描页、手动连接、开机回连都会自己把射频拉起来，功能不受影响。 */
    cred_load();
    if (s_saved_ssid[0]) {
        ESP_LOGI(TAG, "saved network: '%s'", s_saved_ssid);
        if (radio_up() != ESP_OK) {
            s_ready = false;   /* 射频没起来就当没 init 过，让调用方还能重试 */
            return ESP_FAIL;
        }
    } else {
        ESP_LOGW(TAG, "wifi inited but radio OFF (no saved credentials; will start on demand)");
    }
    return ESP_OK;
}

/*
 * 最大发射功率：固定压到 8.5 dBm（2026-10-22 产品口径，与 launcher 那套固件同值 ——
 * 同一个硬件上跑两套固件，射频行为不能有两种）。
 *
 * 为什么走运行时 API 而不是 sdkconfig：`CONFIG_ESP_PHY_MAX_WIFI_TX_POWER` 只收**整数 dBm**
 *   （2..20），填 8 或 9 都不是 8.5。要 0.25 dBm 的分辨率只有这条路。
 *
 * 单位/量化（IDF esp_wifi.h 的 attention 3/5）：入参单位 0.25 dBm，
 *   设 34 会被量化成 34（{[34,43] → 34}）⇒ 实际 8.5 dBm，正好落在我们要的那一档；
 *   真正生效的下限是 8（2 dBm），上限是 80（20 dBm）。
 *
 * 为什么压低（真机踩过的，不是理论推导）：
 *   贴脸连手机热点（rssi ≈ −21 dBm）时满功率发射会把 AP 的接收前端顶到饱和，
 *   认证帧丢失 ⇒ 设备报 `reason=2 AUTH_EXPIRE`，屏上却显示"密码错误"（误导用户去改密码）。
 *   压到 8.5 dBm（比 20 dBm 低 11.5 dB ⇒ 辐射功率约 1/14）后不再复现；
 *   本产品的使用场景是"拿着设备在室内 / 贴脸热点"，这个功率的链路余量够用。
 *
 * ⚠️ 这是 `max` 上限，不是"每个速率/信道上的实际值"：驱动仍会按速率、信道、法规回退，
 *    实际只会 ≤ 8.5 dBm。
 * ⚠️ 这个值挂在 station 的 country 配置上（IDF esp_wifi.h attention 2），而
 *    `esp_wifi_stop()` 会 **frees station control block** ⇒ IDF 不承诺它跨 stop/start 保留。
 *    所以重启射频的路径必须补调本函数（见 sdgoods_audio.c::rf_quiet_for_mic —— 幂等，重复设同值无害）。
 */
esp_err_t sdgoods_wifi_apply_tx_power(void)
{
    if (!s_ready) {
        return ESP_ERR_INVALID_STATE;   /* 还没 init/start：调用时机不对，不是射频问题 */
    }
    const esp_err_t err = esp_wifi_set_max_tx_power(SDGOODS_WIFI_TX_POWER_X4);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "tx power: set %d (8.5 dBm) failed: %s",
                 SDGOODS_WIFI_TX_POWER_X4, esp_err_to_name(err));
        return err;
    }

    /* 回读自证：只打"设成 34"证明不了驱动真的接受了 —— 设进去和读回来两件事都要看得见。
     * ⚠️ `esp_wifi_get_max_tx_power()` 的签名是 `int8_t *`（IDF v5.5），用 `int *` 编译不过。
     * 不用 `%f`：newlib 精简版 printf 未必带浮点，改成整数定点打印（34 → 8.50）。 */
    int8_t got = -1;
    const esp_err_t eget = esp_wifi_get_max_tx_power(&got);
    ESP_LOGI(TAG, "tx power: max=%d (=%d.%02d dBm) readback=%d (%s) phy_cap=%d dBm",
             SDGOODS_WIFI_TX_POWER_X4,
             (SDGOODS_WIFI_TX_POWER_X4 * 25) / 100,
             (SDGOODS_WIFI_TX_POWER_X4 * 25) % 100,
             (int)got, esp_err_to_name(eget),
             (int)CONFIG_ESP_PHY_MAX_WIFI_TX_POWER);
    return ESP_OK;
}

/* ====================== 射频点火 / 熄火（按需） ====================== */

/* 拉起射频。幂等。
 * 顺序不能反：start 之后再补 tx power —— `esp_wifi_stop()` 会 frees station
 * control block（见 sdgoods_wifi_apply_tx_power 的注释），所以每次点火都得重设。 */
static esp_err_t radio_up(void)
{
    if (s_started) {
        return ESP_OK;
    }
    const esp_err_t err = esp_wifi_start();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "radio up failed: %s", esp_err_to_name(err));
        return err;
    }
    s_started = true;
    (void)sdgoods_wifi_apply_tx_power();
    ESP_LOGI(TAG, "radio up");
    return ESP_OK;
}

bool sdgoods_wifi_radio_is_up(void)
{
    return s_started;
}

esp_err_t sdgoods_wifi_radio_hold(bool up)
{
    if (!s_ready) {
        return ESP_ERR_INVALID_STATE;
    }
    if (!up) {
        if (s_started) {
            (void)esp_wifi_stop();
            s_started = false;
            ESP_LOGI(TAG, "radio down");
        }
        return ESP_OK;
    }
    /* 既没有历史凭据、也没有正在进行的目标网络 ⇒ 点火没有任何意义，
     * 只会在「未关联」状态下空转烧电。需要时（扫描/手动连）会再来一次。 */
    if (!s_started && !s_saved_ssid[0] && !s_want_ssid[0]) {
        return ESP_ERR_NOT_FOUND;
    }
    return radio_up();
}

/* ============================ 扫描 ============================ */

int sdgoods_wifi_scan_ap(sdgoods_wifi_ap_t *out, size_t max_n)
{
    if (!out || max_n == 0) {
        return -1;
    }
    if (!s_ready && sdgoods_wifi_init() != ESP_OK) {
        return -1;
    }
    /* 扫描要先有射频（无凭据时 init 不会点火，这里补上）。 */
    if (radio_up() != ESP_OK) {
        ESP_LOGE(TAG, "scan: radio not available");
        return -1;
    }
    memset(out, 0, max_n * sizeof(*out));

    wifi_scan_config_t cfg = {
        .scan_type = WIFI_SCAN_TYPE_ACTIVE,
        .scan_time.active.min = 100,
        .scan_time.active.max = 300,
    };
    /* 🔴 失败必须打日志。原来这里是 `if (... != ESP_OK) return -1;` —— 静默返回 -1，
     *    屏上只表现为「扫描附近0个SSID」+ 空列表，和「周围真的没有 AP」一模一样，
     *    没法判断是射频没起来、内存不足还是驱动状态不对。
     *    典型返回值：ESP_ERR_WIFI_NOT_START（wifi 没 start）、ESP_ERR_NO_MEM（内部 RAM 不够）、
     *               ESP_ERR_WIFI_STATE（正在连接的瞬间又发起扫描）。 */
    esp_err_t err = esp_wifi_scan_start(&cfg, true);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "scan start failed: %s (0x%x)", esp_err_to_name(err), (unsigned)err);
        return -1;
    }

    uint16_t ap_num = 0;
    /* 原来这里是 ESP_ERROR_CHECK(esp_wifi_scan_get_ap_num(...))：
     * 它失败会**直接 abort 整机**（重启），而这里只是一次「列个 SSID」的只读查询，
     * 代价和后果不成比例。改成记日志 + 返回 -1。 */
    err = esp_wifi_scan_get_ap_num(&ap_num);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "scan get_ap_num failed: %s", esp_err_to_name(err));
        return -1;
    }
    ESP_LOGI(TAG, "scan done: %u AP(s) in range", (unsigned)ap_num);
    if (ap_num == 0) {
        return 0;
    }
    if (ap_num > 64) {
        ap_num = 64;
    }

    wifi_ap_record_t *recs = calloc(ap_num, sizeof(*recs));
    if (!recs) {
        ESP_LOGE(TAG, "scan: no mem for %u records", (unsigned)ap_num);
        return -1;
    }
    uint16_t got = ap_num;
    if (esp_wifi_scan_get_ap_records(&got, recs) != ESP_OK) {
        free(recs);
        return -1;
    }

    /* 去重 + 排序在一个临时数组里做完再截断，避免「先截断后去重」把强信号挤掉。
     * 条目数最多 64，插入排序足够（不值得为它引入 qsort 的比较函数）。 */
    sdgoods_wifi_ap_t *tmp = calloc(got, sizeof(*tmp));
    if (!tmp) {
        free(recs);
        return -1;
    }
    size_t n = 0;
    for (uint16_t i = 0; i < got; i++) {
        const char *ssid = (const char *)recs[i].ssid;
        if (!ssid[0]) {
            continue;   /* 隐藏 SSID：没法让用户点选，跳过 */
        }
        size_t j = 0;
        for (; j < n; j++) {
            if (strcmp(tmp[j].ssid, ssid) == 0) {
                break;
            }
        }
        if (j < n) {
            if (recs[i].rssi > tmp[j].rssi) {   /* 同名多 BSSID：留最强的那条 */
                tmp[j].rssi = recs[i].rssi;
                tmp[j].channel = recs[i].primary;
            }
            continue;
        }
        strlcpy(tmp[n].ssid, ssid, sizeof(tmp[n].ssid));
        tmp[n].rssi = recs[i].rssi;
        tmp[n].authmode = (uint8_t)recs[i].authmode;
        tmp[n].channel = recs[i].primary;
        n++;
    }
    free(recs);

    /* 按 rssi 降序插入排序 */
    for (size_t i = 1; i < n; i++) {
        sdgoods_wifi_ap_t key = tmp[i];
        size_t j = i;
        while (j > 0 && tmp[j - 1].rssi < key.rssi) {
            tmp[j] = tmp[j - 1];
            j--;
        }
        tmp[j] = key;
    }

    const size_t copy_n = (n < max_n) ? n : max_n;
    memcpy(out, tmp, copy_n * sizeof(*out));
    free(tmp);
    return (int)copy_n;
}

int sdgoods_wifi_list(char names[][SDGOODS_WIFI_NAME_MAX + 1], size_t max_n)
{
    if (!names || max_n == 0) {
        return -1;
    }
    /* 老接口只给界面看个名字（蓝牙扫描页那一套用的是同一个页面模板）。
     * 内部复用 scan_ap，保证「扫出来的东西」在全工程只有一份实现。 */
    enum { LIST_TMP_MAX = 16 };
    sdgoods_wifi_ap_t aps[LIST_TMP_MAX];
    const size_t want = (max_n < LIST_TMP_MAX) ? max_n : LIST_TMP_MAX;
    const int n = sdgoods_wifi_scan_ap(aps, want);
    if (n < 0) {
        return -1;
    }
    memset(names, 0, max_n * (SDGOODS_WIFI_NAME_MAX + 1));
    for (int i = 0; i < n && (size_t)i < want; i++) {
        strlcpy(names[i], aps[i].ssid, SDGOODS_WIFI_NAME_MAX + 1);
    }
    return n;
}

/* ============================ 连接 / 断开 / 忘记 ============================ */

esp_err_t sdgoods_wifi_connect(const char *ssid, const char *password)
{
    if (!ssid || !ssid[0]) {
        return ESP_ERR_INVALID_ARG;
    }
    if (!s_ready && sdgoods_wifi_init() != ESP_OK) {
        return ESP_ERR_INVALID_STATE;
    }
    if (strlen(ssid) > SDGOODS_WIFI_NAME_MAX) {
        return ESP_ERR_INVALID_ARG;
    }
    const char *pass = password ? password : "";
    if (strlen(pass) > 64) {
        return ESP_ERR_INVALID_ARG;
    }

    portENTER_CRITICAL(&s_mux);
    strlcpy(s_want_ssid, ssid, sizeof(s_want_ssid));
    strlcpy(s_want_pass, pass, sizeof(s_want_pass));
    portEXIT_CRITICAL(&s_mux);

    /* 状态先置 CONNECTING **再**点火：radio_up 会同步触发 STA_START 事件，
     * 那帧看到状态还不是 CONNECTING 就会自己 esp_wifi_connect()，与下面
     * set_config 抢同一个 station（→ ESP_ERR_WIFI_STATE）。 */
    s_state = SDGOODS_WIFI_ST_CONNECTING;

    /* 有目标网络 ⇒ 必须先有射频（无凭据时 init 故意不点火，见 sdgoods_wifi_init）。 */
    const esp_err_t rerr = radio_up();
    if (rerr != ESP_OK) {
        s_state = SDGOODS_WIFI_ST_FAILED;
        return rerr;
    }

    s_user_off = false;
    s_abort = false;
    s_retry = 0;
    s_reason = 0;
    if (s_park_timer) {
        esp_timer_stop(s_park_timer);   /* 用户/回连主动要连了，别熄火 */
    }
    if (s_retry_timer) {
        esp_timer_stop(s_retry_timer);
    }
    if (s_deadline_timer) {
        esp_timer_stop(s_deadline_timer);
        esp_timer_start_once(s_deadline_timer,
                             (uint64_t)SDGOODS_WIFI_CONNECT_TIMEOUT_MS * 1000ull);
    }

    wifi_config_t cfg = {0};
    strlcpy((char *)cfg.sta.ssid, ssid, sizeof(cfg.sta.ssid));
    strlcpy((char *)cfg.sta.password, pass, sizeof(cfg.sta.password));
    /* 🔴 门槛必须是 WIFI_AUTH_OPEN：默认值是 WPA2_PSK，那样连开放热点会被驱动
     *    直接拒掉（扫描能看到、点了没反应，最难查的一类「配网失败」）。 */
    cfg.sta.threshold.authmode = WIFI_AUTH_OPEN;
    cfg.sta.pmf_cfg.capable = true;
    cfg.sta.pmf_cfg.required = false;
    /* sae_pwe_h2e 的驱动默认值就是 WPA3_SAE_PWE_BOTH（IDF esp_wifi_types_generic.h:553），
     * 这里不写 —— 写了也只是把默认值再抄一遍。 */

    esp_err_t err = esp_wifi_set_config(WIFI_IF_STA, &cfg);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "set_config('%s') failed: %s", ssid, esp_err_to_name(err));
        s_state = SDGOODS_WIFI_ST_FAILED;
        return err;
    }

    /* 换 AP：先断再连。未连接时 esp_wifi_disconnect() 会返回 ESP_ERR_WIFI_NOT_CONNECT，
     * 属正常情况，不当错误处理。 */
    (void)esp_wifi_disconnect();

    err = esp_wifi_connect();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "connect('%s') failed: %s", ssid, esp_err_to_name(err));
        s_state = SDGOODS_WIFI_ST_FAILED;
        return err;
    }
    ESP_LOGI(TAG, "connecting to '%s' (%s)", ssid, pass[0] ? "secured" : "open");
    return ESP_OK;
}

esp_err_t sdgoods_wifi_disconnect(void)
{
    s_user_off = true;
    s_abort = false;
    s_state = SDGOODS_WIFI_ST_IDLE;
    s_retry = 0;
    if (s_retry_timer) {
        esp_timer_stop(s_retry_timer);
    }
    if (s_deadline_timer) {
        esp_timer_stop(s_deadline_timer);
    }
    if (!s_ready) {
        return ESP_ERR_INVALID_STATE;
    }
    ESP_LOGI(TAG, "disconnect (user)");
    return esp_wifi_disconnect();
}

esp_err_t sdgoods_wifi_reconnect(void)
{
    char ssid[SDGOODS_WIFI_NAME_MAX + 1];
    char pass[SDGOODS_WIFI_PASS_MAX];
    /* 先拷到本地再调 connect：connect 会写同一对静态缓冲，
     * 直接把 s_want_ssid 当参数传就是「边读边写同一块」。 */
    portENTER_CRITICAL(&s_mux);
    strlcpy(ssid, s_want_ssid, sizeof(ssid));
    strlcpy(pass, s_want_pass, sizeof(pass));
    portEXIT_CRITICAL(&s_mux);
    if (!ssid[0]) {
        return ESP_ERR_INVALID_STATE;
    }
    ESP_LOGI(TAG, "reconnect to '%s'", ssid);
    return sdgoods_wifi_connect(ssid, pass);
}

esp_err_t sdgoods_wifi_forget(void)
{
    (void)sdgoods_wifi_disconnect();
    cred_erase();
    portENTER_CRITICAL(&s_mux);
    s_want_ssid[0] = 0;
    s_want_pass[0] = 0;
    portEXIT_CRITICAL(&s_mux);
    return ESP_OK;
}

esp_err_t sdgoods_wifi_autoconnect(void)
{
    if (!s_ready && sdgoods_wifi_init() != ESP_OK) {
        return ESP_ERR_INVALID_STATE;
    }
    cred_load();
    if (!s_saved_ssid[0]) {
        ESP_LOGI(TAG, "autoconnect: no saved credentials");
        return ESP_ERR_NOT_FOUND;
    }

    char pass[SDGOODS_WIFI_PASS_MAX] = {0};
    cred_load_pass(pass, sizeof(pass));
    ESP_LOGI(TAG, "autoconnect: '%s'", s_saved_ssid);
    return sdgoods_wifi_connect(s_saved_ssid, pass);
}

/* ============================ 状态查询 ============================ */

sdgoods_wifi_state_t sdgoods_wifi_state(void)
{
    return s_state;
}

const char *sdgoods_wifi_sta_ssid(void)
{
    return s_want_ssid;
}

const char *sdgoods_wifi_saved_ssid(void)
{
    return s_saved_ssid;
}

const char *sdgoods_wifi_sta_ip(void)
{
    static char ip[16];
    esp_netif_t *nif = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
    if (!nif) {
        return "";
    }
    esp_netif_ip_info_t info;
    if (esp_netif_get_ip_info(nif, &info) != ESP_OK || info.ip.addr == 0) {
        return "";
    }
    snprintf(ip, sizeof(ip), IPSTR, IP2STR(&info.ip));
    return ip;
}

int sdgoods_wifi_last_reason(void)
{
    return s_reason;
}
