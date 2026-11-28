#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""定点管线离线复刻（与 main/apps/shipais_globe.c 逐行对应）。

目的：把固件里的整数算法原样搬到 numpy，在 PC 上跑，和浮点参考渲染器
（tools/globe_preview.py）的同一视角对比。这样调颜色/找溢出不用反复烧板子。

用法：
  python tools/globe_int_check.py            # 输出 docs/preview/int_check.png
  python tools/globe_int_check.py --diff     # 同时打印与浮点版的分区平均色差
"""

from __future__ import annotations

import argparse
import math
import os
import sys

import numpy as np
from PIL import Image

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, os.path.join(ROOT, "tools"))

# ---- 与 C 完全一致的常量 ----
MASK_W, MASK_H = 2048, 1024
NOISE_SZ = 64
R0 = 168.0
BEZEL_IN, BEZEL_OUT = 171.0, 180.0
Q14_ONE = 16384
Q28_ONE = 1 << 28

SEA_DARK = (7, 19, 26)
SEA_LIT = (30, 66, 80)
LAND_SH = (74, 58, 34)
LAND_MID = (152, 124, 80)
LAND_HI = (214, 192, 150)
BRASS_D = (110, 82, 38)
BRASS_M = (176, 141, 79)
BRASS_H = (238, 213, 154)

LX_Q14, LY_Q14, LZ_Q14 = -6978, 8638, 12291
# 注意：与 C 一致，这里用 RGB565 通道量纲（R/B 0..31，G 0..63）
NOSPEC = [False]
COAST = (6, 9, 2)      # 48,37,22
GRAT = (26, 45, 15)    # 212,181,124


def lut3(a, b, c):
    out = np.zeros((32, 3), np.float32)
    for i in range(32):
        t = i / 31.0
        if t < 0.55:
            k = t / 0.55
            p, q = np.array(a, np.float32), np.array(b, np.float32)
        else:
            k = (t - 0.55) / 0.45
            p, q = np.array(b, np.float32), np.array(c, np.float32)
        out[i] = p + (q - p) * k
    return out


def rgb565(r, g, b):
    return ((r & 0xF8) << 8) | ((g & 0xFC) << 3) | (b >> 3)


def build_tables():
    T = {}
    land = lut3(LAND_SH, LAND_MID, LAND_HI)
    brass = lut3(BRASS_D, BRASS_M, BRASS_H)
    sea565 = np.zeros(256, np.int32)
    land565 = np.zeros(256, np.int32)
    brass565 = np.zeros(33, np.int32)
    for i in range(256):
        t = i / 255.0
        tt = min(t, 1.0) * 31.0
        i32 = min(31, int(tt))
        i32b = min(31, i32 + 1)
        kk2 = tt - i32
        c_sea = tuple(SEA_DARK[c] + (SEA_LIT[c] - SEA_DARK[c]) * (i / 255.0) for c in range(3))
        c_land = tuple(land[i32][c] + (land[i32b][c] - land[i32][c]) * kk2 for c in range(3))
        sea565[i] = rgb565(int(c_sea[0] + .5), int(c_sea[1] + .5), int(c_sea[2] + .5))
        land565[i] = rgb565(int(c_land[0] + .5), int(c_land[1] + .5), int(c_land[2] + .5))
    for i in range(32):
        t = i / 31.0
        sr = SEA_DARK[0] + (SEA_LIT[0] - SEA_DARK[0]) * t
        sg = SEA_DARK[1] + (SEA_LIT[1] - SEA_DARK[1]) * t
        sb = SEA_DARK[2] + (SEA_LIT[2] - SEA_DARK[2]) * t
        brass565[i] = rgb565(int(brass[i][0] + .5), int(brass[i][1] + .5),
                             int(brass[i][2] + .5))
    brass565[32] = brass565[31]
    T["sea"] = sea565
    T["land"] = land565
    T["brass"] = brass565

    vig = np.zeros(65, np.int32)
    spec = np.zeros(65, np.int32)
    for k in range(65):
        r2 = k / 64.0
        vig[k] = int((0.34 + 0.66 * (1.0 - r2) ** 0.30) * 256 + 0.5)
        spec[k] = int((k / 64.0) ** 11 * 22 + 0.5)
    T["vig"] = vig
    T["spec"] = spec

    cosc = np.zeros(257, np.int32)
    clat = np.zeros(257, np.int32)
    for i in range(257):
        cosc[i] = int(math.sqrt(max(0.0, 1.0 - i / 256.0)) * 16384 + 0.5)
        clat[i] = int(math.sqrt(max(0.0, 1.0 - (i / 256.0) ** 2)) * 16384 + 0.5)
    T["cosc"] = cosc
    T["clat"] = clat

    asin_t = np.zeros(1025, np.int32)
    atan_t = np.zeros(1026, np.int32)      # 1026 = 1024 索引 + 1 个插值尾项 + 1 冗余
    for i in range(1026):
        x = i / 512.0 - 1.0
        asin_t[min(i, 1024)] = int(math.asin(max(-1.0, min(1.0, x))) * 57.295779513 * 64
                                   + (0.5 if x >= 0 else -0.5))
        atan_t[i] = int(math.atan(min(i, 1024) / 1024.0) * 57.295779513 * 64 + 0.5)
    T["asin"] = asin_t
    T["atan"] = atan_t
    return T


def s_(v):
    """截断到 int32（模拟 C 的 int 溢出）"""
    return np.int32(np.clip(v, -2**31, 2**31 - 1)).astype(np.int32)


def render(mask, noise, lat0, lon0, span, w=360, h=360, T=None, q=1, dbg=None):
    T = T or build_tables()
    zoom = 1.0 / math.sin(math.radians(span) * 0.5)
    radius = R0 * zoom * (w / 360.0)

    sinp0 = int(math.sin(math.radians(lat0)) * 16384 + (0.5 if lat0 >= 0 else -0.5))
    cosp0 = int(math.cos(math.radians(lat0)) * 16384 + 0.5)
    lon0_q6 = int(lon0 * 64 + (0.5 if lon0 >= 0 else -0.5))
    KX = int((8192.0 * 65536.0) / radius)
    MASK_K = 5826
    i_r2_in = int((BEZEL_IN / radius) ** 2 * Q28_ONE)
    i_r2_out = int((BEZEL_OUT / radius) ** 2 * Q28_ONE)
    i_r2_tick0 = int(((BEZEL_IN + 1.2) / radius) ** 2 * Q28_ONE)
    i_r2_tick1 = int(((BEZEL_IN + 5.4) / radius) ** 2 * Q28_ONE)
    i_r2_tick_long = int(((BEZEL_IN + 1.2) / radius) ** 2 * Q28_ONE)
    i_r2_tick_short = int(((BEZEL_IN + 2.6) / radius) ** 2 * Q28_ONE)
    gstep = 15 if span > 120 else (10 if span > 40 else (5 if span > 12 else (2 if span > 4.5 else 1)))
    gwdeg_q6 = max(1, int(span / 260.0 * 64))
    inv_gw = int((256.0 * 65536.0) / gwdeg_q6)
    gstep_q6 = gstep * 64
    inv_gstep = (65536 + gstep_q6 // 2) // gstep_q6
    half_step = gstep_q6 // 2

    out = np.zeros((h, w, 3), np.uint8)

    for y in range(0, h, q):
        dyv = h - 1 - 2 * y
        gyv = (dyv * KX) >> 16
        gy2 = gyv * gyv
        gy_ly = gyv * LY_Q14
        for x in range(0, w, q):
            dxv = 2 * x + 1 - w
            gx = (dxv * KX) >> 16
            r2 = gx * gx + gy2
            if r2 >= Q28_ONE:
                cr = cg = cb = 0
            else:
                idx = r2 >> 20
                cosc = 0 if idx >= 256 else int(T["cosc"][idx] + ((T["cosc"][min(idx + 1, 256)] - T["cosc"][idx]) * ((r2 >> 12) & 0xFF) >> 8))
                slat = (cosc * sinp0 + gyv * cosp0) >> 14
                slat = max(-Q14_ONE, min(Q14_ONE, slat))
                pos = slat + Q14_ONE
                ai = pos >> 5
                af = pos & 31
                if ai > 1023:
                    ai, af = 1023, 31
                lat = int(T["asin"][ai] + ((T["asin"][ai + 1] - T["asin"][ai]) * af >> 5))
                Bq = (cosc * cosp0 - gyv * sinp0) >> 14
                # atan2
                ax, ay = abs(Bq), abs(gx)
                if ax == 0 and ay == 0:
                    ang = 0
                else:
                    mn, mx = (ax, ay) if ax < ay else (ay, ax)
                    rq = min(16384, (mn << 14) // mx) if mx else 16384
                    idx_ = rq >> 4
                    a = int(T["atan"][idx_] +
                            ((int(T["atan"][idx_ + 1]) - int(T["atan"][idx_])) * (rq & 15) >> 4))
                    if ay > ax:
                        a = 5760 - a
                    if Bq < 0:
                        a = 11520 - a
                    if gx < 0:
                        a = -a
                    ang = a
                lon = lon0_q6 + ang
                if lon >= 11520:
                    lon -= 23040
                elif lon < -11520:
                    lon += 23040

                mxq = (lon + 11520) * MASK_K
                myq = (5760 - lat) * MASK_K
                x0 = mxq >> 16
                tx = (mxq >> 8) & 0xFF
                y0 = myq >> 16
                ty = (myq >> 8) & 0xFF
                x1 = (x0 + 1) & (MASK_W - 1)
                x0 &= (MASK_W - 1)
                y0 = max(0, min(MASK_H - 1, y0))
                y1 = max(0, min(MASK_H - 1, y0 + 1))

                def bit(row, xx):
                    return 255 if (int(mask[row, xx >> 3]) >> (7 - (xx & 7))) & 1 else 0
                ra, rb = y0, y1
                top = (bit(ra, x0) * (256 - tx) + bit(ra, x1) * tx) >> 8
                bot = (bit(rb, x0) * (256 - tx) + bit(rb, x1) * tx) >> 8
                cov = (top * (256 - ty) + bot * ty) >> 8

                lam = (gx * LX_Q14 + gy_ly + cosc * LZ_Q14) >> 14
                lam = max(0, min(Q14_ONE, lam))
                lam8 = 41 + ((lam * 215) >> 14)
                lvl = min(31, (lam8 * 31) >> 8)

                i8 = min(255, lam8)
                cs, cl = int(T["sea"][i8]), int(T["land"][i8])
                sr, sg, sb = (cs >> 11) & 0x1F, (cs >> 5) & 0x3F, cs & 0x1F
                lr, lg, lb = (cl >> 11) & 0x1F, (cl >> 5) & 0x3F, cl & 0x1F

                # 低频八度用双线性（否则 1 个 texel ≈ 4~5 屏像素，肉眼是方块）
                uq = ((lon * 13) >> 1)          # lon_deg*1.625 的 Q8
                vq = ((lat * 13) >> 1)
                u0 = (uq >> 8) & (NOISE_SZ - 1)
                v0 = (vq >> 8) & (NOISE_SZ - 1)
                fu = uq & 255
                fv = vq & 255
                u1b = (u0 + 1) & (NOISE_SZ - 1)
                v1b = (v0 + 1) & (NOISE_SZ - 1)
                t0 = (int(noise[v0 * NOISE_SZ + u0]) * (256 - fu)
                      + int(noise[v0 * NOISE_SZ + u1b]) * fu) >> 8
                t1 = (int(noise[v1b * NOISE_SZ + u0]) * (256 - fu)
                      + int(noise[v1b * NOISE_SZ + u1b]) * fu) >> 8
                b1 = (t0 * (256 - fv) + t1 * fv) >> 8
                u2 = ((lon * 112) >> 10) & (NOISE_SZ - 1)
                v2 = ((lat * 112) >> 10) & (NOISE_SZ - 1)
                b2 = int(noise[v2 * NOISE_SZ + u2])
                gain = 256 + (((b1 - 127) * 23) >> 8) + (((b2 - 127) * 12) >> 8)
                gain = max(184, min(327, gain))
                lr = max(0, min(31, (lr * gain) >> 8))
                lg = max(0, min(63, (lg * gain) >> 8))
                lb = max(0, min(31, (lb * gain) >> 8))

                if dbg == (x, y):
                    print("DBG xy=(%d,%d) lat=%d lon=%d cov=%d lvl=%d lam=%d r2=%d"
                          % (x, y, lat, lon, cov, lvl, lam, r2))
                    print("    sea565=%04x land565=%04x sr/sg/sb=%d/%d/%d lr/lg/lb=%d/%d/%d gain=%d"
                          % (cs, cl, sr, sg, sb, lr, lg, lb, gain))
                cr = sr + (((lr - sr) * cov + 128) >> 8)
                cg = sg + (((lg - sg) * cov + 128) >> 8)
                cb = sb + (((lb - sb) * cov + 128) >> 8)

                e8 = (cov * (255 - cov) * 219) >> 14
                if e8 > 0:
                    cr += ((COAST[0] - cr) * e8 + 128) >> 8
                    cg += ((COAST[1] - cg) * e8 + 128) >> 8
                    cb += ((COAST[2] - cb) * e8 + 128) >> 8

                vi = min(64, r2 >> 22)
                vm = int(T["vig"][vi])
                cr = (cr * vm) >> 8
                cg = (cg * vm) >> 8
                cb = (cb * vm) >> 8
                if not NOSPEC[0]:
                    sp = int(T["spec"][max(0, min(64, lam >> 8))])
                    cr += sp >> 3
                    cg += sp >> 2
                    cb += sp >> 3

                kk = ((lat + (half_step if lat >= 0 else -half_step)) * inv_gstep) >> 16
                rl = lat - kk * gstep_q6
                kn = ((lon + (half_step if lon >= 0 else -half_step)) * inv_gstep) >> 16
                rn = lon - kn * gstep_q6
                arl, arn = abs(rl), abs(rn)
                cidx = min(256, abs(slat) >> 6)
                clatv = int(T["clat"][cidx])
                dlon = (arn * clatv) >> 14
                a_lat = max(0, ((gwdeg_q6 - arl) * inv_gw) >> 16)
                a_lon = max(0, ((gwdeg_q6 - dlon) * inv_gw) >> 16)
                ga = ((max(a_lat, a_lon)) * 46) >> 8
                if ga > 0:
                    cr += ((GRAT[0] - cr) * ga + 128) >> 8
                    cg += ((GRAT[1] - cg) * ga + 128) >> 8
                    cb += ((GRAT[2] - cb) * ga + 128) >> 8

            if i_r2_in <= r2 <= i_r2_out:
                span_r2 = i_r2_out - i_r2_in
                bq = ((i_r2_out - r2) * 32) // span_r2 if span_r2 > 0 else 0
                bq = max(0, min(32, bq))
                cbr = int(T["brass"][bq])
                cr, cg, cb = (cbr >> 11) & 0x1F, (cbr >> 5) & 0x3F, cbr & 0x1F
                # 刻度：每 6° 短、每 30° 长（只在最外 4.2px 的一圈里算角度）
                if i_r2_tick0 <= r2 <= i_r2_tick1:
                    ax_, ay_ = x - (w - 1) // 2, (h - 1) // 2 - y
                    mn_, mx_ = (abs(ax_), abs(ay_)) if abs(ax_) < abs(ay_) else (abs(ay_), abs(ax_))
                    if mx_:
                        rq_ = min(16384, (mn_ << 14) // mx_)
                        ix_ = rq_ >> 4
                        ang_ = int(T["atan"][ix_] +
                                   ((int(T["atan"][ix_ + 1]) - int(T["atan"][ix_])) * (rq_ & 15) >> 4))
                        if abs(ay_) > abs(ax_):
                            ang_ = 5760 - ang_
                        if ax_ < 0:
                            ang_ = 11520 - ang_
                        if ay_ < 0:
                            ang_ = -ang_
                    else:
                        ang_ = 0
                    if ang_ < 0:
                        ang_ += 23040
                    m6 = ang_ % 384          # 6°*64
                    if m6 < 83:
                        long_tick = (ang_ % 1920) < 83   # 30°*64
                        need = i_r2_tick_long if long_tick else i_r2_tick_short
                        if r2 >= need:
                            aa = 159 if long_tick else 87
                            cr += ((6 - cr) * aa) >> 8
                            cg += ((9 - cg) * aa) >> 8
                            cb += ((2 - cb) * aa) >> 8

            cr = max(0, min(31, cr))
            cg = max(0, min(63, cg))
            cb = max(0, min(31, cb))
            rgb = np.array([cr * 255 // 31, cg * 255 // 63, cb * 255 // 31], np.uint8)
            for dy in range(q):
                for dx in range(q):
                    if y + dy < h and x + dx < w:
                        out[y + dy, x + dx] = rgb
    return out


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--out", default=os.path.join(ROOT, "docs", "preview", "int_check.png"))
    ap.add_argument("--lat", type=float, default=26.6)
    ap.add_argument("--lon", type=float, default=56.5)
    ap.add_argument("--span", type=float, default=50.0)
    ap.add_argument("--nospec", action="store_true")
    ap.add_argument("--dbg", default=None, help="打印某像素中间量，如 60,60")
    args = ap.parse_args()

    mp = os.path.join(ROOT, "main", "assets", "geo_mask.bin")
    npz = os.path.join(ROOT, "main", "assets", "noise.bin")
    mask = np.fromfile(mp, np.uint8).reshape(MASK_H, MASK_W // 8)
    noise = np.fromfile(npz, np.uint8)

    NOSPEC[0] = args.nospec
    dbg = tuple(int(t) for t in args.dbg.split(",")) if args.dbg else None
    img = render(mask, noise, args.lat, args.lon, args.span, dbg=dbg)
    Image.fromarray(img).save(args.out)
    print("saved", os.path.relpath(args.out, ROOT))

    # 关键点采样，方便和真机截图逐点对
    for p in [(60, 60), (90, 90), (180, 180), (240, 150)]:
        print("  px", p, img[p[1], p[0]])


if __name__ == "__main__":
    main()
