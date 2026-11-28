/*
 * SHIPAIS · 船舶瞭望 —— 球面光栅化（纯计算，不碰 LVGL 对象）
 *
 * 与 PC 侧 tools/globe_preview.py 使用**同一套**投影与调色公式，
 * 所以定稿图（docs/preview/globe_*_360.png）就是真机的目标画面。
 *
 * ── 为什么整个像素循环是定点整数（重要，别改回浮点）───────────────────
 * 本机工具链 xtensa-esp-elf 14.2 **不支持 `-mfpu=fpu`**，实测编译直接报
 * `unrecognized command-line option`。也就是说 ESP32-S3 上所有 float/double
 * 都是软件模拟：一次浮点加/乘 ≈10 cycles，一次 float→int 转换 ≈40 cycles。
 *
 * 实测（360×360，q=1）：
 *   首版直接用 libm（asinf/atan2f/fmodf）      1091 ms
 *   换成查表 + 浮点运算                        596 ms
 *     ├─ 只有投影（着色全跳过）                  215 ms
 *     └─ 着色                                   380 ms
 * 一帧 596ms 意味着拖动只有 1.7fps，不可用。故改为全定点：
 *   · 单位球坐标 Q14，经纬度 deg*64，混合权重 Q8
 *   · asin/atan/cos/√(1-r²) 全部查表 + 线性插值
 *   · 颜色用 RGB565 分通道整数混合
 * 浮点只在每帧初始化时算几个常数，逐像素路径里**一个 float 都没有**。
 *
 * 素材（EMBED_FILES 进 flash，运行期只读、零 RAM 拷贝）：
 *   geo_mask.bin  2048x1024 1bpp 陆地掩膜（0.176°/px，MSB 先行、行优先）
 *   noise.bin       64x64   8bpp 可平铺噪声（陆地纸纹/斑驳）
 */

#include "shipais_globe.h"

#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "lvgl.h"

static const char *TAG = "globe";

/* ---- 素材几何 ---- */
#define MASK_W          2048
#define MASK_H          1024
#define MASK_ROW_BYTES  (MASK_W / 8)     /* 256 */
#define MASK_X_MASK     (MASK_W - 1)
#define NOISE_SZ        64
#define NOISE_MASK      (NOISE_SZ - 1)

/* ---- 与预览器一致的几何常量（360 屏口径）---- */
#define R0        168.0f    /* zoom=1 时球半径 */
#define BEZEL_IN  171.0f    /* 黄铜环内沿 */
#define BEZEL_OUT 180.0f    /* 黄铜环外沿 = 屏幕半径 */

#define DEG2RAD 0.01745329252f
#define RAD2DEG 57.295779513f

/* 定点常量 */
#define Q14_ONE   16384
#define Q28_ONE   (1 << 28)

/* 嵌入素材 */
extern const uint8_t geo_mask_bin_start[] asm("_binary_geo_mask_bin_start");
extern const uint8_t noise_bin_start[]  asm("_binary_noise_bin_start");

/* ---- 调色（深墨海 + 羊皮纸陆地 + 黄铜），与预览器逐值一致 ---- */
static const float SEA_DARK[3] = {  7.f,  19.f,  26.f};
static const float SEA_LIT [3] = { 30.f,  66.f,  80.f};
static const float LAND_SH [3] = { 74.f,  58.f,  34.f};
static const float LAND_MID[3] = {152.f, 124.f,  80.f};
static const float LAND_HI [3] = {214.f, 192.f, 150.f};
static const float BRASS_D [3] = {110.f,  82.f,  38.f};
static const float BRASS_M [3] = {176.f, 141.f,  79.f};
static const float BRASS_H [3] = {238.f, 213.f, 154.f};

/* 左上打光（与预览器同一个方向向量，已归一化）→ Q14 */
static const int LX_Q14 = -6978;    /* -0.4259 */
static const int LY_Q14 =  8638;    /*  0.5272 */
static const int LZ_Q14 = 12291;    /*  0.7502 */

/* 通道常量：**必须用 RGB565 的通道量纲**（R/B 0..31，G 0..63）。
 * 这里踩过坑：直接拿 0..255 的调色值去混合，等于放大约 8 倍，
 * 蓝通道最先饱和，画面会泛起一大片紫粉。 */
static const int COAST_R =  6, COAST_G =  9, COAST_B =  2;   /* 48,37,22 */
static const int GRAT_R  = 26, GRAT_G  = 45, GRAT_B  = 15;   /* 212,181,124 */
static const int BRASS_D_R = 13, BRASS_D_G = 20, BRASS_D_B = 4;  /* 110,82,38 */

/* ---- 查找表（init 时用浮点算一次）---- */
static int16_t  s_cosc_q14[257];     /* √(1-r²)，索引 r2 高位 */
static int16_t  s_asin_deg64[1025];  /* asin，deg*64 */
static int16_t  s_atan_deg64[1026];  /* atan(i/1024)，deg*64（0..2880） */
static int16_t  s_clat_q14[257];     /* cos(asin(s))，索引 |s| 高位 */
static uint16_t s_sea565[256];       /* 256 级光照，避免 32 级量化出斜条带 */
static uint16_t s_land565[256];
static uint16_t s_brass565[33];
static uint16_t s_vign_q8[65];       /* 87..256 */
static uint16_t s_spec_q8[65];       /* 0..22 */

static bool s_ready;

static inline int clampi(int v, int lo, int hi)
{
    return v < lo ? lo : (v > hi ? hi : v);
}

/* 注意：表里存的是**未交换字节序**的 RGB565，交换留到最终写出时做一次，
 * 因为混合过程要按 r/g/b 分量拆开算。 */
static inline uint16_t rgb565(int r, int g, int b)
{
    return (uint16_t)(((r & 0xF8) << 8) | ((g & 0xFC) << 3) | (b >> 3));
}

/* 两段线性插值（对应预览器 lut3） */
static void build_lut3(float out[32][3], const float a[3], const float b[3],
                       const float c[3])
{
    for (int i = 0; i < 32; i++) {
        float t = (float)i / 31.0f;
        float k;
        const float *p, *q;
        if (t < 0.55f) {
            k = t / 0.55f;  p = a; q = b;
        } else {
            k = (t - 0.55f) / 0.45f;  p = b; q = c;
        }
        for (int ch = 0; ch < 3; ch++) {
            out[i][ch] = p[ch] + (q[ch] - p[ch]) * k;
        }
    }
}

static void build_tables(void)
{
    float land[32][3], brass[32][3];

    build_lut3(land, LAND_SH, LAND_MID, LAND_HI);
    build_lut3(brass, BRASS_D, BRASS_M, BRASS_H);

    for (int i = 0; i < 32; i++) {
        s_brass565[i] = rgb565((int)(brass[i][0] + 0.5f),
                               (int)(brass[i][1] + 0.5f),
                               (int)(brass[i][2] + 0.5f));
    }
    s_brass565[32] = s_brass565[31];

    /* 海/陆按 256 级展开（32 级 lut3 之间再线性插值）：
     * 光照是连续渐变，只有 32 档时等照度线会显出斜向台阶。 */
    for (int i = 0; i < 256; i++) {
        float t = (float)i / 255.0f;
        float sr = SEA_DARK[0] + (SEA_LIT[0] - SEA_DARK[0]) * t;
        float sg = SEA_DARK[1] + (SEA_LIT[1] - SEA_DARK[1]) * t;
        float sb = SEA_DARK[2] + (SEA_LIT[2] - SEA_DARK[2]) * t;
        s_sea565[i] = rgb565((int)(sr + 0.5f), (int)(sg + 0.5f), (int)(sb + 0.5f));

        float tt = t * 31.0f;
        int i32 = (int)tt;
        if (i32 > 30) i32 = 30;
        float k = tt - (float)i32;
        s_land565[i] = rgb565((int)(land[i32][0] + (land[i32 + 1][0] - land[i32][0]) * k + 0.5f),
                              (int)(land[i32][1] + (land[i32 + 1][1] - land[i32][1]) * k + 0.5f),
                              (int)(land[i32][2] + (land[i32 + 1][2] - land[i32][2]) * k + 0.5f));
    }

    for (int k = 0; k <= 64; k++) {
        float r2 = (float)k / 64.0f;
        float vig = 0.34f + 0.66f * powf(1.0f - r2, 0.30f);
        float sp  = powf((float)k / 64.0f, 11.0f) * 22.0f;
        s_vign_q8[k] = (uint16_t)(vig * 256.0f + 0.5f);
        s_spec_q8[k] = (uint16_t)(sp + 0.5f);
    }

    for (int i = 0; i <= 256; i++) {
        float r2 = (float)i / 256.0f;
        s_cosc_q14[i] = (int16_t)(sqrtf(1.0f - r2) * 16384.0f + 0.5f);
        float s = (float)i / 256.0f;
        s_clat_q14[i] = (int16_t)(sqrtf(1.0f - s * s) * 16384.0f + 0.5f);
    }
    for (int i = 0; i <= 1025; i++) {
        float x = (float)i / 512.0f - 1.0f;      /* asin 自变量 -1..1（i>1024 时钳位） */
        if (x >  1.0f) x =  1.0f;
        if (x < -1.0f) x = -1.0f;
        s_asin_deg64[i > 1024 ? 1024 : i] =
            (int16_t)(asinf(x) * RAD2DEG * 64.0f + (x >= 0 ? 0.5f : -0.5f));
        int it = i > 1024 ? 1024 : i;             /* atan 自变量 0..1 */
        float t = (float)it / 1024.0f;
        s_atan_deg64[i] = (int16_t)(atanf(t) * RAD2DEG * 64.0f + 0.5f);
    }
}

bool shipais_globe_init(void)
{
    if (s_ready) {
        return true;
    }
    build_tables();
    s_ready = true;
    ESP_LOGI(TAG, "init: mask=%dx%d noise=%d (fixed-point pipeline)",
             MASK_W, MASK_H, NOISE_SZ);
    return true;
}

/* 1bpp 取位 → 0 / 255（直接当 Q8 权重用，省掉 int→float 转换） */
static inline __attribute__((always_inline)) int mask_w(const uint8_t *row, int x)
{
    return (int)((row[x >> 3] >> (7 - (x & 7))) & 1) * 255;
}

/* r2(Q28) → √(1-r²) 的 Q14，表 + 线性插值 */
static inline __attribute__((always_inline)) int cosc_of(int r2)
{
    int idx = r2 >> 20;
    if (idx >= 256) {
        return 0;
    }
    int frac = (r2 >> 12) & 0xFF;
    int a = s_cosc_q14[idx], b = s_cosc_q14[idx + 1];
    return a + ((b - a) * frac >> 8);
}

/* slat(Q14) → 纬度 deg*64 */
static inline __attribute__((always_inline)) int asin_deg64(int slat)
{
    int pos = slat + Q14_ONE;                 /* 0..32768 */
    int idx = pos >> 5;                       /* 0..1024 */
    int frac = pos & 31;
    if (idx > 1023) {
        idx = 1023;
        frac = 31;
    }
    int a = s_asin_deg64[idx], b = s_asin_deg64[idx + 1];
    return a + ((b - a) * frac >> 5);
}

/* atan2(y,x) → 角度 deg*64（±11520）
 *
 * 精度说明（高倍放大后才看得出来，别改回不插值的版本）：
 * 表是按 atan(i/1024) 建的，旧版直接取 s_atan_deg64[r] ⇒ 角度被量化到
 * 0.056°。默认 50° 档每像素 0.146°，还看不出来；放大到 9° 档每像素 0.026° 时，
 * 这 0.056° 的台阶就变成 2~3px 的竖条 —— 经纬网和海岸线会呈梳齿状。
 * 改成 Q14 索引 + 4 位小数插值后，量化降到 0.0035°（≈0.15px），肉眼无感。
 * 注意 (mn<<14) 的上限是 16384*16384=2.68e8，仍在 int32 内，不会溢出。 */
static inline __attribute__((always_inline)) int atan2_deg64(int y, int x)
{
    int ax = x < 0 ? -x : x;
    int ay = y < 0 ? -y : y;
    if (ax == 0 && ay == 0) {
        return 0;
    }
    int mn = ax < ay ? ax : ay;
    int mx = ax < ay ? ay : ax;
    int rq = (mn << 14) / mx;                  /* 0..16384，Q10 索引 + Q4 小数 */
    if (rq > 16384) rq = 16384;
    int idx = rq >> 4;
    int a = s_atan_deg64[idx] +
            (((s_atan_deg64[idx + 1] - s_atan_deg64[idx]) * (rq & 15)) >> 4);
    /* 注意分支方向：tan 求的是 min/max，当 |y|>|x| 时结果是 atan(|x|/|y|)，
     * 必须用 90° 减回去。写反会让经度场整体扭曲（表现为"地球转到了别处"）。 */
    if (ay > ax) a = 5760 - a;                 /* 5760 = 90°*64 */
    if (x < 0) a = 11520 - a;                  /* 11520 = 180°*64 */
    if (y < 0) a = -a;
    return a;
}


/* ===========================================================================
 * 船位叠加
 *
 * 性能上的关键决定：**不在每帧算三角函数**。
 * 每一批船进来时把 (lat,lon) 一次性转成地球系单位向量 v，并额外存一个
 * 「航向前方 0.4° 处的点」的单位向量 a。每帧只做绕 Y（经度）与绕 X（纬度）的
 * 两次旋转 —— 全是乘加，没有 sin/cos。2000 条船实测 < 1ms。
 * 屏幕航向则把两个点都投一次取差分（结果顺手存成 Q10 单位向量，绘制图标时
 * 直接乘，连 cos/sin 都省了）。
 *
 * 为什么不用 COG 直接当屏幕航向：从两个投影点求方向能自动处理「球面弯曲
 * 导致的视觉旋转」，在球缘附近与直接用 COG 能差十几度，那才是真的画错了。
 *
 * 图标是**分级大小 + 分型配色 + 拥挤去重**三件套，缺一件都会退回"一团糊"：
 *   · 分级：屏幕上的船越少（放得越大），单船画得越大（见 ICON[]）；
 *   · 配色：9 组色相 = 9 类船型，配 1px 深色描边，深浅底都立得住；
 *   · 去重：12px 占用格，航行船优先，至少隔 12px 才画第二条。
 * =========================================================================== */

typedef struct {
    float    vx, vy, vz;    /* 船位单位向量（地球系：X→lon0, Y→lon90, Z→北极） */
    float    ax, ay, az;    /* 航向前方点（静止船 = 船位本身） */
    uint16_t sog, cog;
    uint8_t  type, navstat, age15;
    uint32_t mmsi;
} mark_t;

typedef struct {
    int16_t x, y;
    int16_t ux, uy;         /* 屏幕航向单位向量 Q10（1024 = 1.0）：绘制图标时免三角函数 */
    int16_t hdg;            /* 屏幕航向，度；-1 = 静止 */
    uint8_t vis;            /* 1 = 上一帧在这面半球可见 */
    uint8_t drawn;          /* 0 = 被「拥挤去重」丢掉；1 = 已画出且可点；2 = 只留了老点，不可点 */
} proj_t;

static mark_t *s_marks;
static int     s_mark_n;
static int     s_sel = -1;
static proj_t *s_proj;

#define MARK_MAX 2048

static inline void px_put(uint16_t *dst, int w, int h, int x, int y, uint16_t c)
{
    if ((unsigned)x < (unsigned)w && (unsigned)y < (unsigned)h) {
        dst[(size_t)y * w + x] = c;
    }
}

static uint16_t c565(int r, int g, int b)
{
    uint16_t c = (uint16_t)(((r >> 3) << 11) | ((g >> 2) << 5) | (b >> 3));
#if LV_COLOR_16_SWAP
    c = (uint16_t)((c >> 8) | (c << 8));
#endif
    return c;
}

/* ---- 船型配色 --------------------------------------------------------------
 * 目标：**颜色即船型**，在 10px 的图标上也能一眼分开。
 * 旧版只有四色、且压得很暗（砖红 196,69,45 / 靛蓝 60,90,128），落在深墨海的
 * 底色（7,19,26）上几乎同亮度 —— 远看就是一团灰。这里把明度与饱和度一起提，
 * 再把客船 / 高速船 / 拖轮 / 帆船 / 公务船补齐，共 9 组色相。
 *
 * 为什么不用中继返回的 typeName：子集字体没有运行期中文的字形，
 * 屏上只会是方框（详见 ui_shipais.c 的 popup_render 注释）。
 * -------------------------------------------------------------------------- */
typedef struct { uint8_t r, g, b; } rgb_t;

static rgb_t type_rgb(uint8_t t)
{
    if (t >= 80 && t <= 89) return (rgb_t){255, 104,  72};   /* 油轮   橙红 */
    if (t >= 70 && t <= 79) return (rgb_t){ 96, 176, 255};   /* 货船   天蓝 */
    if (t >= 60 && t <= 69) return (rgb_t){214, 132, 255};   /* 客船   紫   */
    if (t == 30)            return (rgb_t){168, 236,  96};   /* 渔船   嫩绿 */
    if (t >= 40 && t <= 49) return (rgb_t){ 72, 236, 216};   /* 高速船 青   */
    if (t == 31 || t == 32 || t == 33 || t == 52)
                            return (rgb_t){255, 202,  80};   /* 拖轮   金黄 */
    if (t == 36 || t == 37) return (rgb_t){255, 144, 200};   /* 帆船   粉   */
    if (t == 35 || t == 51 || t == 55 || t == 58)
                            return (rgb_t){236, 242, 248};   /* 公务   白   */
    return (rgb_t){164, 176, 194};                           /* 其他   银灰 */
}

static uint16_t type_color(uint8_t t)
{
    const rgb_t c = type_rgb(t);
    return c565(c.r, c.g, c.b);
}

/* 5~20 分钟的老位置：往暖灰拉一半。仍然能看出底色，而不是一律变成灰点。 */
static uint16_t type_color_stale(uint8_t t)
{
    const rgb_t c = type_rgb(t);
    return c565((c.r + 150) >> 1, (c.g + 140) >> 1, (c.b + 124) >> 1);
}

static void draw_line(uint16_t *dst, int w, int h, int x0, int y0, int x1, int y1, uint16_t c)
{
    int dx = x1 - x0, dy = y1 - y0;
    int adx = dx < 0 ? -dx : dx, ady = dy < 0 ? -dy : dy;
    int n = adx > ady ? adx : ady;
    if (n <= 0) {
        px_put(dst, w, h, x0, y0, c);
        return;
    }
    for (int i = 0; i <= n; i++) {
        px_put(dst, w, h, x0 + dx * i / n, y0 + dy * i / n, c);
    }
}

static void draw_ring(uint16_t *dst, int w, int h, int cx, int cy, int r, uint16_t c)
{
    /* 中点圆：半径 2~7 时比逐角度采样短得多 */
    int x = r, y = 0, err = 1 - r;
    while (x >= y) {
        px_put(dst, w, h, cx + x, cy + y, c);
        px_put(dst, w, h, cx + y, cy + x, c);
        px_put(dst, w, h, cx - y, cy + x, c);
        px_put(dst, w, h, cx - x, cy + y, c);
        px_put(dst, w, h, cx - x, cy - y, c);
        px_put(dst, w, h, cx - y, cy - x, c);
        px_put(dst, w, h, cx + y, cy - x, c);
        px_put(dst, w, h, cx + x, cy - y, c);
        y++;
        if (err < 0) {
            err += 2 * y + 1;
        } else {
            x--;
            err += 2 * (y - x) + 1;
        }
    }
}

/* 实心圆（锚泊 / 靠泊的「点」）。半径 ≤ 9，弦长随 |dy| 单调收缩，不查 sqrt。 */
static void fill_disc(uint16_t *dst, int w, int h, int cx, int cy, int r, uint16_t c)
{
    int dxm = r;
    const int r2 = r * r;
    for (int dy = 0; dy <= r; dy++) {
        while (dxm > 0 && dxm * dxm + dy * dy > r2) {
            dxm--;
        }
        const int ys[2] = { cy - dy, cy + dy };
        for (int k = 0; k < 2; k++) {
            if (k == 1 && dy == 0) {
                break;                  /* 直径那一行别画两遍 */
            }
            if ((unsigned)ys[k] >= (unsigned)h) {
                continue;
            }
            uint16_t *row = dst + (size_t)ys[k] * w;
            for (int x = cx - dxm; x <= cx + dxm; x++) {
                if ((unsigned)x < (unsigned)w) {
                    row[x] = c;
                }
            }
        }
    }
}

/* 实心三角形（航行船的箭头）。边函数判定，包围盒只有 12x12 左右。 */
static void fill_tri(uint16_t *dst, int w, int h,
                     int x0, int y0, int x1, int y1, int x2, int y2, uint16_t c)
{
    int minx = x0 < x1 ? (x0 < x2 ? x0 : x2) : (x1 < x2 ? x1 : x2);
    int maxx = x0 > x1 ? (x0 > x2 ? x0 : x2) : (x1 > x2 ? x1 : x2);
    int miny = y0 < y1 ? (y0 < y2 ? y0 : y2) : (y1 < y2 ? y1 : y2);
    int maxy = y0 > y1 ? (y0 > y2 ? y0 : y2) : (y1 > y2 ? y1 : y2);
    if (minx < 0) minx = 0;
    if (miny < 0) miny = 0;
    if (maxx > w - 1) maxx = w - 1;
    if (maxy > h - 1) maxy = h - 1;

    const int det = (x1 - x0) * (y2 - y0) - (x2 - x0) * (y1 - y0);
    if (det == 0) {                     /* 退化（三个点共线）：退化成一条线 */
        draw_line(dst, w, h, x0, y0, x2, y2, c);
        return;
    }
    for (int y = miny; y <= maxy; y++) {
        uint16_t *row = dst + (size_t)y * w;
        for (int x = minx; x <= maxx; x++) {
            const int e0 = (x2 - x1) * (y - y1) - (y2 - y1) * (x - x1);
            const int e1 = (x0 - x2) * (y - y2) - (y0 - y2) * (x - x2);
            const int e2 = (x1 - x0) * (y - y0) - (y1 - y0) * (x - x0);
            if ((e0 >= 0 && e1 >= 0 && e2 >= 0) || (e0 <= 0 && e1 <= 0 && e2 <= 0)) {
                row[x] = c;
            }
        }
    }
}

/* ---- 图标几何：随缩放长大 ----------------------------------------------------
 * 屏幕上船越少，单船就可以画得越大（视觉上「离得近」）。旧版固定 6px，
 * 实测在 360 屏上看不清形状，只剩一个色块 —— 这就是「糊成一团」的直接来源。
 * 现在默认档（level 1）整箭长约 11px、宽 8px，比旧版将近一倍。
 * -------------------------------------------------------------------------- */
typedef struct { int8_t nose, tail, wing, dot; } icon_geo_t;

static const icon_geo_t ICON[5] = {
    {  5, 3, 3, 3 },    /* 0 = 全球总览（180°） */
    {  7, 4, 4, 4 },    /* 1 = 50°（默认） */
    {  8, 4, 5, 5 },    /* 2 = 28° */
    {  9, 5, 5, 5 },    /* 3 = 16° */
    { 10, 5, 6, 6 },    /* 4 = 9°  */
};

/* 画一条船。航行中 = 带 1px 深色描边的实心三角（指向航向）；
 * 锚泊 / 靠泊 = 带描边的实心圆点（颜色仍然是船型色）。
 * 描边不是装饰：深墨海与亮羊皮纸陆地的亮度差有 10 倍，没有描边的图标
 * 总有一半背景会把它吞掉。 */
static void draw_ship(uint16_t *dst, int w, int h, const proj_t *p,
                      const icon_geo_t *g, uint16_t fill)
{
    const uint16_t edge = c565(10, 9, 8);
    const int x = p->x, y = p->y;

    if (p->hdg >= 0) {
        const int ux = p->ux, uy = p->uy;         /* Q10 */
        const int px = -uy, py = ux;              /* 垂直方向 */
        /* 先画大一号的深色三角当描边，再压上本色三角 */
        int hx = (ux * (g->nose + 1)) >> 10, hy = (uy * (g->nose + 1)) >> 10;
        int bx = (ux * (g->tail + 1)) >> 10, by = (uy * (g->tail + 1)) >> 10;
        int wx = (px * (g->wing + 1)) >> 10, wy = (py * (g->wing + 1)) >> 10;
        fill_tri(dst, w, h, x + hx, y + hy,
                 x - bx + wx, y - by + wy, x - bx - wx, y - by - wy, edge);

        hx = (ux * g->nose) >> 10; hy = (uy * g->nose) >> 10;
        bx = (ux * g->tail) >> 10; by = (uy * g->tail) >> 10;
        wx = (px * g->wing) >> 10; wy = (py * g->wing) >> 10;
        fill_tri(dst, w, h, x + hx, y + hy,
                 x - bx + wx, y - by + wy, x - bx - wx, y - by - wy, fill);
    } else {
        fill_disc(dst, w, h, x, y, g->dot + 1, edge);
        fill_disc(dst, w, h, x, y, g->dot, fill);
    }
}

/* ---- 拥挤聚合 --------------------------------------------------------------
 * 先看真实数据，否则任何方案都是拍脑袋：
 *   默认 50° 档时 1° ≈ 6.9px，霍尔木兹一带 1540 条船只落在 **213 个不同像素**上，
 *   富士拉锚地 79 条挤在同一个像素（相距 0.3 n mile 的两条船只差 0.03px）。
 *
 * 于是两条路都错：
 *   · 全画 → 一个像素叠几十个图标，最后只剩一团墨（用户看到的就是这个）；
 *   · 按最小间距丢弃 → 1540 条只剩 6~8 个图标，屏幕空得像坏了。
 *
 * 正确做法是**聚合而不是丢弃**：按 12px 格子分组，
 *   格内 1 条 → 画正常箭头/圆点（开阔水域里绝大部分格子都是这种，用户要看的也是这些）；
 *   ≥2 条     → 画一个团簇圆盘，半径随条数增长，并把条数写在旁边。
 * 屏幕上一眼能看出「哪里有船、那里有几条」，放大后格子里的条数变少，自然散成单船。
 * 聚合不改数据：状态栏的船数仍是标记总数。
 * -------------------------------------------------------------------------- */
#define CELL_MAX 36                          /* 最小格子 10px：360 / 10 */

static uint16_t s_cell_cnt[CELL_MAX * CELL_MAX];
static int16_t  s_cell_rep[CELL_MAX * CELL_MAX];

/* 簇计数标签的候选与已占矩形：按条数从大到小落位，撞到已占矩形就放弃。
 * 不做这一步时，9° 档霍尔木兹一带三个大簇的标签会叠成「153 264 147」一坨
 * （实拍确认），比不标还糟。 */
typedef struct {
    int16_t x, y;          /* 圆盘中心 */
    int16_t r;
    int16_t cnt;
} lbl_t;
static lbl_t   s_lbl[CELL_MAX * CELL_MAX];
static int16_t s_lbl_rect[8][4];             /* x, y, w, h */
static int     s_lbl_n;

/* 5x7 数字点阵：簇计数用。不用 LVGL 字体——船位是直接画进 canvas 像素的，
 * 混入字体渲染会把这条「每帧纯像素」的快路径打断。
 * 为什么不是 3x5：3x5 在 1.8 寸屏上 3 与 8、5 与 S 分不出来（实拍确认），
 * 5x7 才和状态栏字号一样看得清。 */
static const uint8_t DIG5X7[10][7] = {
    { 0x0E, 0x11, 0x13, 0x15, 0x19, 0x11, 0x0E },   /* 0 */
    { 0x04, 0x0C, 0x04, 0x04, 0x04, 0x04, 0x0E },   /* 1 */
    { 0x0E, 0x11, 0x01, 0x02, 0x04, 0x08, 0x1F },   /* 2 */
    { 0x1F, 0x02, 0x04, 0x02, 0x01, 0x11, 0x0E },   /* 3 */
    { 0x02, 0x06, 0x0A, 0x12, 0x1F, 0x02, 0x02 },   /* 4 */
    { 0x1F, 0x10, 0x1E, 0x01, 0x01, 0x11, 0x0E },   /* 5 */
    { 0x06, 0x08, 0x10, 0x1E, 0x11, 0x11, 0x0E },   /* 6 */
    { 0x1F, 0x01, 0x02, 0x04, 0x08, 0x08, 0x08 },   /* 7 */
    { 0x0E, 0x11, 0x11, 0x0E, 0x11, 0x11, 0x0E },   /* 8 */
    { 0x0E, 0x11, 0x11, 0x0F, 0x01, 0x02, 0x0C },   /* 9 */
};

/* 画一个实心矩形（簇计数的底牌）。坐标允许越界，靠 px_put 裁。 */
static void fill_rect(uint16_t *dst, int w, int h, int x, int y, int rw, int rh,
                      uint16_t c)
{
    for (int j = 0; j < rh; j++) {
        for (int i = 0; i < rw; i++) {
            px_put(dst, w, h, x + i, y + j, c);
        }
    }
}

/* 数字宽 n*(5*sc+sc) - sc，高 7*sc（sc=2 → 每字 12x14） */
static void draw_num(uint16_t *dst, int w, int h, int x, int y, int val,
                     uint16_t col, int sc)
{
    char s[6];
    const int n = snprintf(s, sizeof(s), "%d", val > 9999 ? 9999 : val);
    for (int i = 0; i < n; i++) {
        const uint8_t *g = DIG5X7[(s[i] - '0') % 10];
        for (int r = 0; r < 7; r++) {
            for (int b = 0; b < 5; b++) {
                if (!(g[r] & (0x10 >> b))) {
                    continue;
                }
                for (int dy = 0; dy < sc; dy++) {
                    for (int dx = 0; dx < sc; dx++) {
                        px_put(dst, w, h, x + i * 6 * sc + b * sc + dx,
                               y + r * sc + dy, col);
                    }
                }
            }
        }
    }
}

/* 视野跨度 → 图标档位（与 ui_shipais.c 的 SPAN_LEVELS 对应，这里只做阈值判定，
 * 免得渲染器依赖 UI 层的档位数组）。 */
static int level_of_span(float span)
{
    if (span >= 120.0f) return 0;
    if (span >= 38.0f)  return 1;
    if (span >= 20.0f)  return 2;
    if (span >= 11.0f)  return 3;
    return 4;
}

void shipais_globe_set_markers(const shipais_marker_t *m, int n)
{
    if (!m || n <= 0) {
        s_mark_n = 0;
        s_sel = -1;
        return;
    }
    if (!s_marks) {
        s_marks = heap_caps_malloc(MARK_MAX * sizeof(mark_t), MALLOC_CAP_SPIRAM);
        s_proj  = heap_caps_malloc(MARK_MAX * sizeof(proj_t), MALLOC_CAP_SPIRAM);
        if (!s_marks || !s_proj) {
            ESP_LOGE(TAG, "marker buffers alloc failed");
            s_mark_n = 0;
            return;
        }
    }
    if (n > MARK_MAX) {
        n = MARK_MAX;
    }
    for (int i = 0; i < n; i++) {
        const float phi = m[i].lat * DEG2RAD;
        const float lam = m[i].lon * DEG2RAD;
        const float cp = cosf(phi), sp = sinf(phi);
        mark_t *d = &s_marks[i];
        d->vx = cp * cosf(lam);
        d->vy = cp * sinf(lam);
        d->vz = sp;
        d->sog = m[i].sog;
        d->cog = m[i].cog;
        d->type = m[i].type;
        d->navstat = m[i].navstat;
        d->age15 = m[i].age15;
        d->mmsi = m[i].mmsi;

        /* 航向前方 0.4° 的点（≈0.74km）。静止船直接用自己，屏幕方向无意义。 */
        const bool moving = (m[i].sog != 0xFFFF && m[i].sog >= 5);
        if (moving && m[i].cog != 0xFFFF) {
            const float crs = (float)m[i].cog / 10.0f * DEG2RAD;
            float coslat = cosf(phi);
            if (coslat < 0.02f) {
                coslat = 0.02f;              /* 极区：经度步长会爆，钳一下 */
            }
            const float phi2 = phi + 0.4f * DEG2RAD * cosf(crs);
            const float lam2 = lam + 0.4f * DEG2RAD * sinf(crs) / coslat;
            const float cp2 = cosf(phi2);
            d->ax = cp2 * cosf(lam2);
            d->ay = cp2 * sinf(lam2);
            d->az = sinf(phi2);
        } else {
            d->ax = d->vx;
            d->ay = d->vy;
            d->az = d->vz;
        }
    }
    s_mark_n = n;
    s_sel = -1;
}

int shipais_globe_marker_count(void)
{
    return s_mark_n;
}

void shipais_globe_select(int idx)
{
    s_sel = (idx >= 0 && idx < s_mark_n) ? idx : -1;
}

bool shipais_globe_marker_screen(int idx, int *x, int *y)
{
    /* 只认「真的画在屏上、而且点得中」的那一类（drawn==1）。
     * 被拥挤去重掉（0）和只留了老点（2）的都不行 —— 否则调试命令会选中
     * 一条屏幕上根本不存在的船，浮窗指向空气。 */
    if (!s_proj || idx < 0 || idx >= s_mark_n || s_proj[idx].drawn != 1) {
        return false;
    }
    if (x) *x = s_proj[idx].x;
    if (y) *y = s_proj[idx].y;
    return true;
}

int shipais_globe_hit(int x, int y)
{
    if (!s_proj || s_mark_n == 0) {
        return -1;
    }
    int best = -1;
    int32_t best_d2 = 18 * 18;      /* 手指接触面实测 63~79px，18px 半径是"够得着又不误选" */
    for (int i = 0; i < s_mark_n; i++) {
        if (s_proj[i].drawn != 1) {
            continue;
        }
        const int32_t dx = s_proj[i].x - x;
        const int32_t dy = s_proj[i].y - y;
        const int32_t d2 = dx * dx + dy * dy;
        if (d2 < best_d2) {
            /* 同距时优先"航行中的船"：静止船常常十几条叠在锚地，用户想点的多半是动的 */
            if (d2 < best_d2 - 9 || best < 0 || s_proj[best].hdg < 0 || s_proj[i].hdg >= 0) {
                best_d2 = d2;
                best = i;
            }
        }
    }
    return best;
}

/* 把一批船投到屏幕上并画出来。返回实际画出的条数（日志用）。
 *
 * 两遍绘制的原因：先让「航行中」的船占位，再轮到静止船。锚地一叠几十条船时，
 * 谁先占格完全决定了画面上留下谁 —— 用户想看的是动的那几条。 */
static int overlay_draw(uint16_t *dst, int w, int h, float lat0, float lon0,
                        float radius, int level)
{
    if (!s_marks || s_mark_n == 0 || !s_proj) {
        return 0;
    }
    const float sp0 = sinf(lat0 * DEG2RAD), cp0 = cosf(lat0 * DEG2RAD);
    const float cl = cosf(lon0 * DEG2RAD), sl = sinf(lon0 * DEG2RAD);
    const float cx = (w - 1) * 0.5f, cy = (h - 1) * 0.5f;
    const float lim = BEZEL_IN / radius;    /* 归一化半径上限（黄铜环内沿） */
    const float lim2 = lim * lim;

    /* ---- 第一遍：全部投影 + 航向单位向量（绘制阶段不再碰三角函数）---- */
    for (int i = 0; i < s_mark_n; i++) {
        const mark_t *m = &s_marks[i];
        proj_t *p = &s_proj[i];
        p->drawn = 0;
        p->hdg = -1;

        const float A = m->vx * cl + m->vy * sl;      /* 绕 Y（经度） */
        const float B = m->vy * cl - m->vx * sl;
        const float gy = cp0 * m->vz - sp0 * A;       /* 绕 X（纬度） */
        const float gz = sp0 * m->vz + cp0 * A;
        const float gx = B;

        if (gz <= 0.02f || gx * gx + gy * gy > lim2) {
            p->vis = 0;
            continue;
        }
        p->vis = 1;
        p->x = (int16_t)(gx * radius + cx + (gx >= 0 ? 0.5f : -0.5f));
        p->y = (int16_t)(cy - gy * radius + (gy <= 0 ? 0.5f : -0.5f));

        /* 屏幕航向：把「前方点」也投一次，取差分 */
        if (m->sog != 0xFFFF && m->sog >= 5 && m->cog != 0xFFFF) {
            const float A2 = m->ax * cl + m->ay * sl;
            const float B2 = m->ay * cl - m->ax * sl;
            const float gy2 = cp0 * m->az - sp0 * A2;
            const float gz2 = sp0 * m->az + cp0 * A2;
            if (gz2 > 0.02f) {
                const float dx = (B2 * radius + cx) - (float)p->x;
                const float dy = (cy - gy2 * radius) - (float)p->y;
                const float n2 = dx * dx + dy * dy;
                if (n2 > 0.25f) {
                    const float inv = 1024.0f / sqrtf(n2);
                    p->ux = (int16_t)(dx * inv + (dx >= 0 ? 0.5f : -0.5f));
                    p->uy = (int16_t)(dy * inv + (dy >= 0 ? 0.5f : -0.5f));
                    float a = atan2f(dy, dx) * RAD2DEG;
                    if (a < 0) a += 360.0f;
                    p->hdg = (int16_t)a;
                }
            }
        }
    }

    /* ---- 第二遍：按优先级绘制 ---- */
    const icon_geo_t *g = &ICON[level < 0 ? 0 : (level > 4 ? 4 : level)];
    int cell = g->nose + g->tail + 2;             /* 12~17px：图标不至于互相压住 */
    if (cell < 10) cell = 10;
    memset(s_cell_cnt, 0, sizeof(s_cell_cnt));
    s_lbl_n = 0;
    int drawn = 0;

    /* ---- 第二遍 A：落格分组（选出每格的代表船：航行中 > 数据新）---- */
    for (int i = 0; i < s_mark_n; i++) {
        proj_t *p = &s_proj[i];
        p->drawn = 0;
        if (!p->vis) {
            continue;
        }
        const mark_t *m = &s_marks[i];
        const int age_s = (m->age15 == 255) ? 9999 : (int)m->age15 * 15;
        if (age_s > 1200) {
            p->drawn = 2;                          /* 20 分钟以上：只留淡点，不参与聚合 */
            continue;
        }
        const int cx = p->x / cell, cy = p->y / cell;
        if (cx < 0 || cy < 0 || cx >= CELL_MAX || cy >= CELL_MAX) {
            continue;
        }
        const int k = cy * CELL_MAX + cx;
        if (s_cell_cnt[k] == 0) {
            s_cell_rep[k] = (int16_t)i;
        } else {
            const proj_t *r = &s_proj[s_cell_rep[k]];
            const mark_t *rm = &s_marks[s_cell_rep[k]];
            const bool r_moving = (r->hdg >= 0);
            const bool i_better = (p->hdg >= 0 && !r_moving) ||
                                  ((p->hdg >= 0) == r_moving && m->age15 < rm->age15);
            if (i_better) {
                s_cell_rep[k] = (int16_t)i;
            }
        }
        s_cell_cnt[k]++;
    }

    /* ---- 第二遍 B：逐格绘制 ---- */
    for (int k = 0; k < CELL_MAX * CELL_MAX; k++) {
        const int cnt = s_cell_cnt[k];
        if (!cnt) {
            continue;
        }
        const int i = s_cell_rep[k];
        proj_t *p = &s_proj[i];
        const mark_t *m = &s_marks[i];
        const int age_s = (m->age15 == 255) ? 9999 : (int)m->age15 * 15;
        const uint16_t c = (age_s > 300) ? type_color_stale(m->type)
                                         : type_color(m->type);
        p->drawn = 1;                              /* 可点（簇也按代表船响应） */
        drawn++;

        if (cnt == 1) {
            draw_ship(dst, w, h, p, g, c);
            continue;
        }
        /* 簇：圆盘半径随条数走（3→8px） */
        int r = 3;
        if (cnt >= 4)   r++;
        if (cnt >= 10)  r++;
        if (cnt >= 30)  r++;
        if (cnt >= 100) r++;
        if (cnt >= 300) r++;
        fill_disc(dst, w, h, p->x, p->y, r + 1, c565(10, 9, 8));
        fill_disc(dst, w, h, p->x, p->y, r, c);
        if (cnt >= 100) {
            /* 只给大簇标数字，先攒候选，等所有圆盘画完再统一落位（下面那段），
             * 这样标签压到别的标签时才有机会让位给更大的簇。 */
            if (s_lbl_n < (int)(sizeof(s_lbl) / sizeof(s_lbl[0]))) {
                s_lbl[s_lbl_n].x = p->x;
                s_lbl[s_lbl_n].y = p->y;
                s_lbl[s_lbl_n].r = (int16_t)r;
                s_lbl[s_lbl_n].cnt = (int16_t)(cnt > 9999 ? 9999 : cnt);
                s_lbl_n++;
            }
        }
    }

    /* ---- 老数据：淡点单独画（不占格）---- */
    for (int i = 0; i < s_mark_n; i++) {
        if (s_proj[i].vis && s_proj[i].drawn == 2) {
            px_put(dst, w, h, s_proj[i].x, s_proj[i].y, c565(120, 116, 106));
        }
    }

    /* ---- 簇计数标签：条数从大到小落位，撞到已占矩形就让位 ----
     * 白字直接压在羊皮纸陆地上几乎看不清，所以垫一块深色底牌；
     * 5x7 点阵 ×2 = 每字 12x14px，和状态栏字号相当。 */
    for (int a = 1; a < s_lbl_n; a++) {                 /* 插入排序：cnt 降序 */
        const lbl_t t = s_lbl[a];
        int b = a - 1;
        while (b >= 0 && s_lbl[b].cnt < t.cnt) {
            s_lbl[b + 1] = s_lbl[b];
            b--;
        }
        s_lbl[b + 1] = t;
    }
    const int max_lbl = (int)(sizeof(s_lbl_rect) / sizeof(s_lbl_rect[0]));
    int placed = 0;
    for (int a = 0; a < s_lbl_n && placed < max_lbl; a++) {
        char s[6];
        const int n = snprintf(s, sizeof(s), "%d", s_lbl[a].cnt);
        const int tw = n * 12 - 2, th = 14;
        const int tx = s_lbl[a].x - tw / 2;
        const int ty = s_lbl[a].y - s_lbl[a].r - th - 6;
        const int rx = tx - 4, ry = ty - 4, rw = tw + 8, rh = th + 8;
        bool clash = false;
        for (int b = 0; b < placed; b++) {
            /* 留 4px 间隙：两个标签背靠背挨着时会连成一条「153 264」的长条，
             * 看着像一个大数字（实拍确认过）。 */
            if (rx - 4 < s_lbl_rect[b][0] + s_lbl_rect[b][2] &&
                s_lbl_rect[b][0] < rx + rw + 4 &&
                ry - 4 < s_lbl_rect[b][1] + s_lbl_rect[b][3] &&
                s_lbl_rect[b][1] < ry + rh + 4) {
                clash = true;
                break;
            }
        }
        if (clash) {
            continue;                                   /* 挤不下：宁可少标，不叠字 */
        }
        s_lbl_rect[placed][0] = (int16_t)rx;
        s_lbl_rect[placed][1] = (int16_t)ry;
        s_lbl_rect[placed][2] = (int16_t)rw;
        s_lbl_rect[placed][3] = (int16_t)rh;
        placed++;
        fill_rect(dst, w, h, rx, ry, rw, rh, c565(14, 13, 16));
        draw_num(dst, w, h, tx, ty, s_lbl[a].cnt, c565(250, 246, 238), 2);
    }

    /* 选中的船最后画：它可能刚被去重掉，也可能压在别人身下 */
    if (s_sel >= 0 && s_sel < s_mark_n && s_proj[s_sel].vis) {
        proj_t *p = &s_proj[s_sel];
        const mark_t *m = &s_marks[s_sel];
        const int age_s = (m->age15 == 255) ? 9999 : (int)m->age15 * 15;
        const uint16_t c = (age_s > 300) ? type_color_stale(m->type)
                                         : type_color(m->type);
        draw_ring(dst, w, h, p->x, p->y, g->dot + 4, c565(255, 232, 168));
        draw_ring(dst, w, h, p->x, p->y, g->dot + 5, c565(150, 120, 60));
        draw_ship(dst, w, h, p, g, c);
        p->drawn = 1;                     /* 允许点中 */
    }
    return drawn;
}

uint32_t shipais_globe_render(uint16_t *dst, int w, int h,
                              const shipais_view_t *v)
{
    if (!s_ready) {
        shipais_globe_init();
    }
    int64_t t0 = esp_timer_get_time();

    float span = v->span;
    if (span < 0.5f)  span = 0.5f;
    if (span > 180.f) span = 180.f;

    /* zoom 定义来自预览器：可见跨度 span ⇔ zoom = 1/sin(span/2) */
    float zoom = 1.0f / sinf(span * 0.5f * DEG2RAD);
    float radius = R0 * zoom * ((float)w / 360.0f);

    /* ---- 每帧只算一次的定点常数 ---- */
    int sinp0 = (int)(sinf(v->lat0 * DEG2RAD) * 16384.0f +
                      (v->lat0 >= 0 ? 0.5f : -0.5f));
    int cosp0 = (int)(cosf(v->lat0 * DEG2RAD) * 16384.0f + 0.5f);
    int lon0_q6 = (int)(v->lon0 * 64.0f + (v->lon0 >= 0 ? 0.5f : -0.5f));
    /* gx = dx/(2r) → Q14，(dx*KX)>>16 */
    int KX = (int)((8192.0f * 65536.0f) / radius);
    /* 掩膜索引：(lon+180)deg64 × (2048/360) → Q16 */
    const int MASK_K = 5826;
    /* 黄铜环在 r2 上的区间 */
    float rin_f  = BEZEL_IN / radius;
    float rout_f = BEZEL_OUT / radius;
    int i_r2_in  = (int)(rin_f * rin_f * (float)Q28_ONE);
    int i_r2_out = (int)(rout_f * rout_f * (float)Q28_ONE);
    /* 刻度只在最外 4.2 像素的一圈里算角度，长刻度更深 1.4px */
    float t1_f = (BEZEL_IN + 1.2f) / radius, t2_f = (BEZEL_IN + 5.4f) / radius;
    float t3_f = (BEZEL_IN + 2.6f) / radius;
    int i_r2_tick0     = (int)(t1_f * t1_f * (float)Q28_ONE);
    int i_r2_tick1     = (int)(t2_f * t2_f * (float)Q28_ONE);
    int i_r2_tick_long = i_r2_tick0;
    int i_r2_tick_short= (int)(t3_f * t3_f * (float)Q28_ONE);

    int q = v->quality < 1 ? 1 : v->quality;

    /* 经纬网（预览器同款阶梯） */
    int gstep = span > 120.0f ? 15 : (span > 40.0f ? 10 : (span > 12.0f ? 5
                : (span > 4.5f ? 2 : 1)));
    int gwdeg_q6 = (int)(span / 260.0f * 64.0f);
    if (gwdeg_q6 < 1) gwdeg_q6 = 1;
    /* (gw-|r|)/gw 的 Q8：((gw-|r|) * inv_gw) >> 16 */
    int inv_gw = (int)((256.0 * 65536.0) / (double)gwdeg_q6);
    int gstep_q6 = gstep * 64;
    /* 取整到网格用乘法倒数，避免每像素两次整数除法（Xtensa 无硬件除法） */
    int inv_gstep = (65536 + gstep_q6 / 2) / gstep_q6;
    int half_step = gstep_q6 / 2;

    const uint8_t *mask  = geo_mask_bin_start;
    const uint8_t *noise = noise_bin_start;

    uint32_t px_count = 0;

    for (int y = 0; y < h; y += q) {
        /* gy = -(2y+1-h)/(2r) → Q14 */
        int dyv = h - 1 - 2 * y;
        int gyv = (dyv * KX) >> 16;
        int gy2 = gyv * gyv;
        int gy_ly = gyv * LY_Q14;
        uint16_t *row0 = dst + (size_t)y * w;

        for (int x = 0; x < w; x += q) {
            int dxv = 2 * x + 1 - w;
            int gx = (dxv * KX) >> 16;
            int r2 = gx * gx + gy2;              /* Q28 */

            int cr, cg, cb;

            if (r2 >= Q28_ONE) {
                cr = cg = cb = 0;                /* 球外 */
            } else {
                int cosc = cosc_of(r2);

                /* ---- 逆正交投影 ---- */
                int slat = (cosc * sinp0 + gyv * cosp0) >> 14;
                if (slat >  Q14_ONE) slat =  Q14_ONE;
                if (slat < -Q14_ONE) slat = -Q14_ONE;
                int lat = asin_deg64(slat);      /* deg*64 */
                int Bq = (cosc * cosp0 - gyv * sinp0) >> 14;
                int lon = lon0_q6 + atan2_deg64(gx, Bq);
                if (lon >= 11520)       lon -= 23040;
                else if (lon < -11520)  lon += 23040;

                /* ---- 陆地掩膜双线性 ---- */
                int mxq = (lon + 11520) * MASK_K;        /* Q16 */
                int myq = (5760 - lat) * MASK_K;
                int x0 = mxq >> 16;
                int tx = (mxq >> 8) & 0xFF;
                int y0 = myq >> 16;
                int ty = (myq >> 8) & 0xFF;
                int x1 = (x0 + 1) & MASK_X_MASK;
                x0 &= MASK_X_MASK;
                y0 = clampi(y0, 0, MASK_H - 1);
                int y1 = clampi(y0 + 1, 0, MASK_H - 1);
                const uint8_t *ra = mask + (size_t)y0 * MASK_ROW_BYTES;
                const uint8_t *rb = mask + (size_t)y1 * MASK_ROW_BYTES;
                int top = (mask_w(ra, x0) * (256 - tx) + mask_w(ra, x1) * tx) >> 8;
                int bot = (mask_w(rb, x0) * (256 - tx) + mask_w(rb, x1) * tx) >> 8;
                int cov = (top * (256 - ty) + bot * ty) >> 8;    /* Q8 0..255 */

                /* ---- 光照级 ---- */
                int lam = (gx * LX_Q14 + gy_ly + cosc * LZ_Q14) >> 14;
                if (lam < 0) lam = 0;
                if (lam > Q14_ONE) lam = Q14_ONE;
                int lam8 = 41 + ((lam * 215) >> 14);             /* Q8 */
                if (lam8 > 255) lam8 = 255;

                /* ---- 海陆颜色（RGB565 分通道混合）---- */
                uint16_t cs = s_sea565[lam8];
                uint16_t cl = s_land565[lam8];
                int sr = (cs >> 11) & 0x1F, sg = (cs >> 5) & 0x3F, sb = cs & 0x1F;
                int lr = (cl >> 11) & 0x1F, lg = (cl >> 5) & 0x3F, lb = cl & 0x1F;

                /* 陆地斑驳：两级噪声 → 增益 Q8（0.72..1.28）
                 * 纹理坐标直接用经纬度 deg*64 缩放，避免逐像素浮点 */
                int uq = (lon * 13) >> 1;          /* lon_deg*1.625 的 Q8 */
                int vq = (lat * 13) >> 1;
                int nu0 = (uq >> 8) & NOISE_MASK;
                int nv0 = (vq >> 8) & NOISE_MASK;
                int fu = uq & 255;
                int fv = vq & 255;
                int nu1 = (nu0 + 1) & NOISE_MASK;
                int nv1 = (nv0 + 1) & NOISE_MASK;
                int nt0 = (noise[nv0 * NOISE_SZ + nu0] * (256 - fu)
                         + noise[nv0 * NOISE_SZ + nu1] * fu) >> 8;
                int nt1 = (noise[nv1 * NOISE_SZ + nu0] * (256 - fu)
                         + noise[nv1 * NOISE_SZ + nu1] * fu) >> 8;
                int b1 = (nt0 * (256 - fv) + nt1 * fv) >> 8;
                int u2 = ((lon * 112) >> 10) & NOISE_MASK;
                int v2 = ((lat * 112) >> 10) & NOISE_MASK;
                int b2 = noise[v2 * NOISE_SZ + u2];
                int gain = 256 + (((b1 - 127) * 23) >> 8)
                               + (((b2 - 127) * 12) >> 8);
                gain = clampi(gain, 184, 327);
                lr = clampi((lr * gain) >> 8, 0, 31);
                lg = clampi((lg * gain) >> 8, 0, 63);
                lb = clampi((lb * gain) >> 8, 0, 31);

                /* 每一步都 +128 再右移：纯截断会在多级混合里累积压暗（蓝通道最先塌） */
                cr = sr + (((lr - sr) * cov + 128) >> 8);
                cg = sg + (((lg - sg) * cov + 128) >> 8);
                cb = sb + (((lb - sb) * cov + 128) >> 8);

                /* ---- 海岸线：双线性过渡带 → 一条暗线 ---- */
                int e8 = (cov * (255 - cov) * 219) >> 14;
                if (e8 > 0) {
                    cr += ((COAST_R - cr) * e8 + 128) >> 8;
                    cg += ((COAST_G - cg) * e8 + 128) >> 8;
                    cb += ((COAST_B - cb) * e8 + 128) >> 8;
                }

                /* ---- 球缘暗角 + 左上高光 ---- */
                int vi = r2 >> 22;                /* 0..64 */
                if (vi > 64) vi = 64;
                int vm = s_vign_q8[vi];
                cr = (cr * vm) >> 8;
                cg = (cg * vm) >> 8;
                cb = (cb * vm) >> 8;
                /* 高光同样是 0..255 口径，落到通道上要各自右移 */
                int sp = s_spec_q8[clampi(lam >> 8, 0, 64)];
                cr += sp >> 3; cg += sp >> 2; cb += sp >> 3;

                /* ---- 经纬网 ---- */
                int kk = ((lat + (lat >= 0 ? half_step : -half_step)) * inv_gstep) >> 16;
                int rl = lat - kk * gstep_q6;
                int kn = ((lon + (lon >= 0 ? half_step : -half_step)) * inv_gstep) >> 16;
                int rn = lon - kn * gstep_q6;
                int arl = rl < 0 ? -rl : rl;
                int arn = rn < 0 ? -rn : rn;
                int cidx = (slat < 0 ? -slat : slat) >> 6;    /* 0..256 */
                if (cidx > 256) cidx = 256;
                int clat = s_clat_q14[cidx];
                int dlon = (arn * clat) >> 14;
                int a_lat = ((gwdeg_q6 - arl) * inv_gw) >> 16;
                int a_lon = ((gwdeg_q6 - dlon) * inv_gw) >> 16;
                if (a_lat < 0) a_lat = 0;
                if (a_lon < 0) a_lon = 0;
                int ga = ((a_lat > a_lon ? a_lat : a_lon) * 46) >> 8;
                if (ga > 0) {
                    cr += ((GRAT_R - cr) * ga + 128) >> 8;
                    cg += ((GRAT_G - cg) * ga + 128) >> 8;
                    cb += ((GRAT_B - cb) * ga + 128) >> 8;
                }
            }

            /* ---- 黄铜舷窗环（固定半径，随缩放不动）---- */
            if (r2 >= i_r2_in && r2 <= i_r2_out) {
                int32_t span_r2 = i_r2_out - i_r2_in;
                int bq = 0;
                if (span_r2 > 0) {
                    bq = (int)(((int32_t)(i_r2_out - r2) * 32) / span_r2);
                }
                bq = clampi(bq, 0, 32);
                uint16_t cbr = s_brass565[bq];
                cr = (cbr >> 11) & 0x1F;
                cg = (cbr >> 5) & 0x3F;
                cb = cbr & 0x1F;

                /* 刻度环：每 6° 一短刻度，每 30° 一长刻度（长刻度向内侧多探 1.4px） */
                if (r2 >= i_r2_tick0 && r2 <= i_r2_tick1) {
                    int ax = (w - 1) / 2 - x;
                    int ay = (h - 1) / 2 - y;
                    int ang = atan2_deg64(ay, ax);          /* ±11520 */
                    if (ang < 0) ang += 23040;
                    if ((ang % 384) < 83) {                 /* 6°*64 = 384 */
                        bool long_tick = (ang % 1920) < 83; /* 30°*64 = 1920 */
                        int need = long_tick ? i_r2_tick_long : i_r2_tick_short;
                        if (r2 >= need) {
                            int a = long_tick ? 159 : 87;
                            cr += ((BRASS_D_R - cr) * a + 128) >> 8;
                            cg += ((BRASS_D_G - cg) * a + 128) >> 8;
                            cb += ((BRASS_D_B - cb) * a + 128) >> 8;
                        }
                    }
                }
            }

            /* 舷窗环之外一律黑。放大后球面半径远超屏幕，屏幕四角会落在
             * 「环外」—— 不裁的话那里仍画着地图，看起来像舷窗外漏了一块海。
             * 全球档本来就整片黑（r2 > Q28_ONE 已在上面置零），所以这条
             * 只对高倍档起作用。 */
            if (r2 > i_r2_out) {
                cr = cg = cb = 0;
            }

            cr = clampi(cr, 0, 31);
            cg = clampi(cg, 0, 63);
            cb = clampi(cb, 0, 31);
            uint16_t c = (uint16_t)((cr << 11) | (cg << 5) | cb);
#if LV_COLOR_16_SWAP
            c = (uint16_t)((c >> 8) | (c << 8));
#endif

            px_count += (uint32_t)(q * q);
            if (q == 1) {
                row0[x] = c;
            } else {
                for (int dy = 0; dy < q; dy++) {
                    int yy = y + dy;
                    if (yy >= h) break;
                    uint16_t *row = dst + (size_t)yy * w + x;
                    for (int dx = 0; dx < q; dx++) {
                        int xx = x + dx;
                        if (xx >= w) break;
                        row[dx] = c;
                    }
                }
            }
        }
    }

    const int level = level_of_span(span);
    int ships = overlay_draw(dst, w, h, v->lat0, v->lon0, radius, level);

    uint32_t us = (uint32_t)(esp_timer_get_time() - t0);
    ESP_LOGI(TAG, "render %dx%d q=%d span=%.1f L%d zoom=%.2f R=%.0f -> %u px %d icons/%d ships in %u ms",
             w, h, q, span, level, zoom, radius, px_count, ships, s_mark_n, us / 1000);
    return us;
}
