/*
 * 平台层（板级支持包 BSP）
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * 以 Apache-2.0 发布：可自由商用、可闭源分发，需携带 LICENSE 与 NOTICE。
 */

#include "bd_gesture.h"

#include "bd_swipe_up.h"
#include "bd_swipe_back.h"

void bd_app_on_gesture(lv_obj_t *scr, bd_gesture_t g, void (*cb)(void))
{
    if (!scr || !cb) {
        return;
    }
    switch (g) {
        case BD_GESTURE_UP:
            bd_swipe_up_bind(scr, cb);
            break;
        case BD_GESTURE_BACK:
            bd_swipe_back_bind(scr, cb);
            break;
        default:
            break;
    }
}

void bd_app_on_tap(lv_obj_t *scr, bd_tap_ctx_t *ctx,
                        bd_tap_cb_t on_tap, void *user_data)
{
    if (!scr || !ctx || !on_tap) {
        return;
    }
    bd_tap_bind(scr, ctx, on_tap, user_data);
}
