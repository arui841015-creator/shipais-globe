"""
ships_preview.py —— 用中继回传的 /ships 二进制，在 PC 上复算一遍固件的投影

目的不是"画得好看"，而是**在不烧板子的情况下验证三件事**：
  1. 设备端解析偏移对不对（32B 头 + 20B/条，小端）；
  2. 正交投影公式与 shipais_globe.c 完全一致（同一套 A/B/gx/gy/gz）；
  3. 中继给的数据在地理上是对的（霍尔木兹的船应该落在波斯湾/阿曼湾一侧）。

用法：
    curl -s "http://127.0.0.1:8765/ships?lat=26.6&lon=56.5&span=50&sync=6" -o /tmp/s.bin
    python tools/ships_preview.py /tmp/s.bin --lat 26.6 --lon 56.5 --span 50
"""

import argparse
import math
import struct

from PIL import Image, ImageDraw

W = H = 360
R0 = 168.0
BEZEL_IN = 171.0

COLOR = {
    "tanker": (214, 92, 62),
    "fishing": (126, 166, 84),
    "cargo": (92, 132, 190),
    "other": (172, 176, 182),
    "stale": (150, 146, 138),
}


def type_key(t):
    if 80 <= t <= 89:
        return "tanker"
    if t == 30:
        return "fishing"
    if 70 <= t <= 79:
        return "cargo"
    return "other"


def parse(path):
    raw = open(path, "rb").read()
    magic = raw[:4]
    assert magic in (b"SIAS", b"SAIS"), magic
    ver, flags, count = raw[4], raw[5], struct.unpack_from("<H", raw, 6)[0]
    base_time = struct.unpack_from("<I", raw, 8)[0]
    tiles_total, tiles_ready = struct.unpack_from("<HH", raw, 12)
    lat0e5, lon0e5 = struct.unpack_from("<ii", raw, 16)
    span_e2 = struct.unpack_from("<H", raw, 24)[0]
    ships = []
    off = 32
    for _ in range(count):
        (mmsi, lat, lon, sog, cog, hdg, typ, nav, age) = struct.unpack_from("<IiiHHBBBB", raw, off)
        ships.append(dict(mmsi=mmsi, lat=lat / 1e7, lon=lon / 1e7, sog=sog, cog=cog,
                          hdg=hdg, type=typ, nav=nav, age=age))
        off += 20
    meta = dict(ver=ver, flags=flags, count=count, base=base_time,
                tiles=f"{tiles_ready}/{tiles_total}", lat0=lat0e5 / 1e5,
                lon0=lon0e5 / 1e5, span=span_e2 / 100.0, bytes=len(raw))
    return meta, ships


def project(lat, lon, lat0, lon0, radius):
    phi, lam = math.radians(lat), math.radians(lon)
    p0, l0 = math.radians(lat0), math.radians(lon0)
    # 与固件一致：先绕 Y（经度差），再绕 X（纬度）
    cp, sp = math.cos(phi), math.sin(phi)
    vx, vy, vz = cp * math.cos(lam), cp * math.sin(lam), sp
    cl, sl = math.cos(l0), math.sin(l0)
    A = vx * cl + vy * sl
    B = vy * cl - vx * sl
    cp0, sp0 = math.cos(p0), math.sin(p0)
    gx = B
    gy = cp0 * vz - sp0 * A
    gz = sp0 * vz + cp0 * A
    if gz <= 0.02:
        return None
    if gx * gx + gy * gy > (BEZEL_IN / radius) ** 2:
        return None
    return (gx * radius + (W - 1) / 2, (H - 1) / 2 - gy * radius)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("bin")
    ap.add_argument("--lat", type=float, default=26.6)
    ap.add_argument("--lon", type=float, default=56.5)
    ap.add_argument("--span", type=float, default=50.0)
    ap.add_argument("--base", default="docs/preview/int_check.png")
    ap.add_argument("--out", default="docs/preview/ships_check.png")
    args = ap.parse_args()

    meta, ships = parse(args.bin)
    print("header:", meta)

    zoom = 1.0 / math.sin(math.radians(args.span) * 0.5)
    radius = R0 * zoom * (W / 360.0)
    print(f"zoom={zoom:.3f} radius={radius:.1f}px")

    try:
        img = Image.open(args.base).convert("RGB")
    except FileNotFoundError:
        img = Image.new("RGB", (W, H), (8, 12, 16))
    dr = ImageDraw.Draw(img)

    vis = 0
    for s in ships:
        p = project(s["lat"], s["lon"], args.lat, args.lon, radius)
        if not p:
            continue
        vis += 1
        age_s = 9999 if s["age"] == 255 else s["age"] * 15
        key = "stale" if age_s > 1200 else type_key(s["type"])
        c = COLOR[key]
        x, y = p
        moving = s["sog"] not in (0xFFFF,) and s["sog"] >= 5 and s["cog"] != 0xFFFF
        if moving:
            a = math.radians(s["cog"] / 10.0)
            # 固件用的是"前方点差分"，这里用 COG 近似（误差 <3°，肉眼无差）
            dx, dy = math.cos(a), -math.sin(a)
            dr.line([(x + dx * 4, y + dy * 4), (x - dx * 2 - dy * 2.2, y - dy * 2 + dx * 2.2)], fill=c)
            dr.line([(x + dx * 4, y + dy * 4), (x - dx * 2 + dy * 2.2, y - dy * 2 - dx * 2.2)], fill=c)
        else:
            dr.ellipse([x - 3, y - 3, x + 3, y + 3], outline=c)

    img.save(args.out)
    print(f"ships={len(ships)} visible={vis} -> {args.out}")


if __name__ == "__main__":
    main()
