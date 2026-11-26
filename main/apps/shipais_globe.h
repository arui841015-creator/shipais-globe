/*
 * SHIPAIS · 船舶瞭望 —— 球面视图参数与渲染入口
 *
 * 只声明「画什么」，不依赖 LVGL 对象：把 view 丢给 shipais_globe_render()
 * 就得到一帧 RGB565。这样以后加「拖动惯性」「船位叠加」「离屏预渲染」
 * 都不用改这里的接口。
 */

#pragma once

#include <stdint.h>
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    float   lat0;     /* 视角中心纬度（度，北正） */
    float   lon0;     /* 视角中心经度（度，东正） */
    float   span;     /* 屏幕可见跨度（度）：50=默认档，180=全球档 */
    uint8_t quality;  /* 1=逐像素（静止）；2=2x2 块（拖动中，快 4 倍） */
} shipais_view_t;

/** 一次性初始化（建查找表）。返回 false 表示素材不可用。幂等。 */
bool shipais_globe_init(void);

/**
 * 渲染一帧到 RGB565 缓冲（行优先，已按 LV_COLOR_16_SWAP 处理字节序）。
 * 返回耗时（微秒），便于在日志里核对帧率。
 */
uint32_t shipais_globe_render(uint16_t *dst, int w, int h,
                              const shipais_view_t *view);

/* ---------------------------------------------------------------------------
 * 船位叠加
 *
 * 船位是「球面上的点」，不是屏幕上的点：拖动 / 缩放后同一艘船会落到不同像素。
 * 所以这里只接收经纬度，投影与绘制全部由光栅化器负责（和地形共用同一套
 * 正交投影，绝不会出现「船浮在陆地外」的错位）。
 *
 * 每帧渲染时顺便把投影结果缓存下来，点击命中就是在缓存上做最近邻反查。
 * ------------------------------------------------------------------------- */
typedef struct {
    float    lat, lon;    /* 度 */
    uint16_t sog;         /* 节 ×10，0xFFFF = 无效 */
    uint16_t cog;         /* 度 ×10，0xFFFF = 无效 */
    uint8_t  type;        /* AIS 船型码 */
    uint8_t  navstat;     /* 航行状态 */
    uint8_t  age15;       /* 数据年龄 ÷15s，255 = 未知 */
    uint8_t  _pad;
    uint32_t mmsi;
} shipais_marker_t;

/** 换一批船（拷贝进去；传 NULL / 0 表示清空）。 */
void shipais_globe_set_markers(const shipais_marker_t *m, int n);

/** 当前这批船里有多少条（含视野外的）。 */
int shipais_globe_marker_count(void);

/** 高亮某条船（-1 取消）。高亮环画在船位外圈，点中浮窗时用。 */
void shipais_globe_select(int idx);

/** 屏幕坐标 (x,y) 命中哪条船（半径按当前缩放自适应）。-1 = 没点中。 */
int shipais_globe_hit(int x, int y);

/** 取某条船上一帧的屏幕坐标；返回 false 表示它不在当前视野（背面/视野外）。 */
bool shipais_globe_marker_screen(int idx, int *x, int *y);

#ifdef __cplusplus
}
#endif
