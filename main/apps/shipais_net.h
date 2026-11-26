/*
 * shipais_net.h —— 设备端数据链路（中继发现 + /ships 二进制拉取 + /vessel 档案）
 *
 * 分工：
 *   · 本模块只做「网」，不认识 LVGL，也不认识球面；UI 通过 shipais_net_ships()
 *     取一份只读快照，自己决定怎么画。
 *   · 中继地址不写死：开机 / 连上 WiFi 后向局域网广播 UDP 发现包（端口 8766），
 *     中继回包后记住它的 IP（NVS `shipais_net`/`host`），下次直接用。
 *     这样换路由器 / 换机器都不用重新编译固件。
 */

#pragma once

#include <stdbool.h>
#include <stdint.h>

#define SHIPAIS_NET_MAX_SHIPS  2048

/* 与中继协议 v1 的 20 字节记录一一对应（见 docs/RELAY-PROTOCOL.md）。 */
typedef struct {
    uint32_t mmsi;
    int32_t  latE7;
    int32_t  lonE7;
    uint16_t sogE1;      /* 0xFFFF = 无效 */
    uint16_t cogE1;      /* 0xFFFF = 无效 */
    uint8_t  hdg;        /* ×2 度，0xFF = 无效 */
    uint8_t  type;       /* AIS 船型码，0xFF = 未知 */
    uint8_t  navstat;    /* 航行状态，0xFF = 未知 */
    uint8_t  age15;      /* 数据年龄 ÷15s，255 = ≥63 分钟 */
} shipais_ship_t;

/* 单船档案（/vessel 的 JSON 里挑几个上屏用得上的字段） */
typedef struct {
    uint32_t mmsi;
    bool     ready;      /* true = 已拉到（哪怕字段为空） */
    char     name[40];   /* 中文名优先，没有则英文名 */
    char     type_name[24];
    char     flag[16];
    int32_t  length;     /* 米，-1 = 未知 */
    int32_t  dwt;
} shipais_vessel_t;

/* 启动后台任务（幂等）。要等 WiFi 连上之后才会有实际动作。 */
void shipais_net_start(void);

/* 请求刷新某个视野（内部去抖 800ms，并合并相同的请求）。 */
void shipais_net_request(float lat, float lon, float span);

/* 取当前船位快照（只读；下次刷新时内容会被替换，指针本身在两次刷新之间稳定）。 */
const shipais_ship_t *shipais_net_ships(int *n);

/* 视野覆盖进度：0..100（X-Tiles 的 ready/total），100 = 本次视野已取全。 */
int shipais_net_coverage(void);

bool shipais_net_online(void);

/* 当前这包数据是否来自中继的离线快照（协议 flags bit1）。
 * VOC 鉴权不可用时中继会回放本地 JSON，界面据此标注 SNAP，别当成实时。 */
bool shipais_net_snapshot(void);

const char *shipais_net_host(void);

/* 请求某条船的档案（异步）；用 shipais_net_vessel() 轮询结果。 */
void shipais_net_request_vessel(uint32_t mmsi);
bool shipais_net_vessel(uint32_t mmsi, shipais_vessel_t *out);

/* 串口 'i' 用的自检日志：状态 / 主机 / 船数 / 上次耗时。 */
void shipais_net_log_status(void);
