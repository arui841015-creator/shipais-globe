/*
 * 平台层（板级支持包 BSP）
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * 以 Apache-2.0 发布：可自由商用、可闭源分发，需携带 LICENSE 与 NOTICE。
 */

#include "bd_hooks.h"

#include "esp_log.h"

/*
 * 应用层回调的注册表。见 include/bd_hooks.h 的说明。
 * 全部为「未注册即空操作」——平台层可以独立跑起来（比如只做屏点亮测试），
 * 不会因为应用层缺席而空指针崩溃。
 */

static const char *TAG = "bd";

static bd_cb_t s_apps_poll = NULL;
static bd_nav_t s_nav = { 0 };
static bd_power_short_cb_t s_power_short = NULL;
static bd_slot_event_cb_t  s_slot_event = NULL;

void bd_apps_set_poll(bd_cb_t fn)
{
    s_apps_poll = fn;
}

void bd_set_slot_event_handler(bd_slot_event_cb_t fn)
{
    s_slot_event = fn;
}

void bd_slot_event_notify(bd_slot_event_t ev)
{
    /* 注意调用上下文：串口接收任务（见 bd_hooks.h 第 4 节）——实现方自己投递 UI。 */
    if (s_slot_event) {
        s_slot_event(ev);
    }
}

void bd_set_power_short_handler(bd_power_short_cb_t fn)
{
    s_power_short = fn;
}

bool bd_ui_power_short(void)
{
    if (s_power_short) {
        return s_power_short();
    }
    return false;
}

/* 弱默认：非多应用模式（不含启动器、或单应用固件）。
 * 平台层 components/bd_launcher 提供强符号覆盖（见 device_mode.c）。 */
__attribute__((weak)) bool bd_device_is_multi_app_mode(void)
{
    return false;
}

/* 弱默认：无「退出到启动器」能力（不含启动器组件，或不是被管理的 app）。
 * 强符号覆盖见 components/bd_launcher/src/device_mode.c。 */
__attribute__((weak)) bool bd_multi_app_exit_to_launcher(void)
{
    return false;
}

void bd_ui_set_nav(const bd_nav_t *nav)
{
    if (nav) {
        s_nav = *nav;
    }
}

/* ---- 平台层内部调用 ------------------------------------------------------- */

void bd_apps_poll(void)
{
    if (s_apps_poll) {
        s_apps_poll();
    }
}

void bd_ui_home_create_show(void)
{
    if (s_nav.home_create_show) {
        s_nav.home_create_show();
    } else {
        ESP_LOGW(TAG, "no home_create_show registered: 系统已启动但没有任何首屏");
    }
}

void bd_ui_home_show(void)
{
    if (s_nav.home_show) {
        s_nav.home_show();
    }
}

void bd_ui_apps_show(void)
{
    if (s_nav.apps_show) {
        s_nav.apps_show();
    }
}
