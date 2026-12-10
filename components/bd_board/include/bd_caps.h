/*
 * 平台层（板级支持包 BSP）
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * 以 Apache-2.0 发布：可自由商用、可闭源分发，需携带 LICENSE 与 NOTICE。
 */

/**
 * @file bd_caps.h
 * @brief 次元屏 BSP 基础能力登记表。
 *
 * 平台层各模块在初始化时调用 bd_caps_add() 登记自己提供的能力；
 * 网页端通过串口发送 '?' 查询 BD-CAPS: 行，据此判断当前固件是否支持
 * 某个能力（例如截屏 SHOT）。若不支持，网页提示开发者从 BSP（bd_board
 * 组件）把对应能力加进固件、重新编译并烧录。
 *
 * 这样「截屏」等就作为 BSP 的**可选基础能力**存在：默认开启，固件也可按需关闭，
 * 而网页端总是能先探明能力再决定如何提示，而不是静默失败。
 */

#pragma once

#include <stdint.h>
#include <stdbool.h>

typedef uint32_t bd_caps_t;

#define BD_CAP_NONE        (0u)
#define BD_CAP_SCREENSHOT  (1u << 0)   /* 串口 's' 截屏（bd_screenshot） */

/* 后续可扩展：BD_CAP_BLE_PAIR / BD_CAP_WIFI_PROVISION / ... */

/** 登记 / 撤销一项能力（初始化时调用一次） */
void bd_caps_add(bd_caps_t caps);
void bd_caps_remove(bd_caps_t caps);

/** 当前固件已登记的能力位掩码 */
bd_caps_t bd_board_caps(void);

/** 是否支持某项能力 */
bool bd_caps_has(bd_caps_t cap);

/** 逗号分隔的能力名，如 "SHOT"；无任何能力时返回空串。供串口 '?' 查询回传。 */
const char *bd_caps_names(void);
