/*
 * 平台层（板级支持包 BSP）
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * 以 Apache-2.0 发布：可自由商用、可闭源分发，需携带 LICENSE 与 NOTICE。
 */

#pragma once

#include "esp_err.h"
#include <stdbool.h>

esp_err_t bd_hw_info_init(void);

float bd_hw_bat_v(void);

bool bd_hw_gyro(int *x, int *y, int *z);

float bd_hw_space_mb(void);
