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

#pragma once

#include <stddef.h>
#include <stdbool.h>   /* sdgoods_wifi_radio_hold/is_up 的入参与返回类型 */
#include "esp_err.h"

#define SDGOODS_WIFI_NAME_MAX  32
#define SDGOODS_WIFI_LIST_N    3

/* 最大发射功率，单位 **0.25 dBm** ⇒ 34 = **8.5 dBm**（驱动会量化到台阶，34 这一档正好是 8.5）。
 * 口径来自产品：这块屏贴脸连热点时满功率（20 dBm）会认证超时（`reason=2 AUTH_EXPIRE`，
 * 用户侧显示成"密码错误"），压到 8.5 dBm（约 1/14 功率）后不再复现，连接距离仍够用。
 * ⚠️ sdkconfig 的 `CONFIG_ESP_PHY_MAX_WIFI_TX_POWER` 只有整数 dBm（填 8 或 9 都不是 8.5），
 *    所以只能走运行时 API，见 sdgoods_wifi_apply_tx_power()。 */
#define SDGOODS_WIFI_TX_POWER_X4  34

/* 密码最长 64 字节（WPA2-PSK 上限），+1 给结尾 0。 */
#define SDGOODS_WIFI_PASS_MAX  65
/* 一次扫描最多返回多少个 AP（去重后按信号强度降序）。 */
#define SDGOODS_WIFI_AP_MAX    16

esp_err_t sdgoods_wifi_init(void);
int sdgoods_wifi_list(char names[][SDGOODS_WIFI_NAME_MAX + 1], size_t max_n);

/* ============================ 配网（连接 / 记忆 / 状态） ============================
 *
 * 平台层只负责「怎么连、连上没有、下次开机会不会自己连回去」，**不碰界面**。
 * 界面（例如桌面的 WIFI 页）调用下面这几个函数就能做出完整的配网流程：
 *
 *   扫描 ⇒ sdgoods_wifi_scan_ap()            拿到 SSID / 信号 / 是否加密
 *   连接 ⇒ sdgoods_wifi_connect()            异步发起，立刻返回
 *   进度 ⇒ sdgoods_wifi_state()              轮询 CONNECTING / CONNECTED / FAILED
 *   结果 ⇒ sdgoods_wifi_sta_ip()             连上后拿到 IP
 *   排错 ⇒ sdgoods_wifi_last_reason()        断开原因码（IDF wifi_err_reason_t）
 *   解绑 ⇒ sdgoods_wifi_forget()             清掉记住的凭据
 *
 * 凭据只在**真正拿到 IP 之后**才写进 NVS（namespace `sdg_wifi`）—— 密码输错不会
 * 把上一次能用的记录覆盖掉。开机时调一次 sdgoods_wifi_autoconnect() 即可自动回连。
 * ------------------------------------------------------------------------- */

typedef enum {
    SDGOODS_WIFI_ST_IDLE = 0,     /* 没在连：没有目标，或用户主动断开 */
    SDGOODS_WIFI_ST_CONNECTING,   /* 正在关联 / 正在等 DHCP */
    SDGOODS_WIFI_ST_CONNECTED,    /* 已关联且拿到 IP */
    SDGOODS_WIFI_ST_FAILED,       /* 连失败了；原因见 sdgoods_wifi_last_reason() */
} sdgoods_wifi_state_t;

/* 扫描结果条目。authmode 直接用 IDF 的 wifi_auth_mode_t：
 * 0（WIFI_AUTH_OPEN）表示开放网络、不需要密码，其余都需要。 */
typedef struct {
    char    ssid[SDGOODS_WIFI_NAME_MAX + 1];
    int8_t  rssi;        /* dBm，负值，越大越强 */
    uint8_t authmode;
    uint8_t channel;
} sdgoods_wifi_ap_t;

/* 扫描一次（**阻塞** 约 1.5~3.5 秒，必须在独立任务里调，不能在 LVGL 线程里调）。
 * 同名 SSID 去重（保留信号最强的那条），按 rssi 从强到弱排序。
 * 返回 AP 个数（0 = 附近真的没有）；-1 = 扫描失败（原因已打日志）。
 * ⚠️ 正在连接的瞬间发起扫描会返回 -1（驱动状态不允许），界面应在列表页才扫。 */
int sdgoods_wifi_scan_ap(sdgoods_wifi_ap_t *out, size_t max_n);

/* 发起连接（**异步**，立刻返回；结果通过 sdgoods_wifi_state() 读）。
 * password 传 "" 表示开放网络。会先断开当前连接再连新的。 */
esp_err_t sdgoods_wifi_connect(const char *ssid, const char *password);

/* 断开并抑制自动重连（用户的「断开」按钮），但**保留**已记住的凭据。 */
esp_err_t sdgoods_wifi_disconnect(void);

/* 用**上一次的目标凭据**再连一次（失败页的「重试」按钮）。
 * 为什么不让界面自己记住密码再调 connect：密码本就不该在界面层多存一份，
 * 平台层已经为了自动重连留着它，界面传一份等于凭空多出一个泄漏面。
 * 没有目标时返回 ESP_ERR_INVALID_STATE。 */
esp_err_t sdgoods_wifi_reconnect(void);

/* 断开 + 删掉记住的凭据（「忘记此网络」）。下次开机不会自动连。 */
esp_err_t sdgoods_wifi_forget(void);

/* 开机自动回连：从 NVS 读上次成功的凭据并发起连接。
 * 没有凭据时返回 ESP_ERR_NOT_FOUND（不报错、不打错误日志）。 */
esp_err_t sdgoods_wifi_autoconnect(void);

sdgoods_wifi_state_t sdgoods_wifi_state(void);

/* 当前目标 / 已连上的 SSID；没有则返回 ""。指针在下次 connect/forget 前有效。 */
const char *sdgoods_wifi_sta_ssid(void);

/* 已拿到的 IPv4 点分十进制；没拿到返回 ""。 */
const char *sdgoods_wifi_sta_ip(void);

/* NVS 里记住的 SSID（上一次真正连上过的）；没有返回 ""。 */
const char *sdgoods_wifi_saved_ssid(void);

/* 最近一次断开的原因码（wifi_err_reason_t）。连上后清零。
 * 常见值：2/15/202-204 = 密码或握手问题；201 = 找不到该 AP；205 = 连接失败。
 * 另有一个**平台自定义**的码（不是 IDF 的）：SDGOODS_WIFI_REASON_TIMEOUT，
 * 表示「关联上了但 SDGOODS_WIFI_CONNECT_TIMEOUT_MS 内没拿到 IP」——
 * 家电类 / 配网用的 AP 常常不开 DHCP，会卡在这一步，界面上必须能说清。 */
#define SDGOODS_WIFI_REASON_TIMEOUT  (-1)
/* 从发起连接到拿到 IP 的总时限。超过就判超时，避免界面永远转圈。 */
#define SDGOODS_WIFI_CONNECT_TIMEOUT_MS  25000
int sdgoods_wifi_last_reason(void);

/* 把最大发射功率重新压到 8.5 dBm，并回读一次驱动里的实际值打日志（自证）。
 * `sdgoods_wifi_init()` 里已自动调用过一次，正常情况下调用方**不用管**。
 * 只在「自己停过射频再开回来」之后需要补一次：`esp_wifi_stop()` → `esp_wifi_start()`
 * 之后驱动会退回 PHY 上限（本板 20 dBm）。本工程的 MIC 静噪路径（sdgoods_audio.c 的
 * rf_quiet_for_mic）就是这么做的；app 里若自己 stop/start 了 wifi，也照这样补一次。
 * 返回 ESP_ERR_INVALID_STATE 表示 wifi 还没 init/start（调用时机不对，不是射频问题）。 */
esp_err_t sdgoods_wifi_apply_tx_power(void);

/* 射频按需开关（平台内部用，app 一般不用管）。
 * `sdgoods_wifi_init()` 只在**有已保存凭据**时才点火，其余情况保持"已 init、
 * 未 start"的冷状态 —— 一块未关联任何 AP 的射频没有 DTIM 节拍可对齐，
 * 省电逻辑形同虚设，纯待机就能多耗二三十 mA。
 * 需要射频的地方（扫描、连接、录音后恢复）调本函数：
 *   up=true  幂等点火（会顺带补设 8.5 dBm tx power）；无任何目标网络时返回
 *            ESP_ERR_NOT_FOUND 且不点火；已点火返回 ESP_OK。
 *   up=false 熄火（幂等）。
 * 返回 ESP_ERR_INVALID_STATE 表示 wifi 还没 init。 */
esp_err_t sdgoods_wifi_radio_hold(bool up);

/* 射频当前是否已 start。 */
bool sdgoods_wifi_radio_is_up(void);
