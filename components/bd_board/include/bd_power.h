/*
 * 平台层（板级支持包 BSP）
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * 以 Apache-2.0 发布：可自由商用、可闭源分发，需携带 LICENSE 与 NOTICE。
 */

#pragma once

#include <stdbool.h>

/**
 * Cut device power and turn the badge off.
 *
 * Releases the self-holding battery latch (BOARD_BAT_CONTROL_GPIO) so the
 * power MOSFET opens and the whole board loses power. If power is not actually
 * cut (e.g. the physical power button is still held), it falls back to deep
 * sleep and wakes on the physical key press.
 *
 * Only call this when the user explicitly requests shutdown.
 */
void bd_power_off(void);

/**
 * DEBUG ONLY: draw the exact "Power Off" overlay on the LVGL thread (same visual
 * as bd_power_off) but do NOT cut board power. Lets a serial console command
 * trigger the shutdown screen so it can be captured by the screenshot tool.
 * Implemented via bd_lvgl_post so it runs on the LVGL thread (safe).
 */
void bd_power_off_preview(void);

/**
 * Quick "screen off / low-power" toggle for the home screen.
 *
 * First call saves the current backlight level, turns the backlight off and
 * asks the LVGL loop to pause rendering (see bd_lvgl_loop). The next call
 * restores the saved brightness. Intended for the launcher home screen:
 * short-press power -> sleep, short-press again -> wake.
 *
 * This is a light, instantly-resumable low-power state (CPU mostly idle, no
 * render work); it does NOT cut board power. Use bd_power_off() for that.
 */
void bd_power_suspend_toggle(void);

/**
 * Enter ultra-low-power light sleep from the home screen (power-key short press).
 *
 * Turns the backlight off and puts the SoC into light sleep. Wake-up is wired to
 * the power key via ext0, so a single press wakes the device and lights the
 * screen again — WITHOUT a reboot: LVGL / peripherals / app state are all
 * preserved and execution resumes right after this call returns. (bd_power_off()
 * is the real deep-sleep path where wake == cold boot.) Use this for "screen off,
 * tap power to resume".
 */
void bd_power_enter_light_sleep(void);

/**
 * Enter deep sleep from the home screen (power-key short press).
 *
 * The lowest-power state: the SoC is fully powered down and wakes ONLY on the
 * physical power key (ext0). Wake == a cold boot (app_main runs again), so it is
 * slower to come back than light sleep but consumes far less.
 *
 * The battery self-latching MOSFET (BOARD_BAT_CONTROL_GPIO) is held across the
 * deep sleep via gpio_hold_en + gpio_deep_sleep_hold_en so the board stays
 * powered and can actually be woken. On wake, the device cold-boots straight
 * back to the home screen (apps go directly to their home; the launcher host
 * skips its boot GIF for this wakeup -- flagged via bd_power_set_wake_skip_gif(true)
 * before entering deep sleep, consumed in bd_boot_show). A CC "Power Off"
 * uses a different flag value so its (rare) deep-sleep fallback still replays the GIF.
 *
 * Use this for "screen off, lowest power"; use bd_power_enter_light_sleep()
 * when a fast, in-place wake (no reboot) is preferred.
 */
void bd_power_enter_deep_sleep(void);

/**
 * Mark whether the NEXT deep-sleep wake should skip the launcher boot GIF.
 *
 * The launcher host skips its boot animation on a home-short-press deep-sleep
 * wake (the user wants "wake from deep sleep -> straight to home, no boot GIF").
 * But a CC "Power Off" can also land in deep sleep (its power-cut fallback) and
 * wakes on the same EXT0 power key -- that path is a real shutdown and MUST
 * replay the boot GIF. A bare `wakeup_cause == EXT0` test cannot tell the two
 * apart, so an explicit RTC flag is used instead.
 *
 * Call bd_power_set_wake_skip_gif(true) right before bd_power_enter_deep_sleep()
 * (home short-press) and bd_power_set_wake_skip_gif(false) before the
 * bd_power_off() power-cut/fallback (CC shutdown). Stored in RTC_DATA_ATTR
 * so it survives the deep sleep; a true power cut clears it (cold boot defaults
 * to replaying the GIF).
 *
 * @param skip  true -> next EXT0 wake skips the boot GIF (home short-press),
 *              false -> next EXT0 wake replays it (CC shutdown / default).
 */
void bd_power_set_wake_skip_gif(bool skip);

/**
 * Consume the wake-skip-GIF flag (read-and-clear).
 *
 * Returns the value last set by bd_power_set_wake_skip_gif() and clears it
 * so a stale flag can never leak into a later boot. Call it once, guarded by
 * `esp_sleep_get_wakeup_cause() == ESP_SLEEP_WAKEUP_EXT0`, inside bd_boot_show().
 *
 * @return true if the wake should skip the boot GIF.
 */
bool bd_power_consume_wake_skip_gif(void);

/** True while the screen is in the suspended (low-power) state. */
bool bd_power_is_suspended(void);

/**
 * App hook invoked by the platform right BEFORE it cuts board power
 * (bd_power_off) or enters deep sleep (bd_power_enter_deep_sleep),
 * so the running app can persist its state. The platform provides a weak empty
 * default; an app overrides it with a strong definition (e.g. PIXMON writes its
 * save file here). It is called synchronously before the power is actually cut,
 * so the app must finish and flush any writes (e.g. fclose) before returning.
 */
void bd_app_pre_poweroff(void);
