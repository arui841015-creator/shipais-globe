#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""构建期地理素材生成器：Natural Earth GeoJSON -> 设备端二进制。

产出（默认写入 main/assets/）：
  geo_mask.bin   1bpp 等距圆柱投影陆地掩膜（MSB 先行，行优先）
  coast.bin      海岸线折线（zigzag varint 增量编码）
  noise.bin      64x64 可平铺 8bpp 噪声（给陆地加纸纹）
  ASSETS.json    尺寸与 sha256 清单

用法：
  python tools/gen_geo_assets.py                 # 生成
  python tools/gen_geo_assets.py --check         # 只校验清单
  python tools/gen_geo_assets.py --preview-dir   # 额外导出调试 PNG

输入数据许可：Natural Earth（公有领域）。
"""

from __future__ import annotations

import argparse
import hashlib
import json
import os
import struct
import sys

try:
    import numpy as np
    from PIL import Image, ImageDraw
except ImportError:  # pragma: no cover
    sys.exit("需要 numpy 与 Pillow：python -m pip install numpy pillow")

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
DEFAULT_SRC = os.path.join(ROOT, "assets_src", "ne_50m_land.geojson")
DEFAULT_OUT = os.path.join(ROOT, "main", "assets")

MASK_W, MASK_H = 2048, 1024          # 0.176 deg/px
COAST_SCALE = 200.0                  # 增量单位 = 0.005 deg
NOISE_SIZE = 64


# ---------------------------------------------------------------- 几何工具

def load_rings(path: str):
    """返回 [[(lon,lat),...], ...]，只保留外环（湖/内环忽略，掩膜够用）。"""
    with open(path, "r", encoding="utf-8") as f:
        gj = json.load(f)
    rings = []
    for feat in gj["features"]:
        g = feat.get("geometry") or {}
        if not g:
            continue
        if g["type"] == "Polygon":
            polys = [g["coordinates"]]
        elif g["type"] == "MultiPolygon":
            polys = g["coordinates"]
        else:
            continue
        for poly in polys:
            if not poly:
                continue
            ring = [(float(x), float(y)) for x, y, *_ in poly[0]]
            if len(ring) >= 3:
                rings.append(ring)
    return rings


def ring_to_px(ring, w: int, h: int, dx: float = 0.0):
    """等距圆柱投影到像素坐标；dx 用于跨 180 度经线平移复制。"""
    return [((lon + dx + 180.0) / 360.0 * w, (90.0 - lat) / 180.0 * h)
            for lon, lat in ring]


def rasterize(rings, w: int, h: int, ss: int = 2) -> np.ndarray:
    """画陆地覆盖度（0..1）。先 ss 倍超采样再盒降采样，得到抗锯齿边缘。"""
    W, H = w * ss, h * ss
    img = Image.new("L", (W, H), 0)
    d = ImageDraw.Draw(img)
    for ring in rings:
        for dx in (-360.0, 0.0, 360.0):
            pts = ring_to_px(ring, W, H, dx)
            if not pts:
                continue
            d.polygon(pts, fill=255)
    a = np.asarray(img, dtype=np.uint8)
    a = a.reshape(h, ss, w, ss).astype(np.float32)
    return a.mean(axis=(1, 3)) / 255.0


# ---------------------------------------------------------------- 编码器

def encode_mask(cov: np.ndarray, thr: float = 0.5) -> bytes:
    bits = (cov >= thr).astype(np.uint8)
    packed = np.packbits(bits, axis=1)          # 行内按 MSB 先行
    return packed.tobytes()


def _zigzag(v: int) -> int:
    return (v << 1) ^ (v >> 31)


def _varint(v: int, out: bytearray):
    v &= 0xFFFFFFFF
    while True:
        b = v & 0x7F
        v >>= 7
        if v:
            out.append(b | 0x80)
        else:
            out.append(b)
            return


def encode_coast(rings) -> bytes:
    """COD1 格式：magic + u16 nring + [u16 npts + varint(dx,dy)...]
    坐标为 0.005 度单位相对上一顶点的增量（首点相对原点）。"""
    out = bytearray(b"COD1")
    keep = []
    for ring in rings:
        if len(ring) < 6:
            continue
        # 去掉连续重复点
        ded = [ring[0]]
        for p in ring[1:]:
            if abs(p[0] - ded[-1][0]) > 1e-6 or abs(p[1] - ded[-1][1]) > 1e-6:
                ded.append(p)
        if len(ded) >= 6:
            keep.append(ded)
    out += struct.pack("<H", len(keep))
    for ring in keep:
        out += struct.pack("<H", len(ring))
        pl = int(round(ring[0][0] * COAST_SCALE))
        pb = int(round(ring[0][1] * COAST_SCALE))
        _varint(pl, out)
        _varint(pb, out)
        for i in range(1, len(ring)):
            dl = int(round(ring[i][0] * COAST_SCALE)) - pl
            db = int(round(ring[i][1] * COAST_SCALE)) - pb
            _varint(_zigzag(dl), out)
            _varint(_zigzag(db), out)
            pl += dl
            pb += db
    return bytes(out)


def encode_noise(size: int = NOISE_SIZE, seed: int = 0x5A17) -> bytes:
    """可平铺 value noise：频域生成保证左右上下接缝一致。"""
    rng = np.random.default_rng(seed)
    acc = np.zeros((size, size), np.float32)
    for octave, amp in ((4, 1.0), (8, 0.5), (16, 0.28)):
        g = rng.random((octave, octave)).astype(np.float32)
        # 双线性放大 + 环绕，保证平铺
        xs = np.linspace(0, octave, size, endpoint=False)
        x0 = np.floor(xs).astype(int) % octave
        x1 = (x0 + 1) % octave
        fx = (xs - np.floor(xs))[:, None]
        fy = (xs - np.floor(xs))[None, :]
        top = g[x0][:, x0] * (1 - fx) * (1 - fy) + g[x0][:, x1] * fx * (1 - fy)
        bot = g[x1][:, x0] * (1 - fx) * fy + g[x1][:, x1] * fx * fy
        acc += (top + bot) * amp
    acc -= acc.min()
    acc /= max(acc.max(), 1e-6)
    return (acc * 255).astype(np.uint8).tobytes()


# ---------------------------------------------------------------- 主流程

def sha256(path: str) -> str:
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for blk in iter(lambda: f.read(1 << 20), b""):
            h.update(blk)
    return h.hexdigest()


def cmd_generate(args):
    os.makedirs(args.out, exist_ok=True)
    print(f"[1/4] 读取 {os.path.relpath(args.src, ROOT)}")
    rings = load_rings(args.src)
    lon_all = [p[0] for r in rings for p in r]
    lat_all = [p[1] for r in rings for p in r]
    print(f"      {len(rings)} 个环 / {sum(len(r) for r in rings)} 个点"
          f" / lon {min(lon_all):.1f}..{max(lon_all):.1f}"
          f" lat {min(lat_all):.1f}..{max(lat_all):.1f}")

    print(f"[2/4] 光栅化掩膜 {args.mask_w}x{args.mask_h} (1bpp)")
    cov = rasterize(rings, args.mask_w, args.mask_h, ss=2)
    mask = encode_mask(cov)
    assert len(mask) == args.mask_w // 8 * args.mask_h, "掩膜位宽不符"
    p_mask = os.path.join(args.out, "geo_mask.bin")
    with open(p_mask, "wb") as f:
        f.write(mask)
    print(f"      陆地占比 {cov.mean() * 100:.1f}%  体积 {len(mask):,} B")

    print("[3/4] 编码海岸线 (COD1 varint)")
    coast = encode_coast(rings)
    p_coast = os.path.join(args.out, "coast.bin")
    with open(p_coast, "wb") as f:
        f.write(coast)
    print(f"      体积 {len(coast):,} B ({len(coast) / 1024:.1f} KB)")

    print("[4/4] 生成噪声纹理与清单")
    noise = encode_noise()
    p_noise = os.path.join(args.out, "noise.bin")
    with open(p_noise, "wb") as f:
        f.write(noise)

    manifest = {
        "generator": "tools/gen_geo_assets.py",
        "source": os.path.basename(args.src),
        "license": "Natural Earth (public domain)",
        "mask": {"file": "geo_mask.bin", "w": args.mask_w, "h": args.mask_h,
                 "bpp": 1, "order": "msb-first,row-major", "bytes": len(mask),
                 "sha256": sha256(p_mask)},
        "coast": {"file": "coast.bin", "format": "COD1", "scale": COAST_SCALE,
                  "bytes": len(coast), "sha256": sha256(p_coast)},
        "noise": {"file": "noise.bin", "size": NOISE_SIZE, "bpp": 8,
                  "bytes": len(noise), "sha256": sha256(p_noise)},
        "total_bytes": len(mask) + len(coast) + len(noise),
    }
    p_man = os.path.join(args.out, "ASSETS.json")
    with open(p_man, "w", encoding="utf-8") as f:
        json.dump(manifest, f, ensure_ascii=False, indent=2)
        f.write("\n")
    print(f"      总计 {manifest['total_bytes']:,} B "
          f"({manifest['total_bytes'] / 1024:.0f} KB)")

    if args.preview_dir:
        os.makedirs(args.preview_dir, exist_ok=True)
        eq = Image.fromarray(((1 - cov) * 255).astype(np.uint8), "L").convert("RGB")
        p = os.path.join(args.preview_dir, "equirect_landmask.png")
        eq.save(p)
        print(f"      调试图 {os.path.relpath(p, ROOT)}")
    return 0


def cmd_check(args):
    p_man = os.path.join(args.out, "ASSETS.json")
    if not os.path.isfile(p_man):
        print("FAIL 缺少 ASSETS.json，先不校验")
        return 1
    man = json.load(open(p_man, encoding="utf-8"))
    ok = True
    for key in ("mask", "coast", "noise"):
        ent = man.get(key) or {}
        p = os.path.join(args.out, ent.get("file", ""))
        if not os.path.isfile(p):
            print(f"FAIL {ent.get('file')} 不存在")
            ok = False
            continue
        got, want = sha256(p), ent.get("sha256")
        size_ok = os.path.getsize(p) == ent.get("bytes")
        if got != want or not size_ok:
            print(f"FAIL {ent['file']} sha256/size 不匹配")
            ok = False
        else:
            print(f"OK   {ent['file']} {ent['bytes']:,} B {got[:16]}…")
    print("总计 %s" % ("通过" if ok else "失败"))
    return 0 if ok else 1


def main(argv=None):
    ap = argparse.ArgumentParser(description="生成 SHIPAIS 地理素材")
    ap.add_argument("--src", default=DEFAULT_SRC)
    ap.add_argument("--out", default=DEFAULT_OUT)
    ap.add_argument("--mask-w", type=int, default=MASK_W)
    ap.add_argument("--mask-h", type=int, default=MASK_H)
    ap.add_argument("--preview-dir", default=None)
    ap.add_argument("--check", action="store_true")
    args = ap.parse_args(argv)
    return cmd_check(args) if args.check else cmd_generate(args)


if __name__ == "__main__":
    sys.exit(main())
