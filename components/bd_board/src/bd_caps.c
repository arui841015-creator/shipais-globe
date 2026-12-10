/*
 * 平台层（板级支持包 BSP）
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * 以 Apache-2.0 发布：可自由商用、可闭源分发，需携带 LICENSE 与 NOTICE。
 */

#include "bd_caps.h"

#include <string.h>

static bd_caps_t s_caps = BD_CAP_NONE;

/* 能力位 -> 名称（与网页端 BD-CAPS: 解析约定保持一致） */
static const struct {
    uint32_t      bit;
    const char   *name;
} k_cap_names[] = {
    { BD_CAP_SCREENSHOT, "SHOT" },
};

void bd_caps_add(bd_caps_t caps)    { s_caps |= caps; }
void bd_caps_remove(bd_caps_t caps) { s_caps &= ~caps; }
bd_caps_t bd_board_caps(void)       { return s_caps; }
bool bd_caps_has(bd_caps_t cap)     { return (s_caps & cap) != 0; }

const char *bd_caps_names(void)
{
    static char buf[128];
    buf[0] = '\0';
    bool first = true;
    for (size_t i = 0; i < sizeof(k_cap_names) / sizeof(k_cap_names[0]); i++) {
        if (s_caps & k_cap_names[i].bit) {
            if (!first) {
                strncat(buf, ",", sizeof(buf) - strlen(buf) - 1);
            }
            strncat(buf, k_cap_names[i].name, sizeof(buf) - strlen(buf) - 1);
            first = false;
        }
    }
    return buf;
}
