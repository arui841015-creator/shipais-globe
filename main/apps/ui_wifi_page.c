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
 * ui_wifi_page.c —— 完整配网页（列表 → 密码 → 连接状态）
 *
 * 为什么要单独一页，而不是把 ui_scan_page 改一改：
 *   ui_scan_page 是**只读的列表模板**（蓝牙也用它），它只会「扫一遍、列三行」。
 *   配网要多三步 —— 选中某个 AP、输入密码、盯连接结果 —— 而这三步都有状态要维护
 *   （当前选中项、键盘绑定、连接状态迁移）。塞进通用模板会把它变成四不像，
 *   所以这里另起一页，ui_scan_page 保持原样给蓝牙用。
 *
 * 分工（重要，别把边界搞混）：
 *   · **射频与凭据**全在平台层 sdgoods_wifi.h：scan_ap / connect / state / forget…
 *     本文件不认识 esp_wifi_*，也不直接读写 NVS；
 *   · **本文件只管界面**：画什么、点哪、什么时候把哪段文字换成哪段。
 *   这样换射频方案（例如以后改成 ESP-Hosted）时，这页一行都不用动。
 */

#include "ui_wifi_page.h"

#include <stdio.h>
#include <stdint.h>
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "lvgl.h"

#include "esp_timer.h"
#include "esp_log.h"
#include "sdgoods_i18n.h"      /* SDG_T：界面文案中英切换 */
#include "sdgoods_tap.h"       /* 点按位移守卫：滑列表时不会误触发某一项 */
#include "sdgoods_swipe_back.h"
#include "sdgoods_wifi.h"
#include "ui_shipais.h"   /* 关页时回到地球仪首屏 */

LV_FONT_DECLARE(si_yuan_black_icon_14);
LV_FONT_DECLARE(si_yuan_black_icon_16);
/* 数字/符号键盘的功能键文字（删除/符号/回退/确认）是中文，必须用 14 号中文字库；
 * 数字与符号键是 ASCII，走 lv_font_montserrat_24/28（大靶面要大字，见 gen 说明）。 */
LV_FONT_DECLARE(cn_font_14);

/* --------------------------------------------------------------------------- 布局常量
 * 圆屏 360×360：屏幕四角在物理屏外，越靠近上下边缘，可用宽度越窄。
 *   y=76  时弦宽 ±149（x 31..329）
 *   y=272 时弦宽 ±135（x 45..315）
 * 所以列表用 240 宽（x 60..300）一整条都在圆内，滚动到最后一行也不会被裁。
 */
#define AP_N      12          /* 列表最多显示 12 个 AP（够用且不必滚动太久） */
/* 扫描失败最多自动重试几轮、每轮间隔多少。
 * 为什么需要重试：连接尝试进行中（含开机自动回连）时，驱动会拒绝扫描并返回
 * ESP_ERR_WIFI_STATE —— 这是驱动状态约束，不是故障。真实现场：开机自动回连一个
 * 已经消失的 AP，用户在 20 秒内点开 WIFI 页，看到的是「扫描失败」而不是列表，
 * 而他正是来换网络的。重试到「连接尝试有结论」为止（25s 的 deadline 内必出结果）。
 * 15 轮 × 2s = 30s，刚好盖住那个窗口。 */
#define SCAN_TRIES_MAX 15
#define SCAN_RETRY_MS  2000
#define ROW_W     236
#define ROW_H     36
/* ⚠️ 别叫 LIST_X/Y/W/H：FreeRTOS 的 freertos/list.h 用 `LIST_H` 作 include guard
 * （components/freertos/.../list.h:63），同名会让本文件把那个宏改写成 196 ——
 * 之后任何 #include "list.h" 都会因 guard 已定义而被整份跳过（编译期静默失效）。 */
#define AP_LIST_X    60
#define AP_LIST_Y    76
#define AP_LIST_W    240
#define AP_LIST_H    196
#define PASS_HINT_Y 108

/* 数字 / 符号键盘的几何：264×164 摆在 (48,134)。
 * 为什么不再往下 6px：圆屏 y=304 处弦宽只有 ±130（x 50..310），而右下角 (312,304)
 * 到圆心 (180,180) 是 181.1 px > R=180 —— 键角会被圆切掉、真机按不中。
 * 取 y=134..298 后四角最远 177.1 px，整块都在圆内。
 * 键宽 60（数字）/ 42（符号），是 LVGL 矩阵键盘数字键（约 20px）的 3 倍面积。 */
#define PAD_X     48
#define PAD_Y     134
#define PAD_W     264
#define PAD_H     164

#define C_ROW     0x2A2A2A
#define C_ROW_HI  0x3A3A3A
#define C_GRAY    0x808080
#define C_GREEN   0x4CD964
#define C_RED     0xFF453A

#define C_KEY       0x333333   /* 普通键 */
#define C_KEY_FUNC  0x3F3F3F   /* 功能键（删除 / 符号 / 回退） */
#define C_KEY_OK    0x2E7D32   /* 确认键：绿色，与「已连接」同色系 */
#define C_KEY_DOWN  0x5A5A5A   /* 按下态 */

typedef enum {
    VIEW_LIST = 0,
    VIEW_PASS,
    VIEW_STATUS,
} wifi_view_t;

/* 状态页按钮的语义（文案随状态换，动作也随状态换） */
typedef enum {
    ACT_NONE = 0,
    ACT_CANCEL,     /* 连接中：放弃 */
    ACT_RETRY,      /* 失败：重试 */
    ACT_BACK,       /* 回列表 */
    ACT_FORGET,     /* 未连接但存着凭据：清掉这条记录 */
    ACT_DISCONNECT, /* 已连接：仅断开 */
} btn_act_t;

/* =========================================================================== 数字 / 符号键盘
 *
 * 为什么不让 LVGL 的 lv_keyboard 切到 NUMBER 模式了事：
 *   那套键盘是「12 列矩阵」，264 宽的键盘里单个数字键只有 ~20×40 px。手指接触面
 *   实测 63~79 px（见 sdgoods_swipe_up.c 的标定结论），数字键比指尖还窄 ⇒ 真机上
 *   点「1#」进数字模式后基本打不准。所以数字与符号各做一套自绘键盘：
 *     数字：4 列（3 列数字 + 1 列功能），单键 60×38
 *     符号：6 列，单键 42×36
 *   两者都放在 s_pass_view 里、与 lv_keyboard 同一位置叠放，同一时刻只显一套。
 *
 * 三套键盘的切换关系（这就是「回退」的语义所在）：
 *   字母（lv_keyboard，TEXT_LOWER）
 *     └─点键盘上的「1#」→ 数字键盘
 *          ├─ 符号 → 符号键盘
 *          ├─ 回退 → 回字母键盘（回到「初始化界面」）
 *          ├─ 删除 → 退格一个字符
 *          └─ 确认 → 直接发起连接
 *   符号键盘同样带 删除 / 回退 / 确认，且从符号键盘的「回退」也回字母键盘。
 */
typedef enum {
    KY_CHAR = 0,   /* 输出一个字符 */
    KY_DEL,        /* 删除：退格一个字符 */
    KY_OK,         /* 确认：发起连接 */
    KY_SYM,        /* 去符号键盘 */
    KY_BACK,       /* 回字母键盘（键盘初始化界面） */
} padkey_kind_t;

typedef struct {
    const char   *txt;    /* 键面文字：中文走 cn_font_14，ASCII 走大号 montserrat */
    padkey_kind_t kind;
    char          ch;     /* kind == KY_CHAR 时输出的字符 */
} padkey_t;

/* 数字键盘 14 键：0..9 = 数字（下标即布局顺序），10..13 = 功能键。
 * 功能键顺序与屏幕一致：删除 → 符号 → 回退，确认单独落在第 4 行右端。 */
static padkey_t s_num_keys[] = {
    { "1", KY_CHAR, '1' }, { "2", KY_CHAR, '2' }, { "3", KY_CHAR, '3' },
    { "4", KY_CHAR, '4' }, { "5", KY_CHAR, '5' }, { "6", KY_CHAR, '6' },
    { "7", KY_CHAR, '7' }, { "8", KY_CHAR, '8' }, { "9", KY_CHAR, '9' },
    { "0", KY_CHAR, '0' },
    { "删除", KY_DEL,  0 }, { "符号", KY_SYM,  0 },
    { "回退", KY_BACK, 0 }, { "确认", KY_OK,   0 },
};

/* 符号键盘 21 键：18 个符号（下标 0..17，6 列 × 3 行）+ 3 个功能键（18..20）。
 * 选的是 WiFi 密码里真会用到的符号；引号类（' " ` ~ \）刻意不放 —— 各家路由器
 * 对它们的转义不一致，输进去连不上还查不出原因。 */
static padkey_t s_sym_keys[] = {
    { "!", KY_CHAR, '!' }, { "@", KY_CHAR, '@' }, { "#", KY_CHAR, '#' },
    { "$", KY_CHAR, '$' }, { "%", KY_CHAR, '%' }, { "^", KY_CHAR, '^' },
    { "&", KY_CHAR, '&' }, { "*", KY_CHAR, '*' }, { "(", KY_CHAR, '(' },
    { ")", KY_CHAR, ')' }, { "-", KY_CHAR, '-' }, { "_", KY_CHAR, '_' },
    { "=", KY_CHAR, '=' }, { "+", KY_CHAR, '+' }, { ".", KY_CHAR, '.' },
    { ",", KY_CHAR, ',' }, { "?", KY_CHAR, '?' }, { "/", KY_CHAR, '/' },
    { "删除", KY_DEL,  0 }, { "回退", KY_BACK, 0 }, { "确认", KY_OK,   0 },
};

#define SYM_CHAR_N 18   /* 符号键个数：功能行从它开始 */

/* --------------------------------------------------------------------------- 状态 */
static lv_obj_t *s_scr;
static wifi_view_t s_view;

static sdgoods_wifi_ap_t s_aps[AP_N];
static volatile bool s_scan_done;
static volatile int  s_scan_n;        /* 最近一次扫描结果；<0 = 扫描失败 */
static TaskHandle_t  s_scan_task;
static int      s_scan_tries;         /* 已自动重试轮数 */
static int64_t  s_scan_retry_us;      /* 下一轮重试的时刻（0 = 没排期） */
static int s_sel = -1;                /* 当前选中（下标进 s_aps） */

/* 列表页 */
static lv_obj_t *s_list_view;
static lv_obj_t *s_status_lbl;
static sdgoods_tap_ctx_t s_status_ctx;
static lv_obj_t *s_list;
static lv_obj_t *s_empty_lbl;
static lv_obj_t *s_row[AP_N + 1];        /* slot 0 = 「重新扫描」，1..AP_N = AP */
static lv_obj_t *s_row_name[AP_N + 1];
static lv_obj_t *s_row_lock[AP_N + 1][2];/* 0=锁钩 1=锁体 */
static lv_obj_t *s_row_bar[AP_N + 1][4];
static sdgoods_tap_ctx_t s_row_ctx[AP_N + 1];
static char s_line_cache[64];         /* 顶部状态行上次的文本，避免每帧重设 */

/* 密码页 */
static lv_obj_t *s_pass_view;
static lv_obj_t *s_pass_ssid;
static lv_obj_t *s_pass_hint;
static lv_obj_t *s_pass_ta;
static lv_obj_t *s_kb;
static lv_obj_t *s_show_btn;
static lv_obj_t *s_show_lbl;
static sdgoods_tap_ctx_t s_show_ctx;
static const char *s_txt_show;
static const char *s_txt_hide;

/* 数字 / 符号键盘（与 lv_keyboard 同位叠放，见文件内「数字 / 符号键盘」注释） */
typedef enum {
    PAD_TEXT = 0,   /* lv_keyboard（字母，键盘初始化界面） */
    PAD_NUM,        /* 大号数字键盘 */
    PAD_SYM,        /* 符号键盘 */
} pad_view_t;

static lv_obj_t *s_num_kb;
static lv_obj_t *s_sym_kb;
static pad_view_t s_pad;
static sdgoods_tap_ctx_t s_num_ctx[sizeof(s_num_keys) / sizeof(s_num_keys[0])];
static sdgoods_tap_ctx_t s_sym_ctx[sizeof(s_sym_keys) / sizeof(s_sym_keys[0])];

/* 状态页 */
static lv_obj_t *s_stat_view;
static lv_obj_t *s_stat_title;
static lv_obj_t *s_stat_sub;
static lv_obj_t *s_stat_detail;
static lv_obj_t *s_spin;
static lv_obj_t *s_btn[2];
static lv_obj_t *s_btn_lbl[2];
static sdgoods_tap_ctx_t s_btn_ctx[2];
static btn_act_t s_act[2];
static sdgoods_wifi_state_t s_shown_state;

/* --------------------------------------------------------------------------- 小工具 */

static int rssi_bars(int8_t rssi)
{
    if (rssi >= -55) {
        return 4;
    }
    if (rssi >= -67) {
        return 3;
    }
    if (rssi >= -78) {
        return 2;
    }
    return 1;
}

/* 断开原因 → 人话。原因码见 IDF wifi_err_reason_t（这里刻意只写数字：
 * 界面层不该为了几个常量去 #include esp_wifi.h，那是平台层的知识）。 */
static const char *reason_text(int reason)
{
    switch (reason) {
    case SDGOODS_WIFI_REASON_TIMEOUT:           /* 平台自定义：关联上了但没拿到 IP */
        return SDG_T("连接超时，拿不到 IP", "Timeout, no IP");
    case 201:                                   /* NO_AP_FOUND */
        return SDG_T("找不到这个网络", "Network not found");
    case 2:                                     /* AUTH_EXPIRE */
    case 202:                                   /* AUTH_FAIL */
    case 15:                                    /* 4WAY_HANDSHAKE_TIMEOUT */
    case 204:                                   /* HANDSHAKE_TIMEOUT */
    case 14:                                    /* MIC_FAILURE */
    case 23:                                    /* 802_1X_AUTH_FAILED */
        return SDG_T("密码错误或加密不兼容", "Wrong password");
    case 200:                                   /* BEACON_TIMEOUT */
    case 4:                                     /* ASSOC_TIMEOUT */
        return SDG_T("信号丢失，请靠近路由器", "Signal lost");
    case 205:                                   /* CONNECTION_FAIL */
        return SDG_T("路由器拒绝连接", "Connection refused");
    default:
        return SDG_T("连接失败", "Connect failed");
    }
}

static lv_obj_t *make_label(lv_obj_t *parent, const lv_font_t *font, lv_color_t color)
{
    lv_obj_t *l = lv_label_create(parent);
    lv_obj_set_style_text_font(l, font, 0);
    lv_obj_set_style_text_color(l, color, 0);
    return l;
}

/* 装饰性小方块（信号柱 / 锁）：必须清 CLICKABLE，否则它会吃掉整行的点按。 */
static lv_obj_t *make_block(lv_obj_t *parent, lv_coord_t x, lv_coord_t y,
                            lv_coord_t w, lv_coord_t h, uint32_t color, lv_coord_t radius)
{
    lv_obj_t *o = lv_obj_create(parent);
    lv_obj_remove_style_all(o);
    lv_obj_set_size(o, w, h);
    lv_obj_set_pos(o, x, y);
    lv_obj_set_style_radius(o, radius, 0);
    lv_obj_set_style_bg_color(o, lv_color_hex(color), 0);
    lv_obj_set_style_bg_opa(o, LV_OPA_COVER, 0);
    lv_obj_clear_flag(o, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
    return o;
}

/* --------------------------------------------------------------------------- 视图切换 */

static void switch_view(wifi_view_t v)
{
    s_view = v;
    if (v == VIEW_LIST) {
        lv_obj_clear_flag(s_list_view, LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(s_pass_view, LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(s_stat_view, LV_OBJ_FLAG_HIDDEN);
    } else if (v == VIEW_PASS) {
        lv_obj_add_flag(s_list_view, LV_OBJ_FLAG_HIDDEN);
        lv_obj_clear_flag(s_pass_view, LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(s_stat_view, LV_OBJ_FLAG_HIDDEN);
    } else {
        lv_obj_add_flag(s_list_view, LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(s_pass_view, LV_OBJ_FLAG_HIDDEN);
        lv_obj_clear_flag(s_stat_view, LV_OBJ_FLAG_HIDDEN);
    }
}

/* --------------------------------------------------------------------------- 状态页 */

static void render_status(void);

static void set_button(int i, const char *text, btn_act_t act)
{
    s_act[i] = act;
    if (act == ACT_NONE || !text) {
        lv_obj_add_flag(s_btn[i], LV_OBJ_FLAG_HIDDEN);
        return;
    }
    lv_obj_clear_flag(s_btn[i], LV_OBJ_FLAG_HIDDEN);
    lv_label_set_text(s_btn_lbl[i], text);
}

/* 按钮数量不同时自动居中：一个按钮摆正中，两个按钮左右分列。 */
static void layout_buttons(int count)
{
    if (count >= 2) {
        lv_obj_set_pos(s_btn[0], 80, 238);
        lv_obj_set_pos(s_btn[1], 188, 238);
    } else {
        lv_obj_set_pos(s_btn[0], 134, 238);
        lv_obj_set_pos(s_btn[1], 188, 238);
    }
}

static void on_btn_tap(void *ud)
{
    const int i = (int)(intptr_t)ud;
    const btn_act_t act = (i == 0 || i == 1) ? s_act[i] : ACT_NONE;
    switch (act) {
    case ACT_CANCEL:
    case ACT_DISCONNECT:
        (void)sdgoods_wifi_disconnect();
        s_shown_state = (sdgoods_wifi_state_t)-1;
        render_status();
        break;
    case ACT_FORGET:
        (void)sdgoods_wifi_forget();
        s_shown_state = (sdgoods_wifi_state_t)-1;
        render_status();
        break;
    case ACT_RETRY:
        /* 重试沿用平台层记着的目标凭据 —— 界面从不保存密码（见 sdgoods_wifi.h）。 */
        (void)sdgoods_wifi_reconnect();
        s_shown_state = (sdgoods_wifi_state_t)-1;
        render_status();
        break;
    case ACT_BACK:
        switch_view(VIEW_LIST);
        break;
    default:
        break;
    }
}

static void render_status(void)
{
    const sdgoods_wifi_state_t st = sdgoods_wifi_state();
    s_shown_state = st;

    char buf[64];
    const char *saved = sdgoods_wifi_saved_ssid();
    switch (st) {
    case SDGOODS_WIFI_ST_CONNECTED: {
        lv_label_set_text(s_stat_title, SDG_T("已连接", "Connected"));
        lv_obj_set_style_text_color(s_stat_title, lv_color_hex(C_GREEN), 0);
        lv_label_set_text(s_stat_sub, sdgoods_wifi_sta_ssid());
        const char *ip = sdgoods_wifi_sta_ip();
        snprintf(buf, sizeof(buf), SDG_T("IP %s", "IP %s"), ip[0] ? ip : "-");
        lv_label_set_text(s_stat_detail, buf);
        lv_obj_add_flag(s_spin, LV_OBJ_FLAG_HIDDEN);
        set_button(0, SDG_T("断开", "Disconnect"), ACT_DISCONNECT);
        set_button(1, SDG_T("返回", "Back"), ACT_BACK);
        layout_buttons(2);
        break;
    }
    case SDGOODS_WIFI_ST_CONNECTING:
        lv_label_set_text(s_stat_title, SDG_T("正在连接", "Connecting"));
        lv_obj_set_style_text_color(s_stat_title, lv_color_white(), 0);
        lv_label_set_text(s_stat_sub, sdgoods_wifi_sta_ssid());
        lv_label_set_text(s_stat_detail, SDG_T("正在获取 IP...", "Getting IP..."));
        lv_obj_clear_flag(s_spin, LV_OBJ_FLAG_HIDDEN);
        set_button(0, SDG_T("取消", "Cancel"), ACT_CANCEL);
        set_button(1, NULL, ACT_NONE);
        layout_buttons(1);
        break;
    case SDGOODS_WIFI_ST_FAILED:
        lv_label_set_text(s_stat_title, SDG_T("连接失败", "Failed"));
        lv_obj_set_style_text_color(s_stat_title, lv_color_hex(C_RED), 0);
        lv_label_set_text(s_stat_sub, sdgoods_wifi_sta_ssid());
        lv_label_set_text(s_stat_detail, reason_text(sdgoods_wifi_last_reason()));
        lv_obj_add_flag(s_spin, LV_OBJ_FLAG_HIDDEN);
        set_button(0, SDG_T("重试", "Retry"), ACT_RETRY);
        set_button(1, SDG_T("返回", "Back"), ACT_BACK);
        layout_buttons(2);
        break;
    default:
        lv_label_set_text(s_stat_title, SDG_T("未连接", "Not connected"));
        lv_obj_set_style_text_color(s_stat_title, lv_color_white(), 0);
        lv_label_set_text(s_stat_sub, saved);
        /* 存着凭据却没连上 = 那条记录已经没用了（换密码、AP 搬走）。
         * 不给「忘记」的话，用户只能眼睁睁看着开机自动重连一次次失败。 */
        lv_label_set_text(s_stat_detail, saved[0]
                          ? SDG_T("可忘记这条记录，或在列表里重选网络",
                                  "Forget it, or pick another network")
                          : SDG_T("在列表里选一个网络", "Pick a network"));
        lv_obj_add_flag(s_spin, LV_OBJ_FLAG_HIDDEN);
        if (saved[0]) {
            set_button(0, SDG_T("忘记此网络", "Forget"), ACT_FORGET);
            set_button(1, SDG_T("返回", "Back"), ACT_BACK);
            layout_buttons(2);
        } else {
            set_button(0, SDG_T("返回", "Back"), ACT_BACK);
            set_button(1, NULL, ACT_NONE);
            layout_buttons(1);
        }
        break;
    }
}

/* 顶部状态行点一下进状态页。为什么需要这个入口：状态页原本只能从「点当前已连上的
 * 那行」进；一旦那个 AP 挪走了/关了，它就既不在扫描列表里、也就再也点不到，
 * 用户于是看不到「为什么连不上」，更没法清掉那条废掉的凭据。 */
static void on_status_tap(void *ud)
{
    (void)ud;
    s_shown_state = (sdgoods_wifi_state_t)-1;
    render_status();
    switch_view(VIEW_STATUS);
}

/* --------------------------------------------------------------------------- 密码页 */

static void update_show_btn(void)
{
    const bool plain = !lv_textarea_get_password_mode(s_pass_ta);
    lv_label_set_text(s_show_lbl, plain ? s_txt_hide : s_txt_show);
}

static void on_show_tap(void *ud)
{
    (void)ud;
    const bool plain = lv_textarea_get_password_mode(s_pass_ta);
    lv_textarea_set_password_mode(s_pass_ta, !plain);   /* 明文 ⇄ 密文 */
    update_show_btn();
}

static void do_connect(int idx, const char *pass)
{
    s_sel = idx;
    s_shown_state = (sdgoods_wifi_state_t)-1;   /* 强制 render_status 重画 */
    (void)sdgoods_wifi_connect(s_aps[idx].ssid, pass);
    render_status();
    switch_view(VIEW_STATUS);
}

static void submit_password(void)
{
    if (s_sel < 0 || s_sel >= AP_N) {
        return;
    }
    const char *p = lv_textarea_get_text(s_pass_ta);
    if (!p) {
        p = "";
    }
    /* 加密网络空密码就别发了：发出去必然是一次「密码错误」，
     * 用户还得等握手超时才看到结果，不如当场拦住。 */
    if (p[0] == 0 && s_aps[s_sel].authmode != 0) {
        lv_label_set_text(s_pass_hint, SDG_T("请先输入密码", "Password required"));
        lv_obj_set_style_text_color(s_pass_hint, lv_color_hex(C_RED), 0);
        return;
    }
    do_connect(s_sel, p);
}

/* 显示哪一套键盘：三套同位叠放，只放一套出来。
 * 用 HIDDEN 而不是删了重建 —— 重建 lv_keyboard 会丢掉它绑定的 textarea 与光标位置。 */
static void show_pad(pad_view_t p)
{
    s_pad = p;
    lv_obj_t *objs[3] = { s_kb, s_num_kb, s_sym_kb };
    for (int i = 0; i < 3; i++) {
        if (!objs[i]) {
            continue;
        }
        if ((int)p == i) {
            lv_obj_clear_flag(objs[i], LV_OBJ_FLAG_HIDDEN);
        } else {
            lv_obj_add_flag(objs[i], LV_OBJ_FLAG_HIDDEN);
        }
    }
    /* 回字母键盘时把模式复位：状态是**记在键盘对象里**的，不复位的话上次点过
     * 「1#」、这次一露出来还是符号页，用户会以为「回退没生效」。
     * （lv_keyboard_set_mode 只改 map、不发事件，所以不会绕回 on_kb_event。） */
    if (p == PAD_TEXT && s_kb) {
        lv_keyboard_set_mode(s_kb, LV_KEYBOARD_MODE_TEXT_LOWER);
    }
}

/* 数字 / 符号键盘的统一回调（user_data 就是那张静态按键表的条目） */
static void on_pad_key(void *ud)
{
    const padkey_t *k = (const padkey_t *)ud;
    if (!k || !s_pass_ta) {
        return;
    }
    switch (k->kind) {
    case KY_CHAR:
        lv_textarea_add_char(s_pass_ta, (uint32_t)(unsigned char)k->ch);
        /* 之前因为空密码拦过一次，这里给个即时反馈：有输入就把红字还原 */
        if (s_pad == PAD_NUM || s_pad == PAD_SYM) {
            lv_label_set_text(s_pass_hint, SDG_T("输入密码", "Enter password"));
            lv_obj_set_style_text_color(s_pass_hint, lv_color_hex(C_GRAY), 0);
        }
        break;
    case KY_DEL:
        lv_textarea_del_char(s_pass_ta);   /* 退格一个字符（删光标前那一格） */
        break;
    case KY_OK:
        submit_password();
        break;
    case KY_SYM:
        show_pad(PAD_SYM);
        break;
    case KY_BACK:
        show_pad(PAD_TEXT);
        break;
    default:
        break;
    }
}

static void on_kb_event(lv_event_t *e)
{
    const lv_event_code_t code = lv_event_get_code(e);
    if (code == LV_EVENT_READY) {          /* 键盘上的 ✓ */
        submit_password();
    } else if (code == LV_EVENT_CANCEL) {  /* 键盘上的收起键 */
        switch_view(VIEW_LIST);
    } else if (code == LV_EVENT_VALUE_CHANGED) {
        /* 字母键盘左下角的「1#」。⚠️ 读源码（lv_keyboard.c:297）：8.3 里这个键切的是
         * **LV_KEYBOARD_MODE_SPECIAL**（不是 NUMBER），而且它是**直接改
         * keyboard->mode + 重铺键位**、不发任何事件 —— 所以这里只能在本事件里
         * 读取当前模式来判断（不是靠捕获它发的信号）。
         * 那套 SPECIAL 键太小（单键约 20px），一律换成我们的大号数字键盘。 */
        const lv_keyboard_mode_t m = lv_keyboard_get_mode(s_kb);
        if (m == LV_KEYBOARD_MODE_SPECIAL || m == LV_KEYBOARD_MODE_NUMBER) {
            show_pad(PAD_NUM);
        }
    }
}

static void show_pass(int idx)
{
    s_sel = idx;
    lv_label_set_text(s_pass_ssid, s_aps[idx].ssid);
    lv_label_set_text(s_pass_hint, SDG_T("输入密码", "Enter password"));
    lv_obj_set_style_text_color(s_pass_hint, lv_color_hex(C_GRAY), 0);
    lv_textarea_set_text(s_pass_ta, "");
    lv_textarea_set_password_mode(s_pass_ta, true);
    update_show_btn();
    lv_keyboard_set_textarea(s_kb, s_pass_ta);
    show_pad(PAD_TEXT);      /* 每次进来都从「键盘初始化界面」起 */
    switch_view(VIEW_PASS);
}

/* --------------------------------------------------------------------------- 列表页 */

static void start_scan(void);

static void on_ap_selected(int idx)
{
    if (idx < 0 || idx >= AP_N) {
        return;
    }
    /* 点的就是当前已连上的那个：直接进状态页（能看到 IP，也能断开） */
    if (sdgoods_wifi_state() == SDGOODS_WIFI_ST_CONNECTED &&
        strcmp(sdgoods_wifi_sta_ssid(), s_aps[idx].ssid) == 0) {
        s_sel = idx;
        s_shown_state = (sdgoods_wifi_state_t)-1;
        render_status();
        switch_view(VIEW_STATUS);
        return;
    }
    if (s_aps[idx].authmode == 0) {
        do_connect(idx, "");       /* 开放网络：不问密码，直接连 */
        return;
    }
    show_pass(idx);
}

static void on_row_tap(void *ud)
{
    const int slot = (int)(intptr_t)ud;
    if (slot == 0) {
        start_scan();
        return;
    }
    if (s_scan_n > 0 && slot - 1 < s_scan_n) {
        on_ap_selected(slot - 1);
    }
}

static void make_row(lv_obj_t *parent, int slot)
{
    lv_obj_t *row = lv_obj_create(parent);
    lv_obj_remove_style_all(row);
    lv_obj_set_size(row, ROW_W, ROW_H);
    lv_obj_set_style_radius(row, ROW_H / 2, 0);
    lv_obj_set_style_bg_color(row, lv_color_hex(C_ROW), 0);
    lv_obj_set_style_bg_opa(row, LV_OPA_COVER, 0);
    lv_obj_clear_flag(row, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *name = make_label(row, &si_yuan_black_icon_14, lv_color_white());
    lv_label_set_long_mode(name, LV_LABEL_LONG_DOT);
    lv_obj_set_width(name, 152);
    lv_obj_set_pos(name, 12, 10);
    lv_label_set_text(name, slot == 0 ? SDG_T("重新扫描", "Rescan") : "");
    if (slot == 0) {
        /* 「重新扫描」不是网络：不上信号柱、不上锁 */
        lv_obj_set_style_text_color(name, lv_color_hex(C_GRAY), 0);
        s_row[slot] = row;
        s_row_name[slot] = name;
        sdgoods_tap_bind(row, &s_row_ctx[slot], on_row_tap, (void *)(intptr_t)slot);
        return;
    }

    /* 锁：钩 + 体，两小块拼出来（用字体里的 🔒 会是方框，见 gen_fonts 的说明） */
    s_row_lock[slot][0] = make_block(row, 176, 14, 6, 6, C_GRAY, 3);
    lv_obj_set_style_bg_opa(s_row_lock[slot][0], LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(s_row_lock[slot][0], 1, 0);
    lv_obj_set_style_border_color(s_row_lock[slot][0], lv_color_hex(C_GRAY), 0);
    lv_obj_set_style_border_opa(s_row_lock[slot][0], LV_OPA_COVER, 0);
    s_row_lock[slot][1] = make_block(row, 175, 19, 8, 7, C_GRAY, 1);

    static const lv_coord_t bar_h[4] = {5, 8, 11, 14};
    for (int b = 0; b < 4; b++) {
        s_row_bar[slot][b] = make_block(row, 200 + b * 7, 26 - bar_h[b],
                                        4, bar_h[b], 0x555555, 1);
    }

    s_row[slot] = row;
    s_row_name[slot] = name;
    sdgoods_tap_bind(row, &s_row_ctx[slot], on_row_tap, (void *)(intptr_t)slot);
}

static void apply_scan(void)
{
    /* 扫描失败先别急着报错：多半是「驱动正在连接，暂时不让扫」。
     * 排一轮重试，界面上保持「正在扫描...」——把「忙」显示成「失败」会把人带偏。 */
    if (s_scan_n < 0 && s_scan_tries < SCAN_TRIES_MAX) {
        s_scan_tries++;
        s_scan_retry_us = esp_timer_get_time() + (int64_t)SCAN_RETRY_MS * 1000;
        lv_label_set_text(s_empty_lbl, SDG_T("正在扫描...", "Scanning..."));
        lv_obj_clear_flag(s_empty_lbl, LV_OBJ_FLAG_HIDDEN);
        return;
    }

    const int n = (s_scan_n < 0) ? 0 : s_scan_n;
    for (int i = 0; i < AP_N; i++) {
        const int slot = i + 1;
        if (i < n) {
            lv_label_set_text(s_row_name[slot], s_aps[i].ssid);
            lv_obj_clear_flag(s_row[slot], LV_OBJ_FLAG_HIDDEN);
            const int bars = rssi_bars(s_aps[i].rssi);
            for (int b = 0; b < 4; b++) {
                lv_obj_set_style_bg_color(s_row_bar[slot][b],
                                          (b < bars) ? lv_color_white()
                                                     : lv_color_hex(0x555555), 0);
            }
            const bool locked = (s_aps[i].authmode != 0);
            for (int k = 0; k < 2; k++) {
                if (locked) {
                    lv_obj_clear_flag(s_row_lock[slot][k], LV_OBJ_FLAG_HIDDEN);
                } else {
                    lv_obj_add_flag(s_row_lock[slot][k], LV_OBJ_FLAG_HIDDEN);
                }
            }
        } else {
            lv_obj_add_flag(s_row[slot], LV_OBJ_FLAG_HIDDEN);
        }
    }
    if (n == 0) {
        /* 区分「真没有 AP」和「扫描本身失败」：两者的处置完全不同
         * （前者换个位置，后者是固件/射频问题）。 */
        lv_label_set_text(s_empty_lbl, (s_scan_n < 0)
                             ? SDG_T("扫描失败，请重试", "Scan failed, try again")
                             : SDG_T("附近没有可用网络", "No network found"));
        lv_obj_clear_flag(s_empty_lbl, LV_OBJ_FLAG_HIDDEN);
    } else {
        lv_obj_add_flag(s_empty_lbl, LV_OBJ_FLAG_HIDDEN);
    }
    /* 扫描完把列表滚回顶部：否则上次停在底部的列表会让用户以为没扫到东西 */
    lv_obj_scroll_to_y(s_list, 0, LV_ANIM_OFF);
}

static void scan_task(void *arg)
{
    (void)arg;
    const int n = sdgoods_wifi_scan_ap(s_aps, AP_N);
    s_scan_n = n;
    s_scan_done = true;
    s_scan_task = NULL;
    vTaskDelete(NULL);
}

/* 真正发起一轮扫描（不重置重试计数，供重试路径使用） */
static void scan_begin(void)
{
    if (s_scan_task) {
        return;   /* 上一轮还没跑完 */
    }
    /* 先把上一轮的行藏起来：否则「正在扫描...」会压在旧列表上，看起来像乱码。 */
    for (int slot = 1; slot <= AP_N; slot++) {
        lv_obj_add_flag(s_row[slot], LV_OBJ_FLAG_HIDDEN);
    }
    lv_label_set_text(s_empty_lbl, SDG_T("正在扫描...", "Scanning..."));
    lv_obj_clear_flag(s_empty_lbl, LV_OBJ_FLAG_HIDDEN);
    s_scan_done = false;
    s_scan_n = -1;
    xTaskCreate(scan_task, "wifi_scan", 4096, NULL, 5, &s_scan_task);
}

/* 用户主动要求扫描（打开页面 / 点「重新扫描」）：重试计数归零 */
static void start_scan(void)
{
    s_scan_tries = 0;
    s_scan_retry_us = 0;
    scan_begin();
}

/* 顶部状态行：只在文本真的变了才重设 label，避免每帧无谓重绘。 */
static void update_status_line(void)
{
    const sdgoods_wifi_state_t st = sdgoods_wifi_state();
    char buf[64];
    switch (st) {
    case SDGOODS_WIFI_ST_CONNECTED:
        snprintf(buf, sizeof(buf), SDG_T("已连接 %s", "Connected %s"),
                 sdgoods_wifi_sta_ip());
        break;
    case SDGOODS_WIFI_ST_CONNECTING:
        snprintf(buf, sizeof(buf), SDG_T("正在连接 %s", "Connecting %s"),
                 sdgoods_wifi_sta_ssid());
        break;
    case SDGOODS_WIFI_ST_FAILED:
        snprintf(buf, sizeof(buf), "%s", SDG_T("连接失败", "Connect failed"));
        break;
    default: {
        const char *saved = sdgoods_wifi_saved_ssid();
        if (saved[0]) {
            snprintf(buf, sizeof(buf), SDG_T("未连接（已存 %s）", "Offline (%s saved)"), saved);
        } else {
            snprintf(buf, sizeof(buf), "%s", SDG_T("未连接", "Not connected"));
        }
        break;
    }
    }
    if (strcmp(buf, s_line_cache) == 0) {
        return;
    }
    strlcpy(s_line_cache, buf, sizeof(s_line_cache));
    lv_label_set_text(s_status_lbl, buf);
    lv_obj_set_style_text_color(s_status_lbl,
        (st == SDGOODS_WIFI_ST_CONNECTED) ? lv_color_hex(C_GREEN) : lv_color_hex(C_GRAY), 0);
}

/* --------------------------------------------------------------------------- 建屏 */

static void build_list_view(lv_obj_t *root)
{
    s_list_view = lv_obj_create(root);
    lv_obj_remove_style_all(s_list_view);
    lv_obj_set_size(s_list_view, 360, 360);
    lv_obj_set_pos(s_list_view, 0, 0);
    lv_obj_clear_flag(s_list_view, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *title = make_label(s_list_view, &si_yuan_black_icon_16, lv_color_white());
    lv_label_set_text(title, "WIFI");
    lv_obj_align(title, LV_ALIGN_TOP_MID, 0, 28);

    s_status_lbl = make_label(s_list_view, &si_yuan_black_icon_14, lv_color_hex(C_GRAY));
    lv_label_set_long_mode(s_status_lbl, LV_LABEL_LONG_DOT);
    lv_obj_set_width(s_status_lbl, 300);
    lv_obj_set_style_text_align(s_status_lbl, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_align(s_status_lbl, LV_ALIGN_TOP_MID, 0, 54);
    /* 这一行本身就是「当前网络状态」，可点进状态页（见 on_status_tap 的说明）。
     * 高度只有 14px，四周补一圈热区，不然很难点中。
     * keep_interactive 必须先于 bind：平台的「装饰物穿透」会把 label 的 CLICKABLE
     * 清掉（sdgoods_tap.c:124），不声明一句就永远收不到点按。 */
    lv_obj_set_ext_click_area(s_status_lbl, 12);
    sdgoods_tap_keep_interactive(s_status_lbl);
    sdgoods_tap_bind(s_status_lbl, &s_status_ctx, on_status_tap, NULL);

    s_list = lv_obj_create(s_list_view);
    lv_obj_remove_style_all(s_list);
    lv_obj_set_size(s_list, AP_LIST_W, AP_LIST_H);
    lv_obj_set_pos(s_list, AP_LIST_X, AP_LIST_Y);
    lv_obj_set_flex_flow(s_list, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(s_list, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_row(s_list, 4, 0);
    lv_obj_set_style_pad_top(s_list, 2, 0);
    lv_obj_set_style_pad_bottom(s_list, 2, 0);
    lv_obj_set_scroll_dir(s_list, LV_DIR_VER);
    lv_obj_set_scrollbar_mode(s_list, LV_SCROLLBAR_MODE_OFF);

    for (int slot = 0; slot <= AP_N; slot++) {
        make_row(s_list, slot);
        if (slot > 0) {
            lv_obj_add_flag(s_row[slot], LV_OBJ_FLAG_HIDDEN);
        }
    }

    s_empty_lbl = make_label(s_list_view, &si_yuan_black_icon_14, lv_color_hex(C_GRAY));
    lv_label_set_text(s_empty_lbl, "");
    lv_obj_align(s_empty_lbl, LV_ALIGN_TOP_MID, 0, 150);
    lv_obj_add_flag(s_empty_lbl, LV_OBJ_FLAG_HIDDEN);

    lv_obj_t *hint = make_label(s_list_view, &si_yuan_black_icon_14, lv_color_hex(C_GRAY));
    lv_label_set_text(hint, SDG_T("按电源键返回", "Power key to go back"));
    lv_obj_align(hint, LV_ALIGN_TOP_MID, 0, 292);
}

/* ---- 一个键：圆角块 + 居中文字 + 位移守卫（不能用 LV_EVENT_CLICKED，见 sdgoods_tap.h） ---- */
static void make_pad_key(lv_obj_t *parent, lv_coord_t x, lv_coord_t y,
                         lv_coord_t w, lv_coord_t h, padkey_t *k,
                         const lv_font_t *font, uint32_t bg, sdgoods_tap_ctx_t *ctx)
{
    lv_obj_t *b = lv_btn_create(parent);
    lv_obj_set_pos(b, x, y);
    lv_obj_set_size(b, w, h);
    lv_obj_set_style_radius(b, 8, 0);
    lv_obj_set_style_bg_color(b, lv_color_hex(bg), 0);
    lv_obj_set_style_bg_opa(b, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(b, 0, 0);
    lv_obj_set_style_shadow_width(b, 0, 0);
    lv_obj_set_style_bg_color(b, lv_color_hex(C_KEY_DOWN), LV_STATE_PRESSED);
    lv_obj_t *l = make_label(b, font, lv_color_white());
    lv_label_set_text(l, k->txt);
    lv_obj_center(l);
    sdgoods_tap_bind(b, ctx, on_pad_key, k);
}

/* 数字键盘：3×3 数字 + 第 4 行「0」横跨三列 + 右侧功能列（删除/符号/回退/确认）。
 * 「0」横跨是为了不留一个 60px 的空洞 —— 空缺比宽键更让人犹豫。 */
static void build_num_pad(lv_obj_t *root)
{
    s_num_kb = lv_obj_create(root);
    lv_obj_remove_style_all(s_num_kb);
    lv_obj_set_size(s_num_kb, PAD_W, PAD_H);
    lv_obj_set_pos(s_num_kb, PAD_X, PAD_Y);
    lv_obj_clear_flag(s_num_kb, LV_OBJ_FLAG_SCROLLABLE);

    /* 4 列：数字 60 宽，功能列 78 宽（两字中文 + 余量）；列间隔 2，行间隔 4 */
    static const lv_coord_t col_x[4] = { 0, 62, 124, 186 };
    static const lv_coord_t col_w[4] = { 60, 60, 60, 78 };
    static const lv_coord_t row_y[4] = { 0, 42, 84, 126 };

    int k = 0;
    for (int r = 0; r < 3; r++) {
        for (int c = 0; c < 3; c++, k++) {
            make_pad_key(s_num_kb, col_x[c], row_y[r], col_w[c], 38,
                         &s_num_keys[k], &lv_font_montserrat_28, C_KEY, &s_num_ctx[k]);
        }
    }
    make_pad_key(s_num_kb, 0, row_y[3], 184, 38,
                 &s_num_keys[9], &lv_font_montserrat_28, C_KEY, &s_num_ctx[9]);

    /* 功能列顺序与屏幕自上而下一致：删除 → 符号 → 回退，确认压在最右下（拇指位） */
    for (int i = 0; i < 4; i++) {
        const int idx = 10 + i;
        make_pad_key(s_num_kb, col_x[3], row_y[i], col_w[3], 38, &s_num_keys[idx],
                     &cn_font_14, (s_num_keys[idx].kind == KY_OK) ? C_KEY_OK : C_KEY_FUNC,
                     &s_num_ctx[idx]);
    }
}

/* 符号键盘：6 列 × 3 行符号 + 底部一行功能键（删除 / 回退 / 确认） */
static void build_sym_pad(lv_obj_t *root)
{
    s_sym_kb = lv_obj_create(root);
    lv_obj_remove_style_all(s_sym_kb);
    lv_obj_set_size(s_sym_kb, PAD_W, PAD_H);
    lv_obj_set_pos(s_sym_kb, PAD_X, PAD_Y);
    lv_obj_clear_flag(s_sym_kb, LV_OBJ_FLAG_SCROLLABLE);

    /* 6 列 × 42 + 5 间隔 × 2 = 262（留 2px 不撑满，避免右沿压到圆边） */
    static const lv_coord_t col_x[6] = { 0, 44, 88, 132, 176, 220 };
    static const lv_coord_t row_y[3] = { 0, 40, 80 };

    int k = 0;
    for (int r = 0; r < 3; r++) {
        for (int c = 0; c < 6; c++, k++) {
            make_pad_key(s_sym_kb, col_x[c], row_y[r], 42, 36,
                         &s_sym_keys[k], &lv_font_montserrat_24, C_KEY, &s_sym_ctx[k]);
        }
    }

    /* 功能行高 44（比符号键高）：确认是这一屏唯一的「出口」，给它最大的靶面 */
    static const lv_coord_t fx[3] = { 0, 89, 178 };
    for (int i = 0; i < 3; i++) {
        const int idx = SYM_CHAR_N + i;
        make_pad_key(s_sym_kb, fx[i], 120, 85, 44, &s_sym_keys[idx], &cn_font_14,
                     (s_sym_keys[idx].kind == KY_OK) ? C_KEY_OK : C_KEY_FUNC, &s_sym_ctx[idx]);
    }
}

static void build_pass_view(lv_obj_t *root)
{
    s_pass_view = lv_obj_create(root);
    lv_obj_remove_style_all(s_pass_view);
    lv_obj_set_size(s_pass_view, 360, 360);
    lv_obj_set_pos(s_pass_view, 0, 0);
    lv_obj_clear_flag(s_pass_view, LV_OBJ_FLAG_SCROLLABLE);

    s_pass_ssid = make_label(s_pass_view, &si_yuan_black_icon_14, lv_color_white());
    lv_label_set_long_mode(s_pass_ssid, LV_LABEL_LONG_DOT);
    lv_obj_set_width(s_pass_ssid, 240);
    lv_obj_set_style_text_align(s_pass_ssid, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_align(s_pass_ssid, LV_ALIGN_TOP_MID, 0, 20);

    s_pass_hint = make_label(s_pass_view, &si_yuan_black_icon_14, lv_color_hex(C_GRAY));
    lv_label_set_text(s_pass_hint, SDG_T("输入密码", "Enter password"));
    lv_obj_align(s_pass_hint, LV_ALIGN_TOP_MID, 0, 44);

    s_pass_ta = lv_textarea_create(s_pass_view);
    lv_obj_set_size(s_pass_ta, 220, 36);
    lv_obj_align(s_pass_ta, LV_ALIGN_TOP_MID, 0, 66);
    lv_textarea_set_one_line(s_pass_ta, true);
    lv_textarea_set_password_mode(s_pass_ta, true);
    lv_textarea_set_max_length(s_pass_ta, 64);
    lv_textarea_set_placeholder_text(s_pass_ta, SDG_T("密码", "Password"));
    lv_obj_set_style_text_font(s_pass_ta, &si_yuan_black_icon_14, 0);
    lv_obj_set_style_text_color(s_pass_ta, lv_color_white(), 0);
    lv_obj_set_style_bg_color(s_pass_ta, lv_color_hex(C_ROW), 0);
    lv_obj_set_style_bg_opa(s_pass_ta, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(s_pass_ta, 8, 0);
    lv_obj_set_style_border_width(s_pass_ta, 0, 0);
    lv_obj_set_style_pad_all(s_pass_ta, 6, 0);

    /* 明文开关：不用 lv_checkbox —— 它的勾选符号取自字体里的私有区图标，
     * 换成本工程的中文字体后会变方框。一个会改字的按钮更稳。 */
    s_txt_show = SDG_T("显示密码", "Show");
    s_txt_hide = SDG_T("隐藏密码", "Hide");
    s_show_btn = lv_btn_create(s_pass_view);
    lv_obj_set_size(s_show_btn, 88, 24);
    lv_obj_align(s_show_btn, LV_ALIGN_TOP_MID, 0, PASS_HINT_Y);
    lv_obj_set_style_radius(s_show_btn, 12, 0);
    lv_obj_set_style_bg_color(s_show_btn, lv_color_hex(C_ROW), 0);
    lv_obj_set_style_bg_opa(s_show_btn, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(s_show_btn, 0, 0);
    lv_obj_set_style_shadow_width(s_show_btn, 0, 0);
    s_show_lbl = make_label(s_show_btn, &si_yuan_black_icon_14, lv_color_hex(C_GRAY));
    lv_label_set_text(s_show_lbl, s_txt_show);
    lv_obj_center(s_show_lbl);
    sdgoods_tap_bind(s_show_btn, &s_show_ctx, on_show_tap, NULL);

    /* 键盘：264×168 放在 y=136。这个尺寸不是随手定的 —— 圆屏越靠下弦宽越窄，
     * 168 高让底边落在 y=304（弦宽 ±134 ⇒ x 46..314），264 宽刚刚在圆内；
     * 再宽再低，左下右下的按键就会被屏幕边缘切掉，永远点不到。 */
    s_kb = lv_keyboard_create(s_pass_view);
    lv_obj_set_size(s_kb, 264, 168);
    lv_obj_align(s_kb, LV_ALIGN_TOP_MID, 0, 136);
    lv_keyboard_set_mode(s_kb, LV_KEYBOARD_MODE_TEXT_LOWER);
    lv_keyboard_set_textarea(s_kb, s_pass_ta);
    /* 键盘默认是主题的浅色皮肤，压在这块深色界面上像贴了张白纸 —— 统一成深色。
     * 字体保持主题默认（montserrat_14）：它带 LV_SYMBOL_OK / 退格等私有区图标，
     * 换成本工程的中文字体会让这些键变方框。 */
    lv_obj_set_style_bg_color(s_kb, lv_color_hex(0x0A0A0A), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(s_kb, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_style_pad_all(s_kb, 3, LV_PART_MAIN);
    lv_obj_set_style_bg_color(s_kb, lv_color_hex(0x333333), LV_PART_ITEMS);
    lv_obj_set_style_bg_opa(s_kb, LV_OPA_COVER, LV_PART_ITEMS);
    lv_obj_set_style_text_color(s_kb, lv_color_white(), LV_PART_ITEMS);
    lv_obj_set_style_border_width(s_kb, 0, LV_PART_ITEMS);
    lv_obj_set_style_radius(s_kb, 4, LV_PART_ITEMS);
    lv_obj_set_style_bg_color(s_kb, lv_color_hex(0x666666), LV_PART_ITEMS | LV_STATE_PRESSED);
    /* ⚠️ 不要给 LV_PART_ITEMS|LV_STATE_CHECKED 上色：LVGL 8.3 的键盘把「按键宽度」
     *    和「控制位」编码在同一个整数里，几个功能键（1# / ABC / ⌫ / ↵ / < > ✓）
     *    的编码恰好命中 CHECKED 位，于是它们会整片显示成高亮色，看起来像坏了。
     *    实测：加了这条之后半个键盘都变蓝。要体现大小写切换，靠字母本身变大小写就够。 */
    lv_obj_add_event_cb(s_kb, on_kb_event, LV_EVENT_ALL, NULL);

    /* 数字 / 符号键盘：与上面这套同位叠放，默认全部隐藏（由 show_pad 决定露哪套） */
    build_num_pad(s_pass_view);
    build_sym_pad(s_pass_view);
    show_pad(PAD_TEXT);
}

static void build_stat_view(lv_obj_t *root)
{
    s_stat_view = lv_obj_create(root);
    lv_obj_remove_style_all(s_stat_view);
    lv_obj_set_size(s_stat_view, 360, 360);
    lv_obj_set_pos(s_stat_view, 0, 0);
    lv_obj_clear_flag(s_stat_view, LV_OBJ_FLAG_SCROLLABLE);

    s_spin = lv_spinner_create(s_stat_view, 1000, 60);
    lv_obj_set_size(s_spin, 36, 36);
    lv_obj_align(s_spin, LV_ALIGN_TOP_MID, 0, 62);
    lv_obj_set_style_arc_color(s_spin, lv_color_white(), LV_PART_INDICATOR);
    lv_obj_set_style_arc_width(s_spin, 3, LV_PART_MAIN);
    lv_obj_set_style_arc_width(s_spin, 3, LV_PART_INDICATOR);

    s_stat_title = make_label(s_stat_view, &si_yuan_black_icon_16, lv_color_white());
    lv_label_set_text(s_stat_title, "");
    lv_obj_align(s_stat_title, LV_ALIGN_TOP_MID, 0, 112);

    s_stat_sub = make_label(s_stat_view, &si_yuan_black_icon_14, lv_color_white());
    lv_label_set_long_mode(s_stat_sub, LV_LABEL_LONG_DOT);
    lv_obj_set_width(s_stat_sub, 240);
    lv_obj_set_style_text_align(s_stat_sub, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_align(s_stat_sub, LV_ALIGN_TOP_MID, 0, 146);

    s_stat_detail = make_label(s_stat_view, &si_yuan_black_icon_14, lv_color_hex(C_GRAY));
    lv_label_set_long_mode(s_stat_detail, LV_LABEL_LONG_DOT);
    lv_obj_set_width(s_stat_detail, 260);
    lv_obj_set_style_text_align(s_stat_detail, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_align(s_stat_detail, LV_ALIGN_TOP_MID, 0, 176);

    for (int i = 0; i < 2; i++) {
        s_btn[i] = lv_btn_create(s_stat_view);
        lv_obj_set_size(s_btn[i], 92, 34);
        lv_obj_set_style_radius(s_btn[i], 17, 0);
        lv_obj_set_style_bg_color(s_btn[i], lv_color_hex(C_ROW_HI), 0);
        lv_obj_set_style_bg_opa(s_btn[i], LV_OPA_COVER, 0);
        lv_obj_set_style_border_width(s_btn[i], 0, 0);
        lv_obj_set_style_shadow_width(s_btn[i], 0, 0);
        s_btn_lbl[i] = make_label(s_btn[i], &si_yuan_black_icon_14, lv_color_white());
        lv_label_set_text(s_btn_lbl[i], "");
        lv_obj_center(s_btn_lbl[i]);
        s_act[i] = ACT_NONE;
        sdgoods_tap_bind(s_btn[i], &s_btn_ctx[i], on_btn_tap, (void *)(intptr_t)i);
        lv_obj_add_flag(s_btn[i], LV_OBJ_FLAG_HIDDEN);
    }

    lv_obj_t *hint = make_label(s_stat_view, &si_yuan_black_icon_14, lv_color_hex(C_GRAY));
    lv_label_set_text(hint, SDG_T("按电源键返回", "Power key to go back"));
    lv_obj_align(hint, LV_ALIGN_TOP_MID, 0, 292);
}

/* --------------------------------------------------------------------------- 对外接口 */

void ui_wifi_page_show(void)
{
    if (s_scr) {
        return;
    }

    s_scr = lv_obj_create(NULL);
    lv_obj_set_style_bg_color(s_scr, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(s_scr, LV_OPA_COVER, 0);
    lv_obj_clear_flag(s_scr, LV_OBJ_FLAG_SCROLLABLE);
    sdgoods_swipe_back_bind(s_scr, ui_wifi_page_back);

    s_line_cache[0] = 0;
    s_sel = -1;
    s_scan_done = false;
    s_scan_n = -1;

    build_list_view(s_scr);
    build_pass_view(s_scr);
    build_stat_view(s_scr);
    switch_view(VIEW_LIST);

    lv_scr_load(s_scr);
    update_status_line();
    start_scan();
}

void ui_wifi_page_close(void)
{
    if (!s_scr) {
        return;
    }
    lv_obj_t *gone = s_scr;
    s_scr = NULL;
    s_list_view = NULL;
    s_pass_view = NULL;
    s_stat_view = NULL;
    s_status_lbl = NULL;
    s_list = NULL;
    s_empty_lbl = NULL;
    s_pass_ssid = NULL;
    s_pass_hint = NULL;
    s_pass_ta = NULL;
    s_kb = NULL;
    s_num_kb = NULL;
    s_sym_kb = NULL;
    s_pad = PAD_TEXT;
    s_show_btn = NULL;
    s_show_lbl = NULL;
    s_stat_title = NULL;
    s_stat_sub = NULL;
    s_stat_detail = NULL;
    s_spin = NULL;
    memset(s_row, 0, sizeof(s_row));
    memset(s_btn, 0, sizeof(s_btn));
    memset(s_btn_lbl, 0, sizeof(s_btn_lbl));
    s_line_cache[0] = 0;
    ui_shipais_start();   /* 回地球仪：重建/复用首屏并切过去 */
    lv_obj_del(gone);
}

void ui_wifi_page_back(void)
{
    if (!s_scr) {
        return;
    }
    if (s_view == VIEW_PASS || s_view == VIEW_STATUS) {
        switch_view(VIEW_LIST);
        return;
    }
    ui_wifi_page_close();
}

bool ui_wifi_page_is_open(void)
{
    return s_scr != NULL;
}

void ui_wifi_page_poll(void)
{
    if (!s_scr) {
        return;
    }
    if (s_view == VIEW_LIST) {
        if (s_scan_done) {
            s_scan_done = false;
            apply_scan();
        }
        /* 到点了就补一轮扫描（scan_begin 内部会挡住重入） */
        if (s_scan_retry_us && !s_scan_task && esp_timer_get_time() >= s_scan_retry_us) {
            s_scan_retry_us = 0;
            scan_begin();
        }
        update_status_line();
    } else if (s_view == VIEW_STATUS) {
        /* 状态迁移是异步的（事件回调在 wifi 任务上），这里只做「变了才重画」 */
        if (sdgoods_wifi_state() != s_shown_state) {
            render_status();
        }
    }
}
