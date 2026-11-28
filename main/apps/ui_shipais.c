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
 *   单指拖动  → 转动地球（拖动中 3x3 降级，松手补一帧全分辨率）
 *   轻点      → 点中船弹浮窗；点空白无动作（避免与双击冲突）
 *   双击      → 放大一级（共 4 级，50° → 28° → 16° → 9°）
 *   三击      → 缩小一级（最低回到 180° 全球总览）
 *   顶部下滑  → 平台自带控制中心（设置 / 音量 / 亮度 / 关机）
 *
 * 注意：绘制在 LVGL 线程里同步跑（单帧约几十 ms），拖动时用 3x3 块把
 * 单帧压到 1/9 像素量，保证跟手；松手后再补一帧全分辨率。
 * 点按统一走「攒计数 + 300ms 定时分发」，理由见 tap_flush_async 上方注释。
 */

#include "ui_shipais.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "lvgl.h"
#include "esp_log.h"
#include "esp_heap_caps.h"
#include "esp_timer.h"
#include "sdgoods_board.h"   /* 平台层全部能力：屏 / 触摸 / 音频 / 框架 / 栅格常量 */

#include "shipais_globe.h"
#include "shipais_net.h"
#include "sdgoods_tap.h"      /* sdgoods_tap_bind：点按位移守卫（拖动转球时不会误触发） */
#include "sdgoods_lvgl.h"     /* sdgoods_lvgl_post：定时器任务里碰 LVGL 必须投回主线程 */
#include "ui_wifi_page.h"     /* 配网页（移植自 VibecodingPet 派生工程） */

LV_FONT_DECLARE(si_yuan_black_icon_16);
LV_FONT_DECLARE(si_yuan_black_icon_14);

static const char *TAG = "shipais";

#define SCR_W 360
#define SCR_H 360

/* 视野档位：**0 = 全球总览，1..4 = 四级放大**（需求：双击逐级放大、三击逐级缩小）。
 *
 * 为什么最深只到 9°：陆地铁来自 geo_mask.bin（2048x1024，0.176°/px），
 * 9° 跨度时一个掩膜像素要摊到屏幕上 6~7 个像素，再深就只剩一团模糊的色块。
 * 想再往深走，得换成矢量海岸线（main/assets/coast.bin 已经备好，但渲染器还没接）。
 *
 * 初始档 1（50°）沿用需求指定的霍尔木兹海峡画面。 */
static const float SPAN_LEVELS[] = { 180.0f, 50.0f, 28.0f, 16.0f, 9.0f };
#define SPAN_N (int)(sizeof(SPAN_LEVELS) / sizeof(SPAN_LEVELS[0]))
#define SPAN_DEFAULT_LEVEL 1

static lv_obj_t *s_scr;
static lv_obj_t *s_canvas;
static lv_obj_t *s_status;
static sdgoods_tap_ctx_t s_status_ctx;
static sdgoods_tap_ctx_t s_pop_ctx;
static uint8_t s_shown_wifi;        /* 上次画状态栏时的 wifi 状态，变了才重设文字 */

/* ---- 船位与浮窗 ---- */
#define MARK_MAX 2048
static shipais_marker_t *s_marks;          /* 48KB，PSRAM：从网络快照转成球面标记 */
static const shipais_ship_t *s_last_pub;   /* 上次已转成标记的那份快照（指针变了才重建） */
static int  s_last_count;
static int  s_sel = -1;                    /* 当前选中的船（下标进 s_marks） */
static lv_obj_t *s_pop;                    /* 浮窗（选中时创建，关闭时删除） */
static lv_obj_t *s_pop_lbl[4];
static uint32_t s_pop_mmsi;
static int64_t s_net_poll_us;
static bool s_shown_online;
static uint16_t *s_fb;             /* 360*360 RGB565，PSRAM */

static shipais_view_t s_view = {
    .lat0 = 26.6f,                 /* 霍尔木兹海峡（需求指定的初始画面） */
    .lon0 = 56.5f,
    .span = 50.0f,                 /* 默认开机档：50° 跨度 = 档位 1 */
    .quality = 1,
};
static int s_level = SPAN_DEFAULT_LEVEL;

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
    const sdgoods_wifi_state_t st = sdgoods_wifi_state();
    s_shown_wifi = (uint8_t)st;
    s_shown_online = shipais_net_online();
    char buf[40];
    if (st == SDGOODS_WIFI_ST_CONNECTED) {
        if (shipais_net_online()) {
            const int n = shipais_globe_marker_count();
            const int cov = shipais_net_coverage();
            /* 到了标记上限就加个 "+"：2048 是「装不下了」而不是「正好 2048 艘」，
             * 不加这个符号会让人以为船数就这么多（密集航道实测能干到 5000+）。 */
            const char *plus = (n >= SHIPAIS_NET_MAX_SHIPS) ? "+" : "";
            /* 离线快照：中继在读本地 JSON 回放（VOC 不可用时）。必须显式标注，
             * 否则「1540 SHIPS」会让人以为是此刻的实时船位。 */
            const char *snap = shipais_net_snapshot() ? " SNAP" : "";
            if (cov < 90) {
                snprintf(buf, sizeof(buf), "%d%s SHIPS %d%%%s", n, plus, cov, snap);
            } else {
                snprintf(buf, sizeof(buf), "%d%s SHIPS%s", n, plus, snap);
            }
        } else {
            snprintf(buf, sizeof(buf), "NO RELAY");
        }
    } else if (st == SDGOODS_WIFI_ST_CONNECTING) {
        snprintf(buf, sizeof(buf), "WIFI CONNECTING");
    } else {
        snprintf(buf, sizeof(buf), "TOUCH FOR WIFI");
    }
    lv_label_set_text(s_status, buf);
    lv_obj_set_style_text_font(s_status, &si_yuan_black_icon_16, 0);
    lv_obj_set_width(s_status, LV_SIZE_CONTENT);
    lv_obj_set_style_text_color(s_status,
        (st == SDGOODS_WIFI_ST_CONNECTED) ? lv_color_make(0x8F, 0xD1, 0x8F)
                                          : lv_color_make(0xC8, 0xB0, 0x86), 0);
}


/* ---------------------------------------------------------------------------
 * 船位快照 → 球面标记
 *   网络任务每 60 秒（或用户拖动后）换一次快照，且每次换的是**另一个缓冲的指针**，
 *   所以「指针变了」就是最便宜的变更信号，不需要额外的版本号或锁。
 * ------------------------------------------------------------------------- */
static void popup_close(void);

static void sync_markers(void)
{
    int n = 0;
    const shipais_ship_t *pub = shipais_net_ships(&n);
    if (pub == s_last_pub) {
        return;
    }
    s_last_pub = pub;
    s_last_count = n;

    if (!s_marks) {
        s_marks = heap_caps_malloc((size_t)MARK_MAX * sizeof(*s_marks), MALLOC_CAP_SPIRAM);
        if (!s_marks) {
            ESP_LOGE(TAG, "marker buffer alloc failed");
            return;
        }
    }
    if (n > MARK_MAX) {
        n = MARK_MAX;
    }
    for (int i = 0; i < n; i++) {
        s_marks[i].lat = (float)pub[i].latE7 / 1e7f;
        s_marks[i].lon = (float)pub[i].lonE7 / 1e7f;
        s_marks[i].sog = pub[i].sogE1;
        s_marks[i].cog = pub[i].cogE1;
        s_marks[i].type = pub[i].type;
        s_marks[i].navstat = pub[i].navstat;
        s_marks[i].age15 = pub[i].age15;
        s_marks[i].mmsi = pub[i].mmsi;
    }
    shipais_globe_set_markers(s_marks, n);
    s_sel = -1;
    popup_close();
    render_frame(1);
    render_status();
}

/* ---------------------------------------------------------------------------
 * 浮窗（点船弹出）
 *
 * 用 4 行静态 label 拼一张卡片，而不是 lv_table：圆屏上表格的内边距会把
 * 240px 的可用宽度吃掉一半。卡片本身可点（点它 = 关闭），空处也点 = 关闭。
 * ------------------------------------------------------------------------- */
static const char *type_text(uint8_t t, char *buf, size_t cap)
{
    /* AIS 船舶类型码（ITU-R M.1371 表 53）→ 短英文标签。
     * 为什么不用中继返回的中文 typeName/subType：见 popup_render 的注释
     * （子集字体没有运行期中文的字形）。表里覆盖到「其他」兜底，避免出现 TYPE 53。 */
    if (t == 30)                     snprintf(buf, cap, "FISHING");
    else if (t == 31 || t == 32)     snprintf(buf, cap, "TOWING");
    else if (t == 33)                snprintf(buf, cap, "DREDGING");
    else if (t == 34)                snprintf(buf, cap, "DIVING");
    else if (t == 35)                snprintf(buf, cap, "MILITARY");
    else if (t == 36)                snprintf(buf, cap, "SAILING");
    else if (t == 37)                snprintf(buf, cap, "PLEASURE");
    else if (t >= 40 && t <= 49)     snprintf(buf, cap, "HSC");         /* 高速船 */
    else if (t == 50)                snprintf(buf, cap, "PILOT");
    else if (t == 51)                snprintf(buf, cap, "SAR");         /* 搜救 */
    else if (t == 52)                snprintf(buf, cap, "TUG");
    else if (t == 53)                snprintf(buf, cap, "PORT TENDER");
    else if (t == 54)                snprintf(buf, cap, "ANTI-POLL");
    else if (t == 55)                snprintf(buf, cap, "LAW ENFORCE");
    else if (t == 58)                snprintf(buf, cap, "MEDICAL");
    else if (t == 59)                snprintf(buf, cap, "SPECIAL");
    else if (t >= 60 && t <= 69)     snprintf(buf, cap, "PASSENGER");
    else if (t >= 70 && t <= 79)     snprintf(buf, cap, "CARGO");
    else if (t >= 80 && t <= 89)     snprintf(buf, cap, "TANKER");
    else if (t >= 90 && t <= 99)     snprintf(buf, cap, "OTHER");
    else if (t == 0 || t == 0xFF)    snprintf(buf, cap, "UNKNOWN");
    else                             snprintf(buf, cap, "TYPE %u", (unsigned)t);
    return buf;
}

static const char *nav_text(uint8_t s)
{
    switch (s) {
    case 0:  return "under way";
    case 1:  return "at anchor";
    case 2:  return "not under command";
    case 3:  return "restricted";
    case 4:  return "constrained by draught";
    case 5:  return "moored";
    case 6:  return "aground";
    case 7:  return "fishing";
    case 8:  return "under way sailing";
    default: return "unknown";
    }
}

static void popup_render(void)
{
    if (!s_pop || s_sel < 0 || s_sel >= shipais_globe_marker_count()) {
        return;
    }
    const shipais_marker_t *m = &s_marks[s_sel];
    char l0[48], l1[48], l2[48], l3[48];
    char tb[24];

    shipais_vessel_t v;
    if (shipais_net_vessel(m->mmsi, &v) && v.name[0]) {
        snprintf(l0, sizeof(l0), "%s", v.name);
    } else {
        snprintf(l0, sizeof(l0), "MMSI %lu", (unsigned long)m->mmsi);
    }

    /* 类型一律用本地的英文标签，不用中继返回的 typeName/subType（中文）。
     * 原因：本工程的字体是「按源码字符集生成的子集字体」，运行期才出现的中文
     * （例如 VOC 的「特种船」「干散货」）没有字形，屏上就是方框 —— 实测
     * 「船」字就不在 cn_font_14/16 与 si_yuan_black_* 的 cmap 里。
     * 要显示中文类型，得先把这些字加进 gen_fonts 的字符集再重新生成字体。 */
    const char *tn = type_text(m->type, tb, sizeof(tb));
    if (shipais_net_vessel(m->mmsi, &v) && v.flag[0]) {
        snprintf(l1, sizeof(l1), "%s  %s", tn, v.flag);
    } else {
        snprintf(l1, sizeof(l1), "%s", tn);
    }

    if (m->sog != 0xFFFF && m->sog < 1023) {
        snprintf(l2, sizeof(l2), "%.1f kn  %s",
                 (double)((float)m->sog / 10.0f), nav_text(m->navstat));
    } else {
        snprintf(l2, sizeof(l2), "%s", nav_text(m->navstat));
    }

    const int age_s = (m->age15 == 255) ? -1 : (int)m->age15 * 15;
    char ageb[16];
    if (age_s < 0) {
        snprintf(ageb, sizeof(ageb), "age --");
    } else if (age_s < 60) {
        snprintf(ageb, sizeof(ageb), "age %ds", age_s);
    } else {
        snprintf(ageb, sizeof(ageb), "age %dm", age_s / 60);
    }
    if (shipais_net_vessel(m->mmsi, &v) && v.length > 0) {
        /* 写成 "len 25m" 而不是裸的 "%dm"：紧挨着 "age 1m" 时会读成两段分钟数。 */
        snprintf(l3, sizeof(l3), "%s  len %dm", ageb, (int)v.length);
    } else {
        snprintf(l3, sizeof(l3), "%s", ageb);
    }

    lv_label_set_text(s_pop_lbl[0], l0);
    lv_label_set_text(s_pop_lbl[1], l1);
    lv_label_set_text(s_pop_lbl[2], l2);
    lv_label_set_text(s_pop_lbl[3], l3);
}

static void on_popup_tap(void *ud)
{
    (void)ud;
    popup_close();
    s_sel = -1;
    shipais_globe_select(-1);
    render_frame(1);
}

static void popup_show(int idx)
{
    popup_close();
    if (!s_marks || idx < 0) {
        return;
    }
    s_sel = idx;
    shipais_globe_select(idx);
    shipais_net_request_vessel(s_marks[idx].mmsi);
    render_frame(1);                 /* 先画出高亮环，卡片随后压上去 */

    s_pop = lv_obj_create(s_scr);
    lv_obj_remove_style_all(s_pop);
    lv_obj_set_size(s_pop, 300, 150);
    lv_obj_align(s_pop, LV_ALIGN_CENTER, 0, 6);
    lv_obj_set_style_radius(s_pop, 14, 0);
    lv_obj_set_style_bg_color(s_pop, lv_color_hex(0x14100C), 0);
    lv_obj_set_style_bg_opa(s_pop, LV_OPA_90, 0);
    lv_obj_set_style_border_width(s_pop, 2, 0);
    lv_obj_set_style_border_color(s_pop, lv_color_hex(0xB08A4A), 0);
    lv_obj_set_style_pad_all(s_pop, 12, 0);
    lv_obj_clear_flag(s_pop, LV_OBJ_FLAG_SCROLLABLE);

    static const lv_coord_t ys[4] = { 4, 38, 70, 100 };
    for (int i = 0; i < 4; i++) {
        s_pop_lbl[i] = lv_label_create(s_pop);
        lv_obj_set_style_text_font(s_pop_lbl[i],
                                   i == 0 ? &si_yuan_black_icon_16 : &si_yuan_black_icon_14, 0);
        lv_obj_set_style_text_color(s_pop_lbl[i],
                                    i == 0 ? lv_color_hex(0xF2E2BC)
                                           : (i == 3 ? lv_color_hex(0x8C8474) : lv_color_hex(0xC9BFA6)), 0);
        lv_label_set_long_mode(s_pop_lbl[i], LV_LABEL_LONG_DOT);
        lv_obj_set_width(s_pop_lbl[i], 272);
        lv_obj_set_pos(s_pop_lbl[i], 4, ys[i]);
        lv_label_set_text(s_pop_lbl[i], "");
        lv_obj_clear_flag(s_pop_lbl[i], LV_OBJ_FLAG_CLICKABLE);
    }
    popup_render();
    sdgoods_tap_bind(s_pop, &s_pop_ctx, on_popup_tap, NULL);
}

static void popup_close(void)
{
    if (s_pop) {
        lv_obj_del(s_pop);
        s_pop = NULL;
        for (int i = 0; i < 4; i++) {
            s_pop_lbl[i] = NULL;
        }
    }
    s_pop_mmsi = 0;
}

/* 串口 'h'：选中当前视野里第一艘可见船 —— 命中与浮窗的自检入口 */
void ui_shipais_dbg_tap_first_ship(void)
{
    int n = shipais_globe_marker_count();
    for (int i = 0; i < n; i++) {
        int x, y;
        if (shipais_globe_marker_screen(i, &x, &y)) {
            ESP_LOGI(TAG, "dbg: select ship #%d mmsi=%lu at (%d,%d)", i,
                     (unsigned long)s_marks[i].mmsi, x, y);
            popup_show(i);
            return;
        }
    }
    ESP_LOGW(TAG, "dbg: no visible ship in this view");
}

/* ---------------------------------------------------------------------------
 * 缩放档位
 *   双击 → 放大一级（4 级封顶）；三击 → 缩小一级（最低回全球总览）。
 *   缩放会改变相机与球面半径，必须立刻重绘 + 按新跨度重新取数，
 *   否则屏幕上留着的是旧跨度的船（位置全对，密度不对）。
 * ------------------------------------------------------------------------- */
static void apply_zoom(int dir)
{
    int nl = s_level + dir;
    if (nl < 0) nl = 0;
    if (nl > SPAN_N - 1) nl = SPAN_N - 1;
    if (nl == s_level) {
        ESP_LOGI(TAG, "zoom %+d: already at level %d", dir, s_level);
        return;
    }
    s_level = nl;
    s_view.span = SPAN_LEVELS[s_level];
    ESP_LOGI(TAG, "zoom %+d -> level %d span %.1f", dir, s_level, (double)s_view.span);
    render_frame(1);
    render_status();
    shipais_net_request(s_view.lat0, s_view.lon0, s_view.span);
}

int ui_shipais_zoom_level(void)
{
    return s_level;
}

void ui_shipais_zoom_to(int level)
{
    if (level < 0) level = 0;
    if (level > SPAN_N - 1) level = SPAN_N - 1;
    if (level == s_level) {
        render_frame(1);
        render_status();
        return;
    }
    s_level = level;
    s_view.span = SPAN_LEVELS[s_level];
    ESP_LOGI(TAG, "zoom to level %d span %.1f", s_level, (double)s_view.span);
    render_frame(1);
    render_status();
    shipais_net_request(s_view.lat0, s_view.lon0, s_view.span);
}

/* ---------------------------------------------------------------------------
 * 点按计数（单点 / 双击 / 三击）
 *
 * 为什么不在 RELEASED 里直接判动作：LVGL 8 不开 double-click 定时器，
 * 想区分「一次点按」和「双击的第一下」只能自己攒。做法是每次点按把计数 +1、
 * 重置一个 300ms 的定时器；定时器到点（说明用户不再点了）才真正分发：
 *     1 次 → 点船弹浮窗（有浮窗则先关）
 *     2 次 → 放大一级
 *     3 次 → 缩小一级（连续三击可逐级缩回）
 * 代价是点船多了 300ms 延迟 —— 换来的是「双击放大」不会误选一条船。
 *
 * ⚠️ 定时器回调跑在 esp_timer 任务里，碰 LVGL 必须投回 LVGL 线程
 *    （sdgoods_lvgl_post），否则 lv_obj_del / lv_canvas 刷新会与主循环并发。
 * ------------------------------------------------------------------------- */
#define TAP_WINDOW_US (300 * 1000)

static esp_timer_handle_t s_tap_timer;
static int s_tap_n;
static int s_tap_x, s_tap_y;

static void tap_flush_async(void *p)
{
    (void)p;
    const int n = s_tap_n;
    const int tx = s_tap_x, ty = s_tap_y;
    s_tap_n = 0;
    if (n <= 0) {
        return;
    }
    if (n >= 3) {
        if (s_pop) {
            on_popup_tap(NULL);
        }
        apply_zoom(-1);
        return;
    }
    if (n == 2) {
        if (s_pop) {
            on_popup_tap(NULL);
        }
        apply_zoom(+1);
        return;
    }
    /* n == 1：普通点按 */
    if (s_pop) {
        on_popup_tap(NULL);            /* 浮窗开着：点哪都算关 */
        return;
    }
    const int hit = shipais_globe_hit(tx, ty);
    if (hit >= 0) {
        popup_show(hit);
    }
}

static void tap_flush_cb(void *p)
{
    (void)p;
    if (!sdgoods_lvgl_post(tap_flush_async, NULL)) {
        ESP_LOGW(TAG, "tap flush: lvgl post failed");
    }
}

static void queue_tap(int x, int y)
{
    s_tap_n++;
    s_tap_x = x;
    s_tap_y = y;
    if (!s_tap_timer) {
        const esp_timer_create_args_t a = { .callback = tap_flush_cb,
                                            .name = "globe-tap" };
        if (esp_timer_create(&a, &s_tap_timer) != ESP_OK) {
            s_tap_n = 0;
            return;
        }
    }
    esp_timer_stop(s_tap_timer);
    esp_timer_start_once(s_tap_timer, TAP_WINDOW_US);
}

/* ---------------------------------------------------------------------------
 * 手势
 * ------------------------------------------------------------------------- */
/* 点底部胶囊 → 配网页。配网页自己建屏幕、自己绑滑动返回，关页时回调
 * ui_shipais_start() 回到这里（见 ui_wifi_page.c 的 close）。 */
static void on_status_tap(void *ud)
{
    (void)ud;
    if (ui_wifi_page_is_open()) {
        return;
    }
    ui_wifi_page_show();
}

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
        if (v.x == 0 && v.y == 0) {
            return;      /* 手指按着没动：别把画面降级成 1/9 分辨率（白烧 60ms/帧） */
        }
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
        const bool tap = (s_touching && s_drag_dist < SDGOODS_TAP_SLOP);
        s_touching = false;
        if (tap) {
            lv_indev_t *indev = lv_indev_get_act();
            lv_point_t pt = { 0, 0 };
            if (indev) {
                lv_indev_get_point(indev, &pt);
            }
            /* 只攒计数，动作交给 tap_flush_async（单点 / 双击 / 三击见上面的说明）。
             *
             * ⚠️ 这里**绝不能**再补一帧全分辨率：整帧渲染实测 285~300 ms，
             * 而「双击的第二下」通常在 150~250 ms 后就按下 —— 一次同步重绘会把
             * 第二、三击整段吞掉，表现出来就是「双击偶尔不放大、三击反而放大」。
             * 点按没有拖动，画面本来就还是全分辨率的（只有 PRESSING 里位移过才降级），
             * 所以这里不重绘是安全的。 */
            queue_tap(pt.x, pt.y);
            return;
        }
        render_frame(1);           /* 拖动结束：补一帧全分辨率 */
        /* 拖动/缩放后重新取数（任务侧还会再按 800ms 去抖一次） */
        shipais_net_request(s_view.lat0, s_view.lon0, s_view.span);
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

/* ---------------------------------------------------------------------------
 * 电源键短按钩子（注册给平台层 sdgoods_set_power_short_handler）
 *
 * 平台默认动作是「熄屏 + 深度睡眠」。配网页底部那句 "按电源键返回" 要真的成立，
 * 就必须在这里消费掉短按，做成一级一级返回：
 *     浮窗打开      → 关浮窗（顺便清掉选中环）
 *     配网页在前台  → 关配网页，回地球仪
 *     地球仪主页    → return false，交回平台（熄屏 + 深睡，设备唯一的省电入口）
 *
 * 参考工程 VibecodingPet 的同一钩子写在 ui_home.c 的 ui_app_power_short_handler()，
 * 移植配网页时漏了注册 —— 于是配网页只能靠边缘滑动返回，电源键会直接睡过去。
 * ------------------------------------------------------------------------- */
bool ui_app_power_short_handler(void)
{
    if (ui_wifi_page_is_open()) {
        ui_wifi_page_back();
        return true;
    }
    if (s_pop) {
        on_popup_tap(NULL);
        return true;
    }
    return false;
}

/* ---------------------------------------------------------------------------
 * 开机自动回连（延迟发起 + 快重试）
 *
 * 为什么不能像参考工程那样在 main.c 里紧跟 sdgoods_wifi_init() 就 autoconnect：
 *   真机实测（2026-11-26）每次开机都以 reason=2 (AUTH_EXPIRE) 失败。射频刚点火、
 *   STA 还没扫完信道就发 auth 帧，AP 不应答；而平台把 2 归类为「凭据/握手错」
 *   （sdgoods_wifi.c 的 reason_is_auth_fail），直接判 FAILED 并进入 ~30 秒的慢通道。
 *   结果：凭据明明是对的，开机却要等半分钟才见到船。
 *   同一个 AP 在开机 6 秒后手动连是秒连的 —— 所以问题只是"太早"。
 *
 * 做法：
 *   ① 首屏起来后 FORCE_CONNECT_DELAY_US 才发起第一次回连（此时信道早已扫完）；
 *   ② 万一仍失败（FAILED），每 RETRY_US 快重试一次，最多 RETRY_MAX 次；
 *   ③ 次数用尽就交回平台的慢通道（指数退避 + 熄火省电），不在应用层无限重试，
 *      否则密码真错时会 8 秒一次地空转射频。
 * ------------------------------------------------------------------------- */
#define WIFI_AUTOCONN_DELAY_US  (3000LL * 1000)
#define WIFI_RETRY_US           (3LL * 1000 * 1000)
#define WIFI_RETRY_MAX          8

static int64_t s_wifi_autoconn_us;
static bool    s_wifi_autoconn_done;
static int64_t s_wifi_retry_us;
static int     s_wifi_retry_n;

static void wifi_autoconnect_tick(int64_t now)
{
    if (!s_wifi_autoconn_done) {
        if (now - s_wifi_autoconn_us < WIFI_AUTOCONN_DELAY_US) {
            return;
        }
        s_wifi_autoconn_done = true;
        if (sdgoods_wifi_state() != SDGOODS_WIFI_ST_CONNECTED &&
            sdgoods_wifi_saved_ssid()[0]) {
            const esp_err_t e = sdgoods_wifi_autoconnect();
            s_wifi_retry_us = now;
            ESP_LOGI(TAG, "autoconnect -> %s", esp_err_to_name(e));
        }
        return;
    }

    if (sdgoods_wifi_state() == SDGOODS_WIFI_ST_CONNECTED) {
        s_wifi_retry_n = 0;          /* 连上就清零，下次掉线还能再快重试 */
        return;
    }
    if (sdgoods_wifi_state() != SDGOODS_WIFI_ST_FAILED) {
        return;                      /* 还在 CONNECTING：别插一脚 */
    }
    if (s_wifi_retry_n >= WIFI_RETRY_MAX || !sdgoods_wifi_saved_ssid()[0]) {
        return;                      /* 交回平台慢通道 */
    }
    if (now - s_wifi_retry_us < WIFI_RETRY_US) {
        return;
    }
    s_wifi_retry_us = now;
    s_wifi_retry_n++;
    const esp_err_t e = sdgoods_wifi_autoconnect();
    ESP_LOGW(TAG, "wifi retry %d/%d -> %s", s_wifi_retry_n, WIFI_RETRY_MAX,
             esp_err_to_name(e));
}

void ui_shipais_start(void)
{
    if (s_scr) {
        lv_scr_load(s_scr);
        return;
    }

    extern void shipais_dbg_init(void);   /* 钉住调试命令所在的 .o（见 shipais_dbg.c 注释） */
    shipais_dbg_init();

    shipais_globe_init();
    shipais_net_start();
    shipais_net_request(s_view.lat0, s_view.lon0, s_view.span);

    /* 把 sdgoods_wifi_init() 在开机时点着的那把火先关掉。
     * 真机实测（2026-11-26，同一 AP 同一凭据）：
     *   · init 里 radio_up（t≈1.3s）→ 隔几秒再 connect  → 必以 reason=2 (AUTH_EXPIRE) 失败；
     *   · radio 关掉后由 connect() 自己 radio_up() 再紧邻着下发 connect → 70ms 内 associate。
     * 所以这里主动熄火，让 wifi_autoconnect_tick() 到点后的 sdgoods_wifi_autoconnect()
     * 走「从 0 点火」这条能一次成功的路径（顺带在开机头几秒省点电）。 */
    (void)sdgoods_wifi_radio_hold(false);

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
    /* 🔴 必须声明「有意交互」：平台的手势规范化（sdgoods_tap_normalize）把 lv_canvas
     * 一律当装饰物清掉 CLICKABLE 让触摸穿透 —— 这块画布恰恰是唯一的交互面
     * （拖动转球 / 点船弹卡片）。漏了这一行，真机上手怎么划都不动，
     * 且合成手势也收不到（日志里只有 "synth: 6 frames" 而没有一次 globe render）。 */
    sdgoods_tap_keep_interactive(s_canvas);
    lv_obj_add_event_cb(s_canvas, on_globe_event, LV_EVENT_PRESSED, NULL);
    lv_obj_add_event_cb(s_canvas, on_globe_event, LV_EVENT_PRESSING, NULL);
    lv_obj_add_event_cb(s_canvas, on_globe_event, LV_EVENT_RELEASED, NULL);

    /* 底部状态胶囊：宽度自适应文字，落在圆内（y=318 处圆弦半宽约 118px）。
     * 它同时是配网入口：没有它，设备第一次上电没有任何办法告诉它连哪个 AP。 */
    s_status = lv_label_create(s_scr);
    lv_obj_set_style_text_color(s_status, lv_color_make(0xAA, 0xC6, 0xB2), 0);
    lv_obj_set_style_bg_color(s_status, lv_color_make(0x10, 0x14, 0x12), 0);
    lv_obj_set_style_bg_opa(s_status, LV_OPA_80, 0);
    lv_obj_set_style_radius(s_status, 7, 0);
    lv_obj_set_style_pad_hor(s_status, 8, 0);
    lv_obj_set_style_pad_ver(s_status, 2, 0);
    render_status();
    lv_obj_align(s_status, LV_ALIGN_BOTTOM_MID, 0, -26);
    lv_obj_set_ext_click_area(s_status, 14);        /* 文字只有 16px 高，四周补热区 */
    sdgoods_tap_keep_interactive(s_status);         /* 平台的装饰物穿透会清 CLICKABLE */
    sdgoods_tap_bind(s_status, &s_status_ctx, on_status_tap, NULL);

    lv_scr_load(s_scr);

    /* ★★★ 接入标准应用框架（两行，顺序别改）★★★
       bind 必须在 lv_scr_load 之后 —— 它要往当前屏上挂手势捕获层。 */
    sdgoods_app_shell_bind(s_scr);                 /* 顶部下滑出控制中心（设置 / 关于 / 关机或退出） */
    sdgoods_app_shell_set_exit_cb(on_menu_exit);        /* 退出时清理（切屏后才回调） */
    sdgoods_set_power_short_handler(ui_app_power_short_handler);  /* 电源键「一级返回」 */

    /* 首帧：全分辨率 */
    render_frame(1);

    s_wifi_autoconn_us = esp_timer_get_time();   /* 回连延迟的起点（见 wifi_autoconnect_tick） */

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
    if (ui_wifi_page_is_open()) {
        ui_wifi_page_poll();     /* 扫描结果落地 / 连接状态刷新 */
        return;
    }

    const int64_t now = esp_timer_get_time();
    if (now - s_net_poll_us < 250 * 1000) {
        return;                  /* 4Hz 足够；每帧做这些等于白烧 CPU */
    }
    s_net_poll_us = now;

    wifi_autoconnect_tick(now);   /* 开机回连 / 失败快重试 */

    const bool online_before = s_shown_online;
    sync_markers();              /* 指针变了才重建 + 重绘 */

    if (s_pop && s_sel >= 0) {
        static uint32_t last_mmsi;
        const uint32_t mmsi = s_marks[s_sel].mmsi;
        if (mmsi != last_mmsi) {
            last_mmsi = mmsi;    /* 换了船：等档案回来再刷一次文字 */
        }
        shipais_vessel_t v;
        static bool had;
        const bool ready = shipais_net_vessel(mmsi, &v);
        if (ready != had) {
            had = ready;
            popup_render();
        }
    }

    if (s_status &&
        ((uint8_t)sdgoods_wifi_state() != s_shown_wifi ||
         shipais_net_online() != online_before)) {
        render_status();         /* 连上/断开、船数变化时同步状态栏 */
    }
}
