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

#ifdef __cplusplus
}
#endif
