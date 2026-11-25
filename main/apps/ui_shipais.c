/*
 * 谷仓共创计划 · 谷仓 SDGOODS 开放平台基础工程
 * 应用层示例
 * https://github.com/SDGOODS/SDGOODS-ESP32S3
 *
 * Copyright (c) 2026 深圳希德创新网络有限公司 (SDGOODS)
 * 「谷仓共创计划」与「谷仓 SDGOODS 开放平台」项目、谷仓次元屏（谷仓电子徽章）设备，
 *   以及本基础代码的著作权与相关权利，均归深圳希德创新网络有限公司所有。
 * SPDX-License-Identifier: Apache-2.0
 *
 * 本文件属于应用层，以 Apache-2.0 发布：可自由商用、可闭源分发，
 * 只需保留本声明并携带 NOTICE 文件。详见 LICENSING.md。
 */

/*
 * SHIPAIS 首屏：立体复古地球仪
 *
 * 结构：
 *   s_canvas  360x360 LVGL canvas，缓冲在 PSRAM，由 shipais_globe.c 逐像素填
 *   s_status  底部状态胶囊（纯 ASCII，避免中文字库缺字）
 *
 * 交互（当前阶段）：
 *   单指拖动 → 转动地球（拖动中 2x2 降级，松手补一帧全分辨率）
 *   轻点      → 在「50° 默认档 / 180° 全球档」之间切换
 *   顶部下滑  → 平台自带控制中心（设置 / 音量 / 亮度 / 关机）
 *
 * 注意：绘制在 LVGL 线程里同步跑（单帧约几十 ms），拖动时用 2x2 块把
 * 单帧压到 1/4 像素量，保证跟手；松手后再补一帧全分辨率。
 */

#include "ui_shipais.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "lvgl.h"
#include "esp_log.h"
#include "esp_heap_caps.h"
#include "sdgoods_board.h"   /* 平台层全部能力：屏 / 触摸 / 音频 / 框架 / 栅格常量 */

#include "shipais_globe.h"

LV_FONT_DECLARE(si_yuan_black_icon_16);

static const char *TAG = "shipais";

#define SCR_W 360
#define SCR_H 360

/* 视角档位：屏幕可见跨度（度）。L3/L4 需要矢量海岸线才能保持清晰，
 * 当前只用全球档与默认档两档（掩膜 0.176°/px 在这两档都够用）。 */
static const float SPAN_LEVELS[] = {50.0f, 180.0f};
#define SPAN_N (int)(sizeof(SPAN_LEVELS) / sizeof(SPAN_LEVELS[0]))

static lv_obj_t *s_scr;
static lv_obj_t *s_canvas;
static lv_obj_t *s_status;
static uint16_t *s_fb;             /* 360*360 RGB565，PSRAM */

static shipais_view_t s_view = {
    .lat0 = 26.6f,                 /* 霍尔木兹海峡（需求指定的初始画面） */
    .lon0 = 56.5f,
    .span = 50.0f,                 /* 默认开机档：50° 跨度 */
    .quality = 1,
};
static int s_level;

static int  s_drag_dist;           /* 本次按下累计位移，用于区分「拖动」与「轻点」 */
static bool s_touching;

/* ---------------------------------------------------------------------------
 * 渲染一帧
 * ------------------------------------------------------------------------- */
static void render_frame(uint8_t quality)
{
    if (!s_fb) {
        return;
    }
    s_view.quality = quality;
    shipais_globe_render(s_fb, SCR_W, SCR_H, &s_view);
    lv_obj_invalidate(s_canvas);
}

static void render_status(void)
{
    if (!s_status) {
        return;
    }
    /* 纯 ASCII：本工程裁剪掉了中文字库，写中文/度数符号都会变方框。
     * ⚠️ 顺序要紧：先设字体，再 set_text，最后把宽度重置为「随内容」——
     *    反过来会让 LVGL 按旧字体算出的宽度把新文字裁掉（实测 "50" 只剩一横）。 */
    lv_label_set_text(s_status, "VOC OFFLINE");
    lv_obj_set_style_text_font(s_status, &si_yuan_black_icon_16, 0);
    lv_obj_set_width(s_status, LV_SIZE_CONTENT);
}

/* ---------------------------------------------------------------------------
 * 手势
 * ------------------------------------------------------------------------- */
static void on_globe_event(lv_event_t *e)
{
    lv_event_code_t code = lv_event_get_code(e);

    if (code == LV_EVENT_PRESSED) {
        s_touching = true;
        s_drag_dist = 0;
        return;
    }

    if (code == LV_EVENT_PRESSING) {
        lv_indev_t *indev = lv_indev_get_act();
        lv_point_t v;
        if (!indev) {
            return;
        }
        lv_indev_get_vect(indev, &v);
        /* 1 像素 ≈ 球面 span/350 度：拖动时"抓住球面"的手感 */
        float deg = s_view.span / 350.0f;
        s_view.lon0 -= (float)v.x * deg;
        s_view.lat0 += (float)v.y * deg;
        if (s_view.lat0 > 85.0f)  s_view.lat0 = 85.0f;
        if (s_view.lat0 < -85.0f) s_view.lat0 = -85.0f;
        while (s_view.lon0 >= 180.0f)  s_view.lon0 -= 360.0f;
        while (s_view.lon0 < -180.0f)  s_view.lon0 += 360.0f;

        s_drag_dist += abs((int)v.x) + abs((int)v.y);
        render_frame(3);           /* 拖动中降级：3x3 块，约 1/9 像素量 */
        return;
    }

    if (code == LV_EVENT_RELEASED) {
        if (s_touching && s_drag_dist < SDGOODS_TAP_SLOP) {
            s_level = (s_level + 1) % SPAN_N;      /* 轻点：切换档位 */
            s_view.span = SPAN_LEVELS[s_level];
            ESP_LOGI(TAG, "zoom -> span %.0f", s_view.span);
            render_status();
        }
        s_touching = false;
        render_frame(1);           /* 松手补一帧全分辨率 */
        return;
    }
}

/* ---------------------------------------------------------------------------
 * 退出清理
 *   sdgoods_app_shell 在「已经切到目标屏之后」才回调这里，所以可放心清理：
 *   把 s_scr 置 NULL 即可（屏幕对象交给 LVGL 回收）。
 * ------------------------------------------------------------------------- */
/* ⚠️ 名字别叫 on_exit —— libc 里有同名函数，会报 conflicting types */
static void on_menu_exit(void)
{
    s_scr = NULL;
    s_canvas = NULL;
    s_status = NULL;
    /* s_fb 不释放：单应用固件，下次进入直接复用，省一次 259KB 重分配 */
    ESP_LOGI(TAG, "exit");
}

void ui_shipais_start(void)
{
    if (s_scr) {
        lv_scr_load(s_scr);
        return;
    }

    shipais_globe_init();

    if (!s_fb) {
        s_fb = heap_caps_malloc((size_t)SCR_W * SCR_H * 2, MALLOC_CAP_SPIRAM);
        if (!s_fb) {
            ESP_LOGE(TAG, "canvas buf alloc failed (259KB PSRAM)");
            return;
        }
    }
    memset(s_fb, 0, (size_t)SCR_W * SCR_H * 2);

    s_scr = lv_obj_create(NULL);
    lv_obj_set_style_bg_color(s_scr, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(s_scr, LV_OPA_COVER, 0);
    lv_obj_clear_flag(s_scr, LV_OBJ_FLAG_SCROLLABLE);

    /* 全屏画布：地球允许贴满整屏（圆屏唯一允许出安全区的元素就是背景） */
    s_canvas = lv_canvas_create(s_scr);
    lv_canvas_set_buffer(s_canvas, s_fb, SCR_W, SCR_H, LV_IMG_CF_TRUE_COLOR);
    lv_obj_align(s_canvas, LV_ALIGN_CENTER, 0, 0);
    lv_obj_clear_flag(s_canvas, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(s_canvas, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(s_canvas, on_globe_event, LV_EVENT_PRESSED, NULL);
    lv_obj_add_event_cb(s_canvas, on_globe_event, LV_EVENT_PRESSING, NULL);
    lv_obj_add_event_cb(s_canvas, on_globe_event, LV_EVENT_RELEASED, NULL);

    /* 底部状态胶囊：宽度自适应文字，落在圆内（y=318 处圆弦半宽约 118px） */
    s_status = lv_label_create(s_scr);
    lv_obj_set_style_text_color(s_status, lv_color_make(0xAA, 0xC6, 0xB2), 0);
    lv_obj_set_style_bg_color(s_status, lv_color_make(0x10, 0x14, 0x12), 0);
    lv_obj_set_style_bg_opa(s_status, LV_OPA_80, 0);
    lv_obj_set_style_radius(s_status, 7, 0);
    lv_obj_set_style_pad_hor(s_status, 8, 0);
    lv_obj_set_style_pad_ver(s_status, 2, 0);
    render_status();
    lv_obj_align(s_status, LV_ALIGN_BOTTOM_MID, 0, -26);

    lv_scr_load(s_scr);

    /* ★★★ 接入标准应用框架（两行，顺序别改）★★★
       bind 必须在 lv_scr_load 之后 —— 它要往当前屏上挂手势捕获层。 */
    sdgoods_app_shell_bind(s_scr);                 /* 顶部下滑出控制中心（设置 / 关于 / 关机或退出） */
    sdgoods_app_shell_set_exit_cb(on_menu_exit);        /* 退出时清理（切屏后才回调） */

    /* 首帧：全分辨率 */
    render_frame(1);

    ESP_LOGI(TAG, "start: lat0=%.1f lon0=%.1f span=%.0f",
             s_view.lat0, s_view.lon0, s_view.span);
}

/* ---------------------------------------------------------------------------
 * 每帧推进
 *   平台主循环每轮（约 2ms）调用一次。目前无后台任务，仅做「不在前台就返回」。
 * ------------------------------------------------------------------------- */
void ui_shipais_poll(void)
{
    if (!s_scr) {
        return;   /* 不在前台 */
    }
}
