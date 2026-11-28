/*
 * shipais_dbg.c —— 串口调试命令（覆盖平台弱符号 sdgoods_console_ext_cmd）
 *
 * 为什么需要它：这块屏的触摸面板只有单点，真机联调时「点某艘船 / 拖动一段角度 /
 * 打开配网页」这些动作没法用键盘复现，而截屏通道（'s'）只能证明当前这一帧。
 * 于是把 LVGL 的合成手势接口（sdgoods_tap_synth_now）挂到串口字符上：
 * 脚本发一个字符 = 屏幕上做一次真实触摸，截屏即可自证。
 *
 * 命令表（都在 USB-Serial-JTAG 上，115200）：
 *   w  打开配网页（等价于点底部状态胶囊）
 *   b  配网页返回上一级
 *   i  打印网络与数据链路状态
 *   d  在地球上横向拖动 60px（转球；等价于手指拖动）
 *   t  在屏幕中心点一下（命中船则弹浮窗；这里是船群中心，通常会弹卡片）
 *   y  在左下角空白海面点一下（单点不切档了，应无动作）
 *   z  连点两次（双击）→ 放大一级
 *   Z  连点三次（三击）→ 缩小一级
 *   h  点当前第一艘船（验证命中与浮窗）
 *   W  进入串口配网：随后发送十六进制负载，'#' 结束（见下方 prov_finish 注释）
 *   P  模拟电源键短按（走生产路径），用来验「配网页 → 地球仪」的一级返回
 *   （平台级另有 'R' = 重启、's' = 截屏；它们不受本文件覆盖影响）
 *
 * ⚠️ 覆盖了弱符号就意味着平台自带的 '1'..'5'/'6'/'7'/'9' 合成手势在这套固件里
 *    不再可用 —— 那些是通用自检，本工程用 d/t/h 三个更贴近真实用例的替代。
 */

#include <stdio.h>
#include <string.h>

#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "sdgoods_board.h"
#include "sdgoods_input.h"   /* sdgoods_power_key_short_action：调试键 'P' 走真实短按路径 */
#include "sdgoods_lvgl.h"    /* sdgoods_lvgl_post：把动作投回 LVGL 线程执行 */
#include "shipais_globe.h"
#include "shipais_net.h"
#include "ui_shipais.h"
#include "ui_wifi_page.h"

static const char *TAG = "shipais-dbg";

/* 为什么需要这个空函数：本文件在 main 组件里编成一个静态库成员，
 * 如果没有任何地方引用它的符号，链接器**不会把这个 .o 拉进来** ——
 * 于是 platform 里的弱符号实现胜出，串口命令全部失效（实测 'w' 只打印
 * "serial rx 'w'" 就没下文了）。ui_shipais_start() 调一次本函数即可钉住它。 */
void shipais_dbg_init(void)
{
    ESP_LOGI(TAG, "console commands: w/b/i/d/t/y/z/Z/h/P/1-5(zoom level); "
                  "W + hex(ssid TAB pass) + '#' to provision");
}

/* ---------------------------------------------------------------------------
 * 串口配网：'W' 之后收十六进制负载，'#' 结束；解码后是 "<ssid>\t<password>"
 *
 * 为什么不是直觉里的 "ssid<TAB>pass\n" 行协议：
 *   平台串口分发（components/sdgoods_board/src/sdgoods_console.c）只把
 *   **可打印 ASCII（b >= 32 && b < 127）**交给应用钩子 sdgoods_console_ext_cmd()，
 *   TAB(9) / LF(10) / CR(13) 在**分发层就被丢掉**。于是行协议永远等不到换行，
 *   表现为"W 发下去了但配网毫无反应"，而且日志里连 warn 都没有 —— 极难排查。
 *   改成十六进制（载荷只含 0-9A-F）后，结束符 '#' 绝不可能与载荷冲突，
 *   也不依赖平台是否转发控制字符。
 * ------------------------------------------------------------------------- */
static char s_prov_hex[200];        /* 96 字节原文 → 192 个 hex 字符 */
static int  s_prov_hex_len;
static bool s_prov_on;

static int hexval(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static void prov_finish(void)
{
    s_prov_on = false;
    const int nchar = s_prov_hex_len;
    s_prov_hex_len = 0;

    if (nchar < 3 || (nchar & 1)) {
        ESP_LOGW(TAG, "prov: bad hex length %d (need even, >= 3)", nchar);
        return;
    }
    char out[100];
    const int n = nchar / 2;
    for (int i = 0; i < n; i++) {
        const int hi = hexval(s_prov_hex[2 * i]);
        const int lo = hexval(s_prov_hex[2 * i + 1]);
        if (hi < 0 || lo < 0) {
            ESP_LOGW(TAG, "prov: bad hex at offset %d", 2 * i);
            return;
        }
        out[i] = (char)((hi << 4) | lo);
    }
    out[n] = 0;

    char *sep = strchr(out, '\t');
    if (!sep) {
        sep = strchr(out, '|');
    }
    if (!sep) {
        ESP_LOGW(TAG, "prov: payload needs SSID<TAB>PASS");
        return;
    }
    *sep = 0;
    ESP_LOGI(TAG, "prov: connecting to \"%s\" (%d chars pass)",
             out, (int)strlen(sep + 1));
    const esp_err_t err = sdgoods_wifi_connect(out, sep + 1);
    ESP_LOGI(TAG, "prov: sdgoods_wifi_connect -> %s", esp_err_to_name(err));
}

/* 'P' 的实现在 LVGL 线程里跑：真实电源键短按也是在 LVGL 线程（sdgoods_lvgl_loop
 * 里的 sdgoods_power_key_poll）触发，只有同线程才等价 —— 否则我们的
 * ui_app_power_short_handler() 会在 console 任务里直接 lv_scr_load / lv_obj_del。 */
static void power_short_async(void *p)
{
    (void)p;
    sdgoods_power_key_short_action();
}

/* 'h' 的延迟执行链：esp_timer 回调跑在定时器任务里，不能直接碰 LVGL，
 * 再投一次到 LVGL 线程 —— 与真实点击同线程，命中判定才有意义。
 *
 * 为什么是「重试」而不是固定延迟：真机冷启动到首包上屏要 10~14s（自连 + DHCP +
 * 拉数 + 球面重绘），命令到达时刻又随脚本打开串口的时机漂移，固定 1.2s/4s 实测
 * 都撞在「标记表还空着」的窗口里（日志只有 q=3 重绘、没有 select）。改成
 * 「标记为空就每 300ms 再来一次，最多 20 次」，只要有船就一定点得到。 */
static esp_timer_handle_t s_tap_timer;
static int s_tap_tries;

static void tap_ship_async(void *p)
{
    (void)p;
    if (shipais_globe_marker_count() == 0 && s_tap_tries-- > 0) {
        esp_timer_start_once(s_tap_timer, 400 * 1000);
        return;
    }
    ui_shipais_dbg_tap_first_ship();
}

static void tap_ship_timer_cb(void *p)
{
    (void)p;
    if (!sdgoods_lvgl_post(tap_ship_async, NULL)) {
        ESP_LOGW(TAG, "'h': lvgl post failed");
    }
}

/* '1'..'5'：直接跳到某一缩放档（0..4）。
 * 截屏脚本每次都要重开串口 → 复位 → 档位回到默认，"双击三次再截屏"没法做，
 * 所以给一个确定性入口。 */
static void zoom_to_async(void *p)
{
    ui_shipais_zoom_to((int)(intptr_t)p);
}

static void zoom_to(int level)
{
    if (!sdgoods_lvgl_post(zoom_to_async, (void *)(intptr_t)level)) {
        ESP_LOGW(TAG, "zoom_to %d: lvgl post failed", level);
    }
}

/* ---------------------------------------------------------------------------
 * 连击（'z' 双击 / 'Z' 三击）
 *
 * 为什么不能连着调两次 sdgoods_tap_synth：它是「替换 indev 的 read_cb，按帧
 * 产生按下/松开」的状态机，第二次调用会在**第一段序列还没松开**时就重置帧计数
 * —— 对 LVGL 来说手指一直按着，根本不会产生第二次点按。必须等第一段跑完
 * （2 帧 ≈ 90ms）再起下一次，所以这里用 esp_timer 串起来，间隔 180ms：
 * 「上一次松开」到「下一次按下」留 90ms 空隙，既在 260ms 点按窗口内，
 * 又足够让 LVGL 完整走完 PRESSED → RELEASED。
 * ------------------------------------------------------------------------- */
static esp_timer_handle_t s_mt_timer;
static int s_mt_left;
static int s_mt_x, s_mt_y;

static void multi_tap_cb(void *p)
{
    (void)p;
    if (s_mt_left <= 0) {
        return;
    }
    s_mt_left--;
    sdgoods_tap_synth(s_mt_x, s_mt_y, 0, 0, 2);
    if (s_mt_left > 0) {
        esp_timer_start_once(s_mt_timer, 180 * 1000);
    }
}

static void multi_tap_start(int x, int y, int n)
{
    if (!s_mt_timer) {
        const esp_timer_create_args_t a = { .callback = multi_tap_cb, .name = "mt-tap" };
        if (esp_timer_create(&a, &s_mt_timer) != ESP_OK) {
            ESP_LOGW(TAG, "multi-tap timer create failed");
            return;
        }
    }
    s_mt_x = x;
    s_mt_y = y;
    s_mt_left = n;
    esp_timer_stop(s_mt_timer);
    esp_timer_start_once(s_mt_timer, 50 * 1000);
    ESP_LOGI(TAG, "%d consecutive taps at (%d,%d) -> expect zoom %s",
             n, x, y, n == 2 ? "IN" : "OUT");
}

void sdgoods_console_ext_cmd(char c)
{
    /* ---- 串口配网收负载：'#'（或万一被转发的 CR/LF）结束 ---- */
    if (s_prov_on) {
        if (c == '#' || c == '\n' || c == '\r') {
            prov_finish();
            return;
        }
        if (s_prov_hex_len < (int)sizeof(s_prov_hex) - 1) {
            s_prov_hex[s_prov_hex_len++] = c;
        } else {
            s_prov_on = false;               /* 超长：丢弃，避免越界 */
            s_prov_hex_len = 0;
            ESP_LOGW(TAG, "prov: payload too long, dropped");
        }
        return;
    }

    switch (c) {
    case 'W':
        s_prov_on = true;
        s_prov_hex_len = 0;
        ESP_LOGI(TAG, "prov: send HEX(ssid TAB pass) then '#'");
        break;

    case 'w':
        if (!ui_wifi_page_is_open()) {
            ui_wifi_page_show();
            ESP_LOGI(TAG, "open wifi page");
        }
        break;

    case 'b':
        if (ui_wifi_page_is_open()) {
            ui_wifi_page_back();
            ESP_LOGI(TAG, "wifi page back");
        }
        break;

    case 'i':
        ESP_LOGI(TAG, "wifi state=%d ssid=\"%s\" ip=\"%s\" saved=\"%s\" reason=%d zoomL=%d",
                 (int)sdgoods_wifi_state(), sdgoods_wifi_sta_ssid(),
                 sdgoods_wifi_sta_ip(), sdgoods_wifi_saved_ssid(),
                 sdgoods_wifi_last_reason(), ui_shipais_zoom_level());
        shipais_net_log_status();
        break;

    /* ---- 合成手势：必须在 LVGL 线程里改 indev 状态，所以转投到 LVGL 任务 ---- */
    case 'd':   /* 横向拖 60px：从屏幕中心往右拖，球跟着手指走 */
        sdgoods_tap_synth(180, 180, 60, 0, 6);
        ESP_LOGI(TAG, "synth drag +60px");
        break;

    case 't':   /* 中心点一下：切换档位 */
        sdgoods_tap_synth(180, 180, 0, 0, 2);
        ESP_LOGI(TAG, "synth tap center");
        break;

    case 'y':   /* 点空白海面（左下角，远离霍尔木兹船群）：单点已不再切档，应无动作 */
        sdgoods_tap_synth(72, 300, 0, 0, 2);
        ESP_LOGI(TAG, "synth tap empty sea (72,300) -> expect nothing (single tap)");
        break;

    case 'z':   /* 双击：放大一级 */
        multi_tap_start(180, 180, 2);
        break;

    case 'Z':   /* 三击：缩小一级 */
        multi_tap_start(180, 180, 3);
        break;

    /* '1'..'5' = 直接跳档 0..4（0 = 全球总览，4 = 最深）。截屏脚本专用：
     * 每次开串口都会复位，靠连击攒出来的档位在截屏前就回默认了。 */
    case '1': case '2': case '3': case '4': case '5':
        zoom_to(c - '1');
        break;

    case 'h':   /* 点第一艘船：验证最近邻命中 + 浮窗 */
        if (!s_tap_timer) {
            const esp_timer_create_args_t a = { .callback = tap_ship_timer_cb,
                                                .name = "tap-ship" };
            esp_timer_create(&a, &s_tap_timer);
        }
        esp_timer_stop(s_tap_timer);
        s_tap_tries = 40;   /* 40 × 400ms ≈ 16s，覆盖冷启动到首包的全部抖动 */
        esp_timer_start_once(s_tap_timer, 400 * 1000);
        ESP_LOGI(TAG, "'h': tap first ship once markers appear (<=16s)");
        break;

    /* ---- 平台调试键：本文件覆盖了弱符号表，平台的 'P'/'p'/'R' 等会一并消失，
     *      这里把「验证电源键分级返回」必需的那一个补回来（'R' 在平台层单独处理，
     *      不受覆盖影响）。 ---- */
    case 'P':   /* 模拟电源键短按（生产路径）：配网页在前台 → 应返回地球仪 */
        ESP_LOGI(TAG, "'P': power key short-press (production path, on LVGL thread)");
        if (!sdgoods_lvgl_post(power_short_async, NULL)) {
            ESP_LOGW(TAG, "'P': lvgl post failed");
        }
        break;

    default:
        break;
    }
}
