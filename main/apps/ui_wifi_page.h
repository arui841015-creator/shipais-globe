/*
 * 谷仓共创计划 · 谷仓 SDGOODS 开放平台基础工程
 * 应用层示例
 * https://github.com/SDGOODS/SDGOODS-ESP32S3
 *
 * Copyright (c) 2026 深圳希德创新网络有限公司 (SDGOODS)
 * 「谷仓共创计划」与「谷仓 SDGOODS 开放平台」项目、谷仓次元屏（谷仓电子徽章）设备，
 *   以及本基础代码的著作权与相关权利，均归深圳希德创新网络有限公司所有。
 * SPDX-License-Identifier: Apache-2.0
 *
 * 本文件属于应用层，以 Apache-2.0 发布：可自由商用、可闭源分发，
 * 只需保留本声明并携带 NOTICE 文件。详见 LICENSING.md。
 */

#pragma once

#include <stdbool.h>

/* 桌面第 2 格「WIFI」的完整配网页。
 *
 *   列表页：周围 AP（信号柱 + 是否加密）+ 重新扫描
 *   密码页：点开加密 AP 后输入密码（键盘带明文开关）
 *   状态页：连接中 / 已连接(显示 IP) / 连接失败(显示原因)，可重试或断开
 *
 * 连接、凭据记忆、开机自动重连这些**都归平台层**（sdgoods_wifi.h），本文件只管界面：
 * 它不认识 esp_wifi，也不碰 NVS —— 换一套射频方案时界面不用改。
 *
 * 导航约定与其它子页一致：电源键 / 左滑空白处 = 返回上一级（子视图先退回列表，
 * 列表再退回桌面主页）。 */

void ui_wifi_page_show(void);

/* 返回上一级：密码/状态页 → 列表页；列表页 → 桌面主页。 */
void ui_wifi_page_back(void);

/* 直接关掉整页（电源键「一级返回」钩子里用不到这个，保留给需要硬退出的场景）。 */
void ui_wifi_page_close(void);

bool ui_wifi_page_is_open(void);

/* 每帧轮询：扫描结果落地、连接状态刷新。非前台时必须立刻返回。 */
void ui_wifi_page_poll(void);
