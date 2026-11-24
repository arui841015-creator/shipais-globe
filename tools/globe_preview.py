#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""SHIPAIS 360x360 圆屏视觉定稿渲染器（PC 侧，numpy + Pillow）。

目的：在写 C 之前，用**与固件完全相同的投影/着色/调色公式**渲出定稿图。
任何在这里定下来的颜色、尺寸、构图，都可以一比一落到 shipais_globe.c。

用法：
  python tools/globe_preview.py                # 出全部场景
  python tools/globe_preview.py --scene hormuz # 只出一个
"""

from __future__ import annotations

import argparse
import json
import math
import os
import sys

import numpy as np
from PIL import Image, ImageDraw, ImageFont

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
GEOJSON = os.path.join(ROOT, "assets_src", "ne_50m_land.geojson")
CACHE = os.path.join(ROOT, "assets_src", ".cache", "land_4096.npy")
OUTDIR = os.path.join(ROOT, "docs", "preview")

SS = 3                     # 超采样倍数：内部按 1080 画，再降到 360
BASE = 360
R0 = 168.0                 # zoom=1.0 时球半径（360 屏）
BEZEL_IN = 171.0           # 固定舷窗式黄铜内圈
def _pick_font(cands):
    for p in cands:
        if os.path.isfile(p):
            return p
    raise SystemExit("找不到可用中文字体，请安装 Noto Sans SC 或修改 FONT 路径")


FONT_CANDS = [
    os.path.join(os.environ.get("WINDIR", r"C:\Windows"), "Fonts", "NotoSansSC-Regular.otf"),
    os.path.join(os.environ.get("WINDIR", r"C:\Windows"), "Fonts", "Noto Sans SC Medium.otf"),
    os.path.join(os.environ.get("WINDIR", r"C:\Windows"), "Fonts", "msyh.ttc"),
    os.path.join(os.environ.get("WINDIR", r"C:\Windows"), "Fonts", "simhei.ttf"),
]
FONT_B_CANDS = [
    os.path.join(os.environ.get("WINDIR", r"C:\Windows"), "Fonts", "Noto Sans SC Bold.otf"),
    os.path.join(os.environ.get("WINDIR", r"C:\Windows"), "Fonts", "msyhbd.ttc"),
    os.path.join(os.environ.get("WINDIR", r"C:\Windows"), "Fonts", "simhei.ttf"),
]
FONT = _pick_font(FONT_CANDS)
FONT_B = _pick_font(FONT_B_CANDS)

# ---- 调色：深墨海 + 羊皮纸陆地 + 黄铜（8 材料 x 32 光照级）
SEA_DARK = np.array([7, 19, 26], np.float32)
SEA_LIT = np.array([30, 66, 80], np.float32)
LAND_SH = np.array([74, 58, 34], np.float32)
LAND_MID = np.array([152, 124, 80], np.float32)
LAND_HI = np.array([214, 192, 150], np.float32)
COAST = np.array([48, 37, 22], np.float32)
GRAT = np.array([212, 181, 124], np.float32)
BRASS_D = np.array([110, 82, 38], np.float32)
BRASS_M = np.array([176, 141, 79], np.float32)
BRASS_H = np.array([238, 213, 154], np.float32)
CARD_BG = np.array([44, 38, 28], np.float32)
CARD_EDGE = np.array([188, 154, 96], np.float32)
INK = np.array([238, 226, 200], np.float32)

SHIP_COLOR = {
    "tanker": np.array([196, 69, 45], np.float32),
    "fishing": np.array([94, 130, 63], np.float32),
    "cargo": np.array([60, 90, 128], np.float32),
    "other": np.array([138, 143, 148], np.float32),
}

LIGHT = np.array([-0.42, 0.52, 0.74], np.float32)
LIGHT /= np.linalg.norm(LIGHT)


# ------------------------------------------------------------------ 陆地数据
def load_coverage():
    sys.path.insert(0, os.path.join(ROOT, "tools"))
    from gen_geo_assets import load_rings, rasterize  # noqa: E402
    rings = load_rings(GEOJSON)
    if os.path.isfile(CACHE):
        return np.load(CACHE), rings
    print("构建陆地覆盖度缓存（首次约需 30s）…")
    cov = rasterize(rings, 4096, 2048, ss=2)
    os.makedirs(os.path.dirname(CACHE), exist_ok=True)
    np.save(CACHE, cov.astype(np.float32))
    return cov.astype(np.float32), rings


def sample_win(arr: np.ndarray, lat_hi: float, lat_lo: float,
               lon_lo: float, lon_hi: float, lat: np.ndarray, lon: np.ndarray,
               wrap: bool = False) -> np.ndarray:
    """在任意经纬窗口的覆盖度图上双线性采样。"""
    h, w = arr.shape
    x = (lon - lon_lo) / (lon_hi - lon_lo) * w - 0.5
    if wrap:
        x = np.mod(x, w - 1e-3)
    else:
        x = np.clip(x, 0, w - 1.001)
    y = (lat_hi - lat) / (lat_hi - lat_lo) * h - 0.5
    y = np.clip(y, 0, h - 1.001)
    x0 = np.floor(x).astype(np.int32)
    y0 = np.floor(y).astype(np.int32)
    fx = (x - x0)[..., None]
    fy = (y - y0)[..., None]
    x1 = (x0 + 1) % w if wrap else np.minimum(x0 + 1, w - 1)
    y1 = np.minimum(y0 + 1, h - 1)
    a = arr[y0, x0][..., None]
    b = arr[y0, x1][..., None]
    c = arr[y1, x0][..., None]
    d = arr[y1, x1][..., None]
    return (a * (1 - fx) * (1 - fy) + b * fx * (1 - fy)
            + c * (1 - fx) * fy + d * fx * fy)[..., 0]


def build_local_cov(rings, lat0: float, lon0: float, half_deg: float,
                    n: int = 1400):
    """按当前视野窗口就地重栅格化陆地（高倍档用它代替全球掩膜，保持海岸清晰）。"""
    lat_hi = min(90.0, lat0 + half_deg)
    lat_lo = max(-90.0, lat0 - half_deg)
    lon_half = half_deg / max(math.cos(math.radians(lat0)), 0.18)
    lon_lo, lon_hi = lon0 - lon_half, lon0 + lon_half

    img = Image.new("L", (n, n), 0)
    d = ImageDraw.Draw(img)
    for ring in rings:
        lons = [p[0] for p in ring]
        lats = [p[1] for p in ring]
        for shift in (-360.0, 0.0, 360.0):
            lo, hi = min(lons) + shift, max(lons) + shift
            if hi < lon_lo - 1 or lo > lon_hi + 1:
                continue
            if max(lats) < lat_lo - 1 or min(lats) > lat_hi + 1:
                continue
            pts = [((p[0] + shift - lon_lo) / (lon_hi - lon_lo) * n,
                    (lat_hi - p[1]) / (lat_hi - lat_lo) * n) for p in ring]
            d.polygon(pts, fill=255)
            break
    arr = np.asarray(img, dtype=np.float32) / 255.0
    arr = _box_blur(arr, 1)
    return arr, lat_hi, lat_lo, lon_lo, lon_hi


# ------------------------------------------------------------------ 投影
def screen_to_latlon(nx, ny, lat0, lon0):
    """正交投影逆映射。nx/ny 为归一化屏幕坐标（y 向上）。"""
    r2 = nx * nx + ny * ny
    inside = r2 <= 1.0
    rho = np.sqrt(np.minimum(r2, 1.0))
    cosc = np.sqrt(np.maximum(1e-9, 1.0 - np.minimum(r2, 1.0)))
    p0 = math.radians(lat0)
    sinp0, cosp0 = math.sin(p0), math.cos(p0)
    denom = np.where(rho < 1e-6, 1e-6, rho)
    lat = np.arcsin(np.clip(cosc * sinp0 + (ny * rho * cosp0) / denom, -1, 1))
    lon = math.radians(lon0) + np.arctan2(
        nx * rho, rho * cosc * cosp0 - ny * rho * sinp0)
    lat = np.where(rho < 1e-6, p0, lat)
    return np.degrees(lat), np.degrees(lon), inside


def latlon_to_screen(lat, lon, lat0, lon0, radius, cx, cy):
    """正交投影正映射，返回 (px, py, visible_z)。"""
    p = math.radians(lat)
    l = np.radians(lon - lon0)
    p0 = math.radians(lat0)
    cosc = (math.sin(p0) * np.sin(p) + math.cos(p0) * np.cos(p)
            * np.cos(l))
    X = np.cos(p) * np.sin(l)
    Y = math.cos(p0) * np.sin(p) - math.sin(p0) * np.cos(p) * np.cos(l)
    return cx + radius * X, cy - radius * Y, cosc


def bearing_to_screen_deg(lat, lon, cog_deg, lat0, lon0, radius, cx, cy):
    """把地理航向换成屏幕角（球面投影会扭转方向，必须推一步再投影）。"""
    d = math.radians(0.8)
    b = math.radians(cog_deg)
    p1 = math.radians(lat)
    l1 = np.radians(lon)
    p2 = np.arcsin(math.sin(p1) * math.cos(d)
                   + math.cos(p1) * math.sin(d) * math.cos(b))
    l2 = l1 + math.atan2(math.sin(b) * math.sin(d) * math.cos(p1),
                         math.cos(d) - math.sin(p1) * math.sin(p2))
    x1, y1, _ = latlon_to_screen(lat, lon, lat0, lon0, radius, cx, cy)
    x2, y2, _ = latlon_to_screen(math.degrees(p2), math.degrees(l2),
                                 lat0, lon0, radius, cx, cy)
    return math.degrees(math.atan2(y2 - y1, x2 - x1))


# ------------------------------------------------------------------ 着色
def lut2(c0, c1, n=32):
    t = np.linspace(0, 1, n, dtype=np.float32)[:, None]
    return c0[None, :] * (1 - t) + c1[None, :] * t


def lut3(c0, c1, c2, n=32):
    out = []
    for i in range(n):
        t = i / (n - 1)
        if t < 0.55:
            k = t / 0.55
            out.append(c0 * (1 - k) + c1 * k)
        else:
            k = (t - 0.55) / 0.45
            out.append(c1 * (1 - k) + c2 * k)
    return np.array(out, np.float32)


SEA_LUT = lut2(SEA_DARK, SEA_LIT)
LAND_LUT = lut3(LAND_SH, LAND_MID, LAND_HI)


def _box_blur(a: np.ndarray, r: int) -> np.ndarray:
    """可分离盒模糊（cumsum 实现），用于近岸浅海带。"""
    if r < 1:
        return a
    k = 2 * r + 1

    def bl(d, axis):
        pad = [(0, 0)] * d.ndim
        pad[axis] = (r, r)
        p = np.pad(d, pad, mode="edge")
        c = np.cumsum(p, axis=axis, dtype=np.float32)
        z = np.zeros_like(np.take(c, [0], axis=axis))
        c = np.concatenate([z, c], axis=axis)      # 前置 0，使逐差窗口长度正确
        sl_hi = [slice(None)] * d.ndim
        sl_lo = [slice(None)] * d.ndim
        sl_hi[axis] = slice(k, None)
        sl_lo[axis] = slice(0, -k)
        return (c[tuple(sl_hi)] - c[tuple(sl_lo)]) / k

    return bl(bl(a, 0), 1)


def _vnoise(lat, lon, freq, seed=0.0):
    """平滑值噪声（双线性 + smoothstep），避免放大后出现方格。"""
    x = lon * freq + seed
    y = lat * freq + seed * 0.37
    xi, yi = np.floor(x), np.floor(y)
    fx, fy = x - xi, y - yi
    fx = fx * fx * (3 - 2 * fx)
    fy = fy * fy * (3 - 2 * fy)

    def h(a, b):
        v = np.sin(a * 127.1 + b * 311.7) * 43758.5453
        return (v - np.floor(v)).astype(np.float32)

    n00, n10 = h(xi, yi), h(xi + 1, yi)
    n01, n11 = h(xi, yi + 1), h(xi + 1, yi + 1)
    a = n00 * (1 - fx) + n10 * fx
    b = n01 * (1 - fx) + n11 * fx
    return (a * (1 - fy) + b * fy) - 0.5


def _mottle(lat, lon):
    """三倍频噪声：远看是大陆色差，近看是纸纹。"""
    return (_vnoise(lat, lon, 1.6, 3.1) * 0.55
            + _vnoise(lat, lon, 7.0, 11.7) * 0.26
            + _vnoise(lat, lon, 26.0, 23.9) * 0.15)


def render_globe(cov, lat0, lon0, zoom, size=BASE * SS, rings=None):
    """返回 float32 RGB 图（size x size）与几何量。

    zoom >= 3 时改用视野窗口矢量重栅格化，避免全球掩膜精度不足。"""
    cx = cy = (size - 1) / 2.0
    radius = R0 * zoom / BASE * size
    g = (np.arange(size, dtype=np.float32) + 0.5 - cx) / radius
    nx = g[None, :].repeat(size, axis=0)
    ny = -g[:, None].repeat(size, axis=1)
    lat, lon, inside = screen_to_latlon(nx, ny, lat0, lon0)

    if zoom >= 3.0 and rings is not None:
        hs = math.degrees(math.asin(min(1.0, 1.0 / zoom))) * 1.42
        arr, la_hi, la_lo, lo_lo, lo_hi = build_local_cov(rings, lat0, lon0, hs)
        cov_s = sample_win(arr, la_hi, la_lo, lo_lo, lo_hi, lat, lon)
    else:
        cov_s = sample_win(cov, 90.0, -90.0, -180.0, 180.0, lat, lon, wrap=True)
    nz = np.sqrt(np.maximum(0.0, 1.0 - np.minimum(nx * nx + ny * ny, 1.0)))

    lam = np.clip(nx * LIGHT[0] + ny * LIGHT[1] + nz * LIGHT[2], 0, 1)
    lam = np.clip(0.16 + 0.84 * lam, 0, 1)          # 补环境光，背面不死黑
    lvl = np.clip((lam * 31).astype(np.int32), 0, 31)
    sea = SEA_LUT[lvl]
    land = LAND_LUT[lvl]

    # 陆地斑驳：低频 + 高频叠加，幅度随地形变化
    mot = _mottle(lat, lon)
    land = np.clip(land * (1.0 + mot[..., None] * 0.16), 0, 255)
    inland = np.clip((cov_s - _box_blur(cov_s, 12)) * 1.8, 0, 1)
    land = np.clip(land * (1.0 - inland[..., None] * 0.10), 0, 255)

    # 近岸浅海带：模糊覆盖度与原始覆盖度之差
    shelf = np.clip((_box_blur(cov_s, 10) - cov_s) * 2.2, 0, 1)
    sea = np.clip(sea + shelf[..., None] * np.array([26, 34, 30], np.float32),
                  0, 255)

    rgb = sea * (1 - cov_s[..., None]) + land * cov_s[..., None]

    # 海岸线：用覆盖度梯度描一条深色细线
    gy, gx = np.gradient(_box_blur(cov_s, 1))
    edge = np.clip(np.sqrt(gx * gx + gy * gy) * 9.0, 0, 1)[..., None]
    rgb = rgb * (1 - edge * 0.9) + COAST * (edge * 0.9)

    # 球缘暗角 + 柔和光泽
    r2 = np.minimum(nx * nx + ny * ny, 1.0)
    vign = (0.34 + 0.66 * np.power(1.0 - r2, 0.30))[..., None]
    rgb *= vign
    spec = np.power(np.clip(nx * LIGHT[0] + ny * LIGHT[1] + nz * LIGHT[2], 0, 1),
                    11.0)[..., None] * 22.0
    rgb += spec

    # 经纬网（数值绘制，近球缘自动变密；随缩放自适应间距）
    span = 2.0 * math.degrees(math.asin(min(1.0, 1.0 / zoom)))
    step = 15.0 if span > 120 else (10.0 if span > 40 else
                                    (5.0 if span > 12 else
                                     (2.0 if span > 4.5 else 1.0)))
    wdeg = span / 240.0
    dlat = np.abs(np.mod(lat + step / 2, step) - step / 2)
    dlon = np.abs(np.mod(lon + step / 2, step) - step / 2) * np.cos(np.radians(lat))
    a_lat = np.clip(1.0 - dlat / wdeg, 0, 1)
    a_lon = np.clip(1.0 - dlon / wdeg, 0, 1)
    ga = np.maximum(a_lat, a_lon) * 0.15
    ga = np.where(inside, ga, 0)[..., None]
    rgb = rgb * (1 - ga) + GRAT * ga

    rgb = np.where(inside[..., None], rgb, 0.0)
    return np.clip(rgb, 0, 255).astype(np.float32), (cx, cy, radius)


def draw_bezel(img: Image.Image, size: int):
    """固定舷窗式黄铜外圈：永远在屏幕边缘，随缩放不变。"""
    d = ImageDraw.Draw(img, "RGBA")
    k = size / BASE
    r_out = 180 * k
    r_in = BEZEL_IN * k
    steps = 26
    for i in range(steps):
        t = i / (steps - 1)
        r = r_out - (r_out - r_in) * t
        if t < 0.35:
            c = tuple(int(v) for v in (BRASS_D * (1 - t / 0.35)
                                       + BRASS_M * (t / 0.35)))
        else:
            c = tuple(int(v) for v in (BRASS_M * (1 - (t - 0.35) / 0.65)
                                       + BRASS_H * ((t - 0.35) / 0.65)))
        w = max(1, int((r_out - r_in) / steps) + 1)
        d.ellipse([size / 2 - r, size / 2 - r, size / 2 + r, size / 2 + r],
                  outline=c, width=w)
    # 刻度环：每 6 度一短刻度，每 30 度一长刻度
    for deg in range(0, 360, 6):
        a = math.radians(deg - 90)
        long = (deg % 30 == 0)
        r1 = (r_in + 1.2 * k) if long else (r_in + 2.6 * k)
        r2 = r_in + 5.4 * k
        x1 = size / 2 + r1 * math.cos(a)
        y1 = size / 2 + r1 * math.sin(a)
        x2 = size / 2 + r2 * math.cos(a)
        y2 = size / 2 + r2 * math.sin(a)
        d.line([x1, y1, x2, y2],
               fill=tuple(int(v) for v in BRASS_D) + (170 if long else 95,),
               width=max(1, int(1.1 * k)))


def draw_ship(img, px, py, ang_deg, kind, moving, scale, dim=False, ring=False):
    d = ImageDraw.Draw(img, "RGBA")
    c = SHIP_COLOR.get(kind, SHIP_COLOR["other"])
    if dim:
        c = c * 0.45 + np.array([40, 40, 40])
    alpha = 210 if not dim else 130
    s = 7.0 * scale * (1.0 if moving else 0.78)
    if not moving:
        r = 3.1 * scale
        d.ellipse([px - r, py - r, px + r, py + r],
                  outline=tuple(int(v) for v in c) + (alpha,),
                  width=max(2, int(1.6 * scale)))
        return
    a = math.radians(ang_deg)
    tip = (px + s * 1.35 * math.cos(a), py + s * 1.35 * math.sin(a))
    back = (px - s * 0.75 * math.cos(a), py - s * 0.75 * math.sin(a))
    nx_, ny_ = -math.sin(a), math.cos(a)
    w = s * 0.72
    p1 = (back[0] + w * nx_, back[1] + w * ny_)
    p2 = (back[0] - w * nx_, back[1] - w * ny_)
    pts = [tip, p1, p2]
    d.polygon(pts, fill=tuple(int(v) for v in c) + (alpha,),
              outline=tuple(int(v) for v in c * 0.55) + (alpha,))
    if ring:
        rr = s * 2.1
        d.ellipse([px - rr, py - rr, px + rr, py + rr],
                  outline=tuple(int(v) for v in BRASS_H) + (220,),
                  width=max(2, int(1.5 * scale)))


def draw_cluster(img, px, py, n, scale):
    d = ImageDraw.Draw(img, "RGBA")
    _digits = len(str(int(n)))
    r = (4.6 + _digits * 1.05 + min(n, 24) * 0.045) * scale
    d.ellipse([px - r, py - r, px + r, py + r],
              fill=(38, 33, 24, 215), outline=(198, 168, 108, 235),
              width=max(2, int(1.4 * scale)))
    f = ImageFont.truetype(FONT_B, int(7.2 * scale))
    txt = str(n)
    bb = d.textbbox((0, 0), txt, font=f)
    d.text((px - (bb[2] - bb[0]) / 2 - bb[0], py - (bb[3] - bb[1]) / 2 - bb[1]),
           txt, font=f, fill=(232, 214, 172, 255))


def draw_popup(img, size, ship, scale, lat0, lon0, radius, cx, cy):
    """船舶信息浮窗：200x86，自动避开所点的船，且始终落在圆内。"""
    d = ImageDraw.Draw(img, "RGBA")
    w, h = 200 * scale, 86 * scale
    px, py, _ = latlon_to_screen(ship["lat"], ship["lon"], lat0, lon0,
                                 radius, cx, cy)
    above = py > size * 0.45
    y = py - h - 14 * scale if above else py + 14 * scale
    y = min(max(y, 78 * scale), size - h - 34 * scale)
    x = min(max(px - w / 2, 14 * scale), size - w - 14 * scale)
    # 圆内安全：四角必须在半径 176 以内
    for _ in range(24):
        corners = [(x, y), (x + w, y), (x, y + h), (x + w, y + h)]
        worst = max(math.hypot(cx_ - cx, cy_ - cy) for cx_, cy_ in corners)
        if worst <= 176 * scale:
            break
        x = cx - (w / 2) * 0.96
        y = min(y + 3 * scale, size - h - 34 * scale)
    d.rounded_rectangle([x, y, x + w, y + h], radius=8 * scale,
                        fill=tuple(int(v) for v in CARD_BG) + (240,),
                        outline=tuple(int(v) for v in CARD_EDGE) + (255,),
                        width=max(2, int(1.5 * scale)))
    f1 = ImageFont.truetype(FONT_B, int(10.4 * scale))
    f2 = ImageFont.truetype(FONT, int(8.2 * scale))
    c = SHIP_COLOR.get(ship["type"], SHIP_COLOR["other"])
    d.rectangle([x + 9 * scale, y + 10 * scale, x + 12 * scale, y + h - 10 * scale],
                fill=tuple(int(v) for v in c) + (255,))

    name = ship["name"]
    d.text((x + 18 * scale, y + 7 * scale), name, font=f1,
           fill=tuple(int(v) for v in INK) + (255,))
    kind_cn = {"tanker": "油轮", "fishing": "渔船",
               "cargo": "货船", "other": "其他"}[ship["type"]]
    line2 = f"{kind_cn} · MMSI {ship['mmsi']}"
    d.text((x + 18 * scale, y + 22 * scale), line2, font=f2,
           fill=(178, 164, 138, 255))
    sog = ship["sog"]
    cog = ship["cog"]
    line3 = ("锚泊 / 静止" if sog < 0.5 else f"{sog:.1f} 节 · 航向 {cog:03.0f}°")
    d.text((x + 18 * scale, y + 36 * scale), line3, font=f2,
           fill=(212, 198, 168, 255))
    line4 = f"{abs(ship['lat']):.2f}°{'N' if ship['lat'] >= 0 else 'S'}  " \
            f"{abs(ship['lon']):.2f}°{'E' if ship['lon'] >= 0 else 'W'}"
    d.text((x + 18 * scale, y + 50 * scale), line4, font=f2,
           fill=(178, 164, 138, 255))
    _age = ship.get("age")
    _at = ("刚刚" if _age is None or _age < 60 else
           (f"{_age // 60} 分钟前" if _age < 3600 else f"{_age // 3600} 小时前"))
    d.text((x + 18 * scale, y + 64 * scale), f"船视宝 VOC · {_at}",
           font=f2, fill=(140, 128, 104, 255))


def draw_status(img, size, scale, text, warn=False):
    d = ImageDraw.Draw(img, "RGBA")
    f = ImageFont.truetype(FONT, int(8.2 * scale))
    bb = d.textbbox((0, 0), text, font=f)
    tw = bb[2] - bb[0]
    y = size - 36 * scale
    d.rounded_rectangle([size / 2 - tw / 2 - 9 * scale, y - 2 * scale,
                         size / 2 + tw / 2 + 9 * scale, y + 12 * scale],
                        radius=7 * scale, fill=(16, 20, 18, 190))
    d.text((size / 2 - tw / 2, y), text, font=f,
           fill=(214, 176, 96, 245) if warn else (170, 198, 178, 240))


def draw_hint(img, size, scale, text):
    d = ImageDraw.Draw(img, "RGBA")
    f = ImageFont.truetype(FONT, int(7.4 * scale))
    bb = d.textbbox((0, 0), text, font=f)
    tw = bb[2] - bb[0]
    y = size - 52 * scale
    d.text((size / 2 - tw / 2, y), text, font=f,
           fill=(196, 174, 128, 165))


# ------------------------------------------------------------------ 场景数据
HORMUZ = dict(lat0=26.6, lon0=56.5)

HORMUZ_SHIPS = [
    dict(name="MAERSK HORIZON", mmsi="636019825", type="tanker",
         lat=25.92, lon=57.08, sog=12.4, cog=318),
    dict(name="SEA JEWEL", mmsi="538005123", type="tanker",
         lat=26.31, lon=56.79, sog=11.2, cog=312),
    dict(name="AL DAFNA", mmsi="447112300", type="tanker",
         lat=26.62, lon=56.44, sog=0.0, cog=0),
    dict(name="GULF STAR", mmsi="356987000", type="tanker",
         lat=26.94, lon=56.16, sog=9.8, cog=295),
    dict(name="BANDAR 7", mmsi="422077100", type="fishing",
         lat=25.38, lon=56.92, sog=3.2, cog=45),
    dict(name="AL RAHMA", mmsi="422088400", type="fishing",
         lat=25.71, lon=57.36, sog=2.1, cog=190),
    dict(name="MUSANDAM", mmsi="422133900", type="fishing",
         lat=26.19, lon=56.35, sog=0.0, cog=0),
    dict(name="OCEAN PRIDE", mmsi="477336200", type="cargo",
         lat=25.21, lon=57.61, sog=14.0, cog=330),
    dict(name="HORMUZ 12", mmsi="470991200", type="tanker",
         lat=27.02, lon=56.51, sog=0.0, cog=0),
    dict(name="SOHAR EXPRESS", mmsi="472001900", type="cargo",
         lat=24.93, lon=57.22, sog=13.0, cog=300),
    dict(name="QESHM TRADER", mmsi="422190700", type="other",
         lat=26.75, lon=56.05, sog=6.4, cog=110),
    dict(name="FUJAIRAH 3", mmsi="470558000", type="tanker",
         lat=25.12, lon=56.36, sog=0.0, cog=0),
]

# ---- 真实船位（由 tools/fetch_preview_data.js 从本地中继导出）----------------
REAL_JSON = os.path.join(ROOT, "docs", "preview", "ships_hormuz.json")


def load_real_ships(limit=420):
    """读中继导出的真实船位；没有就返回 None 走内置样本。"""
    if not os.path.isfile(REAL_JSON):
        return None
    try:
        j = json.load(open(REAL_JSON, encoding="utf-8"))
    except Exception:
        return None
    ships = []
    for s in j.get("ships", []):
        t = s.get("type")
        if t not in ("tanker", "fishing", "cargo", "passenger", "other"):
            t = "other"
        ships.append(dict(
            name=s.get("nameCn") or s.get("name") or str(s.get("mmsi")),
            mmsi=str(s.get("mmsi")), type=t,
            lat=float(s["lat"]), lon=float(s["lon"]),
            sog=float(s.get("sog") or 0), cog=float(s.get("cog") or 0),
            age=s.get("age"),
        ))
    # 优先保留：油轮 > 渔船 > 航行中 > 其他，避免 900 多艘把画面糊住
    def rank(x):
        w = {"tanker": 0, "fishing": 1, "cargo": 2, "passenger": 3}.get(x["type"], 4)
        return (w, 0 if x["sog"] >= 0.5 else 1, x["age"] if x["age"] is not None else 9999)

    ships.sort(key=rank)
    return ships[:limit]


def ships_hormuz():
    real = load_real_ships()
    return real if real else HORMUZ_SHIPS



GLOBAL_JSON = os.path.join(ROOT, "docs", "preview", "ships_global.json")


def _load_global_real():
    """读中继 /all 导出的全球分布样本（25661 艘：油轮3393 渔船8541）。"""
    if not os.path.isfile(GLOBAL_JSON):
        return None
    try:
        j = json.load(open(GLOBAL_JSON, encoding="utf-8"))
    except Exception:
        return None
    out = []
    for s in j.get("ships", []):
        t = s.get("type")
        if t not in ("tanker", "fishing", "cargo", "passenger", "other"):
            t = "other"
        out.append(dict(name=s.get("nameCn") or s.get("name") or str(s.get("mmsi")),
                        mmsi=str(s.get("mmsi")), type=t,
                        lat=float(s["lat"]), lon=float(s["lon"]),
                        sog=float(s.get("sog") or 0), cog=float(s.get("cog") or 0),
                        age=s.get("age")))
    return out or None


def global_ships(n=260):
    real = _load_global_real()
    if real:
        return real
    """沿主要航线撒点，仅用于全球档构图预览（生产环境用真实中继数据）。"""
    lanes = [
        ([(30.0, 32.5), (31.5, 32.3), (33.0, 28.0), (35.5, 22.0),
          (40.0, 16.0), (43.5, 12.5), (48.0, 12.6), (52.0, 14.5),
          (56.0, 18.0), (60.0, 22.0), (66.0, 24.0), (72.0, 19.0),
          (78.0, 12.0), (82.0, 7.0), (88.0, 6.0), (95.0, 5.5),
          (100.0, 2.5), (104.0, 1.3), (108.0, 3.0), (112.0, 8.0),
          (118.0, 15.0), (122.0, 24.0), (126.0, 30.0), (130.0, 33.0)], 120),
        ([(5.0, 50.0), (-5.0, 49.5), (-9.5, 43.0), (-5.5, 36.0),
          (5.0, 37.5), (12.0, 38.0), (18.0, 38.5), (24.0, 36.0),
          (29.0, 33.0), (32.5, 31.4)], 55),
        ([(-74.0, 40.5), (-66.0, 43.0), (-52.0, 47.0), (-38.0, 49.5),
          (-10.0, 50.0)], 40),
        ([(100.0, 13.5), (106.0, 10.0), (110.0, 3.0), (114.0, -3.0),
          (118.0, -6.0), (112.0, -8.0), (105.0, -6.0)], 45),
    ]
    rng = np.random.default_rng(7771)
    out = []
    kinds = ["tanker", "cargo", "fishing", "other"]
    weights = [0.42, 0.33, 0.13, 0.12]
    for pts, cnt in lanes:
        for _ in range(cnt):
            i = rng.integers(0, len(pts) - 1)
            t = rng.random()
            lat = pts[i][0] + (pts[i + 1][0] - pts[i][0]) * t
            lon = pts[i][1] + (pts[i + 1][1] - pts[i][1]) * t
            lat += rng.normal(0, 0.55)
            lon += rng.normal(0, 0.55)
            k = rng.choice(kinds, p=weights)
            sog = 0.0 if rng.random() < 0.28 else float(rng.uniform(7, 17))
            out.append(dict(name="—", mmsi="—", type=str(k), lat=float(lat),
                            lon=float(lon), sog=round(sog, 1),
                            cog=float(rng.uniform(0, 359))))
    return out


# ------------------------------------------------------------------ 场景
ZOOM_SPANS = [180.0, 50.0, 14.0, 3.5]      # L1..L4 屏幕可见跨度（度）


def zoom_for(span):
    return 1.0 / math.sin(math.radians(span / 2.0))


def _pick_target(ships):
    """挑一艘有真实船名、离视野中心近、且在航行中的油轮做浮窗演示。"""
    cand = [x for x in ships
            if x["type"] == "tanker" and x["name"] and not str(x["name"]).isdigit()]
    if not cand:
        cand = [x for x in ships if x["name"] and not str(x["name"]).isdigit()]
    if not cand:
        return ships[0] if ships else None

    def d(x):
        moving = 0 if x["sog"] >= 0.5 else 1
        return (moving,
                (x["lat"] - HORMUZ["lat0"]) ** 2 + (x["lon"] - HORMUZ["lon0"]) ** 2)
    return min(cand, key=d)


def scene(name, cov, rings, outdir):
    size = BASE * SS
    s = SS
    if name == "global":
        lat0, lon0, span = 22.0, 30.0, ZOOM_SPANS[0]
        ships, popup = global_ships(), None
        status = None
        hint = "双击放大 · 拖动转动 · 点船看详情"
    elif name == "hormuz":
        lat0, lon0, span = HORMUZ["lat0"], HORMUZ["lon0"], ZOOM_SPANS[0]
        ships, popup = ships_hormuz(), None
        status = None
        hint = "霍尔木兹海峡 · 双击放大"
    elif name == "hormuz_l2":
        # 50° 视野超出单次可查范围，用全球池（热点轮播积累）里的船，才能看到阿拉伯海全貌
        lat0, lon0, span = HORMUZ["lat0"], HORMUZ["lon0"], ZOOM_SPANS[1]
        ships, popup = (global_ships() or ships_hormuz()), None
        status = None
        hint = None
    elif name == "hormuz_l3":
        lat0, lon0, span = HORMUZ["lat0"], HORMUZ["lon0"], ZOOM_SPANS[2]
        ships, popup = ships_hormuz(), None
        status = None
        hint = None
    elif name == "popup":
        ships = ships_hormuz()
        _tgt = _pick_target(ships) or dict(lat=26.35, lon=56.80, name=None)
        lat0, lon0, span = _tgt["lat"], _tgt["lon"], ZOOM_SPANS[3]
        popup = _tgt.get("name")
        status = None
        hint = None
    elif name == "empty":
        lat0, lon0, span = 18.0, 62.0, ZOOM_SPANS[1]
        ships, popup = [], None
        status = "覆盖缺失 · 阿拉伯海无接收站 · 数据降级"
        hint = None
    else:
        raise SystemExit(f"未知场景 {name}")

    zoom = zoom_for(span)
    rgb, (cx, cy, radius) = render_globe(cov, lat0, lon0, zoom, size, rings)
    img = Image.fromarray(rgb.astype(np.uint8), "RGB")
    draw_bezel(img, size)

    pts = []
    for sh in ships:
        px, py, z = latlon_to_screen(sh["lat"], sh["lon"], lat0, lon0,
                                     radius, cx, cy)
        if z <= 0.03:
            continue
        if not (0 <= px < size and 0 <= py < size):
            continue
        ang = bearing_to_screen_deg(sh["lat"], sh["lon"], sh["cog"],
                                    lat0, lon0, radius, cx, cy)
        pts.append((sh, px, py, ang))

    icon_s = s * (0.74 if span > 120 else (0.82 if span > 30 else 0.92))
    # 间距按「视野内船数」自适应：目标屏幕上 <=~140 个可分辨标记。
    # 真实数据比模拟样本密一个数量级（霍尔木兹 14 度视野 420 艘），固定阈值会糊成一片。
    _target = 150 if span < 8 else 140
    _R = 168.0
    min_sep = max(6.0, math.sqrt(math.pi * _R * _R / max(len(pts), 1)) * 1.02) * s
    pts.sort(key=lambda t: (0 if (popup and t[0]["name"] == popup) else 1,
                            0 if t[0]["sog"] >= 0.5 else 1))
    placed = []

    def free(x, y, sep):
        return all((it["px"] - x) ** 2 + (it["py"] - y) ** 2 >= sep ** 2
                   for it in placed)

    for sh, px, py, ang in pts:
        merged = False
        if span >= 30:                        # 大范围：合并成簇徽章
            for it in placed:
                if (it["px"] - px) ** 2 + (it["py"] - py) ** 2 < min_sep ** 2:
                    it["n"] += 1
                    merged = True
                    break
            if not merged:
                placed.append(dict(px=px, py=py, n=1, sh=sh, ang=ang,
                                   ox=None, oy=None))
            continue
        if free(px, py, min_sep):
            placed.append(dict(px=px, py=py, n=1, sh=sh, ang=ang,
                               ox=None, oy=None))
            continue
        spot = None
        for ring, cnt in ((8.0, 6), (14.0, 8), (20.0, 12)):
            for k in range(cnt):
                a = 2 * math.pi * k / cnt + ring * 0.7
                x = px + ring * s * math.cos(a)
                y = py + ring * s * math.sin(a)
                if free(x, y, min_sep * 0.94):
                    spot = (x, y)
                    break
            if spot:
                break
        if spot:
            placed.append(dict(px=spot[0], py=spot[1], n=1, sh=sh, ang=ang,
                               ox=px, oy=py))
        else:
            for it in placed:
                if (it["px"] - px) ** 2 + (it["py"] - py) ** 2 < (min_sep * 1.6) ** 2:
                    it["n"] += 1
                    merged = True
                    break
            if not merged:
                placed.append(dict(px=px, py=py, n=1, sh=sh, ang=ang,
                                   ox=None, oy=None))

    # 圆内钳制：标记不越出舷窗；底部留出状态栏空间，避免徽章压住文字
    _lim = (150.0 if span > 120 else 163.0) * s
    _bottom = size - 34.0 * s
    for it in placed:
        dx, dy = it["px"] - cx, it["py"] - cy
        rr = math.hypot(dx, dy)
        if rr > _lim:
            it["ox"], it["oy"] = it["ox"] or it["px"], it["oy"] or it["py"]
            it["px"] = cx + dx / rr * _lim
            it["py"] = cy + dy / rr * _lim
        if it["py"] > _bottom:
            it["oy"] = it["oy"] or it["py"]
            it["py"] = _bottom

    if span >= 6 and len(placed) > 1:        # 簇徽章之间再做一轮合并（近景也会挤）
        placed.sort(key=lambda d: -d["n"])
        merged_pts = []
        for it in placed:
            hit = None
            for k in merged_pts:
                dx = k["px"] - it["px"]
                dy = k["py"] - it["py"]
                # 全球档徽章本身小，间距收紧才能体现出航道分布
                rr = (11.0 if span > 120 else 16.5) * s
                if dx * dx + dy * dy < rr * rr:
                    hit = k
                    break
            if hit is None:
                merged_pts.append(it)
            else:
                hit["n"] += it["n"]
                w1, w2 = hit["n"] - it["n"], it["n"]
                hit["px"] = (hit["px"] * w1 + it["px"] * w2) / max(w1 + w2, 1)
                hit["py"] = (hit["py"] * w1 + it["py"] * w2) / max(w1 + w2, 1)
        placed = merged_pts

    dgl = ImageDraw.Draw(img, "RGBA")
    for it in placed:
        if it["ox"] is not None:
            dgl.line([it["ox"], it["oy"], it["px"], it["py"]],
                     fill=(214, 190, 136, 90), width=max(1, int(0.9 * s)))
            rr = 1.2 * s
            dgl.ellipse([it["ox"] - rr, it["oy"] - rr,
                         it["ox"] + rr, it["oy"] + rr],
                        fill=(214, 190, 136, 165))
    for it in placed:
        if it["n"] > 1:
            draw_cluster(img, it["px"], it["py"], it["n"], s)

    for it in placed:
        if it["n"] > 1:
            continue
        sh = it["sh"]
        sel = bool(popup and sh["name"] == popup)
        if sel:
            continue
        draw_ship(img, it["px"], it["py"], it["ang"], sh["type"],
                  sh["sog"] >= 0.5, icon_s)
    for it in placed:                         # 选中船最后画，压在最上层
        if it["n"] == 1 and popup and it["sh"]["name"] == popup:
            draw_ship(img, it["px"], it["py"], it["ang"], it["sh"]["type"],
                      it["sh"]["sog"] >= 0.5, icon_s, ring=True)

    if popup:
        target = next(x for x in ships if x["name"] == popup)
        draw_popup(img, size, target, s, lat0, lon0, radius, cx, cy)

    if status is None:
        ages = [x.get("age") for x in ships if isinstance(x.get("age"), (int, float))]
        a = min(ages) if ages else None
        at = ("刚刚" if a is None or a < 60 else
              (f"{int(a) // 60} 分钟前" if a < 3600 else f"{int(a) // 3600} 小时前"))
        if name == "global":
            status = f"船视宝 VOC · 全球 {len(ships)} 艘 · 最新 {at}"
        else:
            # 只算真正落在视野内的（ships 可能是全球池候选）
            status = f"船视宝 VOC · 视野 {len(pts)} 艘 · 最新 {at}"
    draw_status(img, size, s, status, warn=(name == "empty"))
    if hint:
        draw_hint(img, size, s, hint)

    out_hi = os.path.join(outdir, f"globe_{name}_1080.png")
    os.makedirs(outdir, exist_ok=True)
    img.save(out_hi)
    img.resize((BASE, BASE), Image.LANCZOS).save(
        os.path.join(outdir, f"globe_{name}_360.png"))
    print(f"  -> {os.path.relpath(out_hi, ROOT)}  "
          f"(跨度={span:.0f}° zoom={zoom:.1f} 船={len(pts)} "
          f"标记={len(placed)} 半径={radius / s:.0f}px)")


def main(argv=None):
    ap = argparse.ArgumentParser()
    ap.add_argument("--scene", default=None)
    ap.add_argument("--out", default=OUTDIR)
    args = ap.parse_args(argv)
    cov, rings = load_coverage()
    names = [args.scene] if args.scene else \
        ["global", "hormuz_l2", "hormuz_l3", "popup", "empty"]
    print("渲染定稿图：")
    for n in names:
        scene(n, cov, rings, args.out)
    return 0


if __name__ == "__main__":
    sys.exit(main())
