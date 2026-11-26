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
 *   t  在屏幕中心点一下（切换 50°/180° 档位）
 *   h  点当前第一艘船（验证命中与浮窗）
 *   W  进入串口配网：随后发送 "<ssid>\t<password>\n"（TAB 分隔）
 *
 * ⚠️ 覆盖了弱符号就意味着平台自带的 '1'..'5'/'6'/'7'/'9' 合成手势在这套固件里
 *    不再可用 —— 那些是通用自检，本工程用 d/t/h 三个更贴近真实用例的替代。
 */

#include <stdio.h>
#include <string.h>

#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "sdgoods_board.h"
#include "shipais_net.h"
#include "ui_shipais.h"
#include "ui_wifi_page.h"

static const char *TAG = "shipais-dbg";

/* 串口配网的行缓冲。SSID 32 + TAB + 密码 64 + 余量。 */
static char s_prov[128];
static int  s_prov_len;
static bool s_prov_on;

void sdgoods_console_ext_cmd(char c)
{
    /* ---- 串口配网行模式：'W' 之后的所有字节都是数据，直到换行 ---- */
    if (s_prov_on) {
        if (c == '\n' || c == '\r') {
            s_prov[s_prov_len] = 0;
            s_prov_on = false;
            char *tab = strchr(s_prov, '\t');
            if (!tab) {
                ESP_LOGW(TAG, "prov: format is <ssid>TAB<pass>");
                return;
            }
            *tab = 0;
            ESP_LOGI(TAG, "prov: connecting to \"%s\" (%d chars pass)",
                     s_prov, (int)strlen(tab + 1));
            const esp_err_t err = sdgoods_wifi_connect(s_prov, tab + 1);
            ESP_LOGI(TAG, "prov: sdgoods_wifi_connect -> %s", esp_err_to_name(err));
            s_prov_len = 0;
            return;
        }
        if (s_prov_len < (int)sizeof(s_prov) - 1) {
            s_prov[s_prov_len++] = c;
        }
        return;
    }

    switch (c) {
    case 'W':
        s_prov_on = true;
        s_prov_len = 0;
        ESP_LOGI(TAG, "prov: send <ssid>TAB<pass>\\n");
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
        ESP_LOGI(TAG, "wifi state=%d ssid=\"%s\" ip=\"%s\" saved=\"%s\" reason=%d",
                 (int)sdgoods_wifi_state(), sdgoods_wifi_sta_ssid(),
                 sdgoods_wifi_sta_ip(), sdgoods_wifi_saved_ssid(),
                 sdgoods_wifi_last_reason());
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

    case 'h':   /* 点第一艘船：验证最近邻命中 + 浮窗 */
        ui_shipais_dbg_tap_first_ship();
        break;

    default:
        break;
    }
}
