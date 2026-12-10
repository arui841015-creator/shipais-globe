/*
 * 平台层（板级支持包 BSP）
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * 以 Apache-2.0 发布：可自由商用、可闭源分发，需携带 LICENSE 与 NOTICE。
 */

/* NVS 保障（平台层公共工具）
 *
 * 为什么需要它：**平台层不能假设 app 做过 `nvs_flash_init()`**。最小 app（例如 Hello 样例）
 * 既不碰 WiFi 也不碰 BLE，可能从不初始化 NVS；而平台层有若干模块会写 NVS
 * （控制中心的音量/亮度、跳过开机动画标志、i18n 语言、槽清单……），一旦 NVS 没初始化，
 * 这些写入会静默失败 —— 症状是「设置不保存 / 开机动画又播一遍」，且只在某些 app 里出现，
 * 非常难查。平台层自己保证这件事，app 就不必知道 NVS 的存在。
 *
 * 调用时机（都由平台层自己调，app 无需关心）：
 *   · `bd_app_shell_init()` —— 所有 app 的统一入口，开机调一次即可覆盖整机生命周期
 *   · 控制中心读写设置前 —— 保证「不调 app_shell_init 的固件」（如启动器）也安全
 *   · 跳过开机动画标志读写前（`bd_boot_skip.c`）
 */

#pragma once

/* 确保 NVS 已初始化（**幂等**，已初始化时直接返回 ESP_OK，开销约一次函数调用）。
 * 仅当 NVS 分区损坏 / 版本不匹配（`NO_FREE_PAGES` / `NEW_VERSION_FOUND`）时才擦除重建，
 * 擦除前会打 WARN —— 那会清空整个 nvs 分区（含槽清单），所以日志里必须看得见。 */
void bd_nvs_ensure(void);
