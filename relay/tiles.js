/*
 * SHIPAIS relay - 视野到 VOC 查询瓦片的切分
 *
 * VOC 单次区域面积硬上限 10000 nm²（实测：51740 拒、11610 拒、9293 过）。
 * 瓦片采用「面积恒定」切分：纬度固定 1.4°，经度 1.4°/cos(lat)，
 *   area = 1.4 * (1.4/cos) * 3600 * cos = 7056 nm² —— 与纬度无关，恒安全。
 *
 * 瓦片按绝对经纬网格对齐（不随视野中心漂移），保证同一片海面反复请求命中同一缓存键。
 */
"use strict";

const TILE_DLAT = 1.4;
const TILE_AREA_NM2 = TILE_DLAT * TILE_DLAT * 3600; // 7056 nm²

function lonWidth(latC) {
  return TILE_DLAT / Math.max(Math.cos((latC * Math.PI) / 180), 0.25);
}

function bandOf(lat) {
  return Math.floor((lat + 90) / TILE_DLAT);
}

function bandLatRange(band) {
  const lo = band * TILE_DLAT - 90;
  return { latBottom: lo, latTop: Math.min(90, lo + TILE_DLAT), latC: lo + TILE_DLAT / 2 };
}

function colLonRange(band, col) {
  const { latC } = bandLatRange(band);
  const w = lonWidth(latC);
  const lo = -180 + col * w;
  return { lonLeft: lo, lonRight: Math.min(180, lo + w), w };
}

/** 经度包围盒 -> 区间列表（跨日期变更线时拆两段） */
function lonRanges(lonLo, lonHi) {
  if (lonHi - lonLo >= 360) return [[-180, 180]];
  const norm = (x) => ((x + 180) % 360 + 360) % 360 - 180;
  if (lonLo < -180) {
    // 例：lonLo=-200, lonHi=-150 -> [160,180] ∪ [-180,-150]
    return [
      [norm(lonLo), 180],
      [-180, lonHi],
    ];
  }
  if (lonHi > 180) {
    // 例：lonLo=150, lonHi=200 -> [150,180] ∪ [-180,-160]
    return [
      [lonLo, 180],
      [-180, norm(lonHi)],
    ];
  }
  return [[lonLo, lonHi]];
}

/**
 * 视野 -> 需要查询的瓦片列表（按到视野中心距离升序）。
 * @param {number} lat0 视野中心纬度
 * @param {number} lon0 视野中心经度
 * @param {number} span 视野可见跨度（度，直径）
 * @param {number} maxTiles 最多返回多少片
 */
function tilesFor(lat0, lon0, span, maxTiles = 24) {
  const half = Math.min(180, Math.max(0.05, span)) / 2;
  const coslat = Math.max(Math.cos((lat0 * Math.PI) / 180), 0.05);

  let latLo, latHi, ranges;
  if (half >= 90) {
    latLo = -90;
    latHi = 90;
    ranges = [[-180, 180]];
  } else {
    latLo = Math.max(-90, lat0 - half);
    latHi = Math.min(90, lat0 + half);
    const lonHalf = half / coslat;
    ranges = lonRanges(lon0 - lonHalf, lon0 + lonHalf);
  }

  const b0 = bandOf(latLo);
  const b1 = bandOf(Math.max(-89.9999, Math.min(89.9999, latHi)));
  const out = [];
  const seen = new Set();

  for (let b = b0; b <= b1; b++) {
    const { latC, latTop, latBottom } = bandLatRange(b);
    const w = lonWidth(latC);
    const maxCol = Math.ceil(360 / w);

    for (const [lo, hi] of ranges) {
      const cLo = Math.max(0, Math.floor((lo + 180) / w));
      const cHi = Math.min(maxCol - 1, Math.floor((hi + 180 - 1e-9) / w));
      for (let c = cLo; c <= cHi; c++) {
        const key = `${b}:${c}`;
        if (seen.has(key)) continue;

        const r = colLonRange(b, c);
        // 瓦片到视野中心的最短距离（度，经向按 cos 压缩），留 1.3 倍余量避免漏船
        const dLat = Math.max(0, Math.abs(latC - lat0) - TILE_DLAT / 2);
        const cLon = (r.lonLeft + r.lonRight) / 2;
        let dLon = Math.abs(cLon - lon0);
        if (dLon > 180) dLon = 360 - dLon;
        dLon = Math.max(0, dLon - r.w / 2) * coslat;
        const dist = Math.sqrt(dLat * dLat + dLon * dLon);
        if (dist > half * 1.3) continue;

        seen.add(key);
        out.push({
          key,
          band: b,
          col: c,
          latTop,
          latBottom,
          lonLeft: r.lonLeft,
          lonRight: r.lonRight,
          dist,
          areaNm2: Math.round(TILE_AREA_NM2),
        });
      }
    }
  }

  out.sort((a, b2) => a.dist - b2.dist);
  const keep = out.slice(0, maxTiles);
  keep.total = out.length;
  keep.truncated = out.length > maxTiles;
  return keep;
}

module.exports = {
  tilesFor,
  TILE_DLAT,
  TILE_AREA_NM2,
  bandOf,
  colLonRange,
  bandLatRange,
  lonWidth,
  lonRanges,
};
