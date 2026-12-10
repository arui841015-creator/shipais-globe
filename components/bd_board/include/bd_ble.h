/*
 * 平台层（板级支持包 BSP）
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * 以 Apache-2.0 发布：可自由商用、可闭源分发，需携带 LICENSE 与 NOTICE。
 */

#pragma once

#include <stddef.h>
#include "esp_err.h"

#define BD_BLE_NAME_MAX  32
#define BD_BLE_LIST_N    3

esp_err_t bd_ble_init(void);
int bd_ble_list(char names[][BD_BLE_NAME_MAX + 1], size_t max_n);

/* 供其它模块（如飞机联机）临时接管 BLE GAP 回调后恢复用：
 * 重新注册 bd_ble 自己的 GAP 回调，使扫描页在联机结束后仍可用。 */
void bd_ble_restore_gap_cb(void);
