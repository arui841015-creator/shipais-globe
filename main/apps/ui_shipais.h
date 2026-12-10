/*
 * 应用层示例
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * 以 Apache-2.0 发布：可自由商用、可闭源分发，需携带 LICENSE 与 NOTICE。
 */


#pragma once

/*
 * 本工程唯一应用的入口（派生自 app_template）。
 * 开机直接进入本应用（见 apps_registry.c 的 home_create_show）。
 */

/* 进入 / 显示本应用（注册在 main/apps/apps_registry.c 的 s_apps[] 表里） */
void ui_shipais_start(void);

/* 每帧推进（由 apps_registry.c 汇总后交给平台主循环；不在前台时立即返回） */
void ui_shipais_poll(void);

/* 调试入口（串口 'h'）：选中当前视野里第一艘可见船，弹出浮窗。
 * 用途是无触摸操作时验证「命中 → 高亮 → 浮窗」这条链路。 */
void ui_shipais_dbg_tap_first_ship(void);

/* 当前缩放档位：0 = 全球总览，1..4 = 逐级放大（档位表见 ui_shipais.c）。
 * 调试命令用它打印状态，也便于串口断言"双击确实放大了一级"。 */
int ui_shipais_zoom_level(void);

/* 直接跳到某一档（串口 '1'..'5'）。
 * 存在的理由：每次开串口都会复位芯片，双击/三击攒出来的档位在截屏前就丢了，
 * 想逐档核对「这一档的图标密度对不对」就需要一个确定性的入口。
 * 必须在 LVGL 线程调用（串口命令侧请走 bd_lvgl_post）。 */
void ui_shipais_zoom_to(int level);
