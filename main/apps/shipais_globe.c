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
static int16_t  s_atan_deg64[1025];  /* atan(i/1024)，deg*64（0..2880） */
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
    for (int i = 0; i <= 1024; i++) {
        float x = (float)i / 512.0f - 1.0f;      /* asin 自变量 -1..1 */
        s_asin_deg64[i] = (int16_t)(asinf(x) * RAD2DEG * 64.0f +
                                    (x >= 0 ? 0.5f : -0.5f));
        float t = (float)i / 1024.0f;             /* atan 自变量 0..1 */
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

/* atan2(y,x) → 角度 deg*64（±11520） */
static inline __attribute__((always_inline)) int atan2_deg64(int y, int x)
{
    int ax = x < 0 ? -x : x;
    int ay = y < 0 ? -y : y;
    if (ax == 0 && ay == 0) {
        return 0;
    }
    int mn = ax < ay ? ax : ay;
    int mx = ax < ay ? ay : ax;
    int r = (mn << 10) / mx;                   /* 0..1024 */
    if (r > 1024) r = 1024;
    int a = s_atan_deg64[r];
    /* 注意分支方向：tan 求的是 min/max，当 |y|>|x| 时结果是 atan(|x|/|y|)，
     * 必须用 90° 减回去。写反会让经度场整体扭曲（表现为"地球转到了别处"）。 */
    if (ay > ax) a = 5760 - a;                 /* 5760 = 90°*64 */
    if (x < 0) a = 11520 - a;                  /* 11520 = 180°*64 */
    if (y < 0) a = -a;
    return a;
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

    uint32_t us = (uint32_t)(esp_timer_get_time() - t0);
    ESP_LOGI(TAG, "render %dx%d q=%d span=%.1f zoom=%.2f R=%.0f -> %u px in %u ms",
             w, h, q, span, zoom, radius, px_count, us / 1000);
    return us;
}
