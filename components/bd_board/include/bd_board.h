/*
 * 平台层（板级支持包 BSP）
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * 以 Apache-2.0 发布：可自由商用、可闭源分发，需携带 LICENSE 与 NOTICE。
 */

#pragma once

/*
 * bd_board.h —— 圆屏开发板 / 圆屏开发板 板级支持包（BSP）总入口
 *
 * 设备：ESP32-S3-R8 + 360x360 圆形 ST77916 QSPI 屏 + CST816 电容触摸
 *
 * 二次开发建议
 * ------------
 * · 应用代码请放在 main/apps/ 下；新建应用用 `main/apps/app_template.c`
 *   派生独立工程，或复制 app_template.c/.h 改名后手动注册。
 * · 这个目录（components/bd_board）是平台层：引脚、屏驱动、LVGL 移植、
 *   触摸、音频、应用框架。**一般不需要改**，除非你要换硬件或改平台行为。
 * · 唯一鼓励改的文件是 include/board_pins.h（引脚定义）。
 * · 平台大缓冲要显式申请 PSRAM（heap_caps_malloc + MALLOC_CAP_SPIRAM）；
 *   但 LVGL 的绘制缓冲**不能**放 PSRAM（QSPI DMA 弹跳会出黑条），
 *   详见 src/bd_lvgl.c 的注释。
 */

/* 给应用层的接口（导航钩子 + UI 栅格） */
#include "bd_ui.h"
#include "bd_hooks.h"

/* 界面语言（默认英文；文案用 SDG_T("中文", "English") 取词） */
#include "bd_i18n.h"

/* 硬件与显示 */
#include "board_pins.h"
#include "bd_lcd.h"
#include "bd_lvgl.h"
#include "bd_input.h"
#include "bd_power.h"

/* 板载外设与服务 */
#include "bd_audio.h"
#include "bd_hw_info.h"
#include "bd_wifi.h"
#include "bd_ble.h"

/* 调试能力（改完 UI 用它截屏自证） */
#include "bd_screenshot.h"

/* BSP 基础能力登记表 + 串口控制台：网页端通过串口 '?' 查询固件能力，
 * 据此判断（如截屏 SHOT）是否编入当前固件，未编入时给出「从 BSP 添加」的提示。 */
#include "bd_caps.h"
#include "bd_console.h"

/* 应用框架：所有应用统一「顶部下滑菜单 / 退出 / 暂停」体验 */
#include "bd_app_shell.h"

/* 设备级触摸手势（全设备统一口径，启动器与所有 app 共用）：
 *   bd_tap.h       —— 点按位移守卫 + PRESS_LOCK 所有权 + 装饰物穿透
 *   bd_swipe_back.h —— 左缘右滑返回上一级
 *   bd_swipe_up.h   —— 底部上滑回主页
 * 一般无需手动调用：bd_app_shell_init() 已自动安装手势策略。 */
#include "bd_tap.h"
#include "bd_swipe_back.h"
#include "bd_swipe_up.h"
