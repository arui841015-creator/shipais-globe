/*
 * 平台层（板级支持包 BSP）
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * 以 Apache-2.0 发布：可自由商用、可闭源分发，需携带 LICENSE 与 NOTICE。
 */

#pragma once

#include <stdbool.h>

/*
 * 启动器开机动画「跳过」标志。
 *
 * 置位时机（都发生在「要回到启动器」的瞬间）：
 *   1. 从 app 点「返回」→ launch_slot(-1) 软复位前；
 *   2. 在 app 内关机 → bd_power_off() 硬断电前。
 * 消费时机：启动器开机，bd_boot_show() 读取并清除（消费一次）。
 *
 * 用 NVS 存（掉电保留），因此同时覆盖「软复位」与「硬断电再上电」两条返回路径。
 * 注意 RTC/rtc_noinit 在硬断电时会被清掉，无法用于关机路径，故不用。
 *
 * 取不到 NVS（未初始化等）时：设置端静默放弃，读取端返回 false（即播放动画），
 *   不会崩溃；最坏情况只是「该跳过的那次仍播动画」，不影响设备启动。
 */
void bd_boot_set_skip_next(bool skip);
bool bd_boot_should_skip(void);
