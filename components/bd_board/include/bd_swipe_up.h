/*
 * 平台层（板级支持包 BSP）
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * 以 Apache-2.0 发布：可自由商用、可闭源分发，需携带 LICENSE 与 NOTICE。
 */

#pragma once
#include "lvgl.h"

/* 在页面屏幕底部挂一个透明“上滑返回捕获层”（底部 SWIPE_UP_ZONE 高）：
 * 从底部往上滑（dy < -阈值且 |dy| > |dx|）→ 调用 on_up 返回上一级 / 主页。
 * 捕获层置于其它控件之下，因此页面上的按钮 / 滑块仍可正常点按、拖动；
 * 只有「从底部空白区起手」的上滑才触发（拖动滑块等不会误触）。 */
void bd_swipe_up_bind(lv_obj_t *scr, void (*on_up)(void));
