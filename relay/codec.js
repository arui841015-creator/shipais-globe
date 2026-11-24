/*
 * SHIPAIS relay - 设备端二进制协议
 *
 * 设计目标：设备零反序列化 —— 收到 Buffer 后按固定偏移直接读，不做 JSON 解析。
 *
 * 响应头 32 字节（小端）：
 *   0   magic     'SAIS'
 *   4   version   u8   = 1
 *   5   flags     u8   bit0 结果被截断 / bit1 含过期瓦片 / bit2 部分瓦片失败
 *   6   count     u16  记录数
 *   8   baseTime  u32  服务器 unix 秒（设备可用于校正自身时钟）
 *   12  tilesTotal u16 本视野需要的瓦片总数
 *   14  tilesReady u16 其中已取到数据的瓦片数
 *   16  latE5     i32  视野中心纬度 *1e5
 *   20  lonE5     i32  视野中心经度 *1e5
 *   24  spanE2    u16  视野跨度（度）*100
 *   26  maxAge    u8   所有记录中最大数据年龄 /15s（255 = >=63min 或未知）
 *   27  reserved  u8
 *   28  reserved2 u32
 *
 * 记录 20 字节（小端），按 mmsi 升序：
 *   0   mmsi    u32
 *   4   latE7   i32  纬度 *1e7
 *   8   lonE7   i32  经度 *1e7
 *   12  sogE1   u16  对地速度 *10（0xFFFF = 无效）
 *   14  cogE1   u16  航迹向 *10（0xFFFF = 无效）
 *   16  hdg     u8   真航向 度/2（0xFF = 无效）
 *   17  type    u8   AIS 船舶类型码（0xFF = 未知）
 *   18  navstat u8   AIS 航行状态（0xFF = 未知）
 *   19  age15   u8   数据年龄 /15s（255 = >=63min 或未知）
 */
"use strict";

const HEADER_BYTES = 32;
const RECORD_BYTES = 20;
const MAGIC = 0x53414953; // 'SAIS'

const INVALID_U16 = 0xffff;

function num(v) {
  return typeof v === "number" && Number.isFinite(v) ? v : null;
}

/** VOC 的 postime 是本地时间字符串 "YYYY-MM-DD HH:mm:ss" */
function parsePostime(s) {
  if (typeof s !== "string" || s.length < 19) return null;
  const t = Date.parse(s.replace(" ", "T"));
  return Number.isFinite(t) ? t : null;
}

function clampInt(v, lo, hi) {
  return Math.max(lo, Math.min(hi, Math.round(v)));
}

/**
 * 单条 VOC 记录 -> 20 字节记录对象（已校验、已过滤脏值）
 * 返回 null 表示该条不可用（无坐标/坐标越界）
 */
function toRecord(row, now) {
  const lat = num(row.lat);
  const lon = num(row.lon);
  if (lat === null || lon === null) return null;
  if (lat < -90 || lat > 90 || lon < -180 || lon > 180) return null;
  if (lat === 0 && lon === 0) return null; // 典型 AIS 空值

  const mmsi = Number(row.mmsi);
  if (!Number.isFinite(mmsi) || mmsi <= 0) return null;

  // sog：>=102.3 是 AIS 的「不可用」占位；>60 节对商船不现实
  let sog = num(row.sog);
  if (sog !== null && (sog >= 102.3 || sog < 0 || sog > 60)) sog = null;

  // cog：360 及以上是「不可用」
  let cog = num(row.cog);
  if (cog !== null && (cog >= 360 || cog < 0)) cog = null;

  // hdg：511 是「不可用」
  let hdg = num(row.hdg);
  if (hdg !== null && (hdg >= 360 || hdg < 0)) hdg = null;
  if (hdg === null && typeof row.hdg === "string") {
    const h = Number(row.hdg);
    if (Number.isFinite(h) && h >= 0 && h < 360) hdg = h;
  }

  let type = null;
  const tRaw = row.vesselType;
  if (tRaw !== null && tRaw !== undefined && tRaw !== "") {
    const t = Number(tRaw);
    if (Number.isFinite(t) && t >= 0 && t <= 99) type = t;
  }

  let navstat = null;
  const nRaw = row.status;
  if (nRaw !== null && nRaw !== undefined && nRaw !== "") {
    const n = Number(nRaw);
    if (Number.isFinite(n) && n >= 0 && n <= 15) navstat = n;
  }

  const pt = parsePostime(row.postime);
  let age = 255;
  if (pt !== null) {
    const sec = Math.max(0, (now - pt) / 1000);
    age = clampInt(sec / 15, 0, 254);
  }

  return {
    mmsi: mmsi >>> 0,
    latE7: clampInt(lat * 1e7, -900000000, 900000000),
    lonE7: clampInt(lon * 1e7, -1800000000, 1800000000),
    sogE1: sog === null ? INVALID_U16 : clampInt(sog * 10, 0, 65534),
    cogE1: cog === null ? INVALID_U16 : clampInt(cog * 10, 0, 65534),
    hdg: hdg === null ? 0xff : clampInt(((hdg % 360) / 2) | 0, 0, 179),
    type: type === null ? 0xff : type,
    navstat: navstat === null ? 0xff : navstat,
    age15: age,
    // 以下仅内部用，不写入二进制
    _lat: lat,
    _lon: lon,
  };
}

/**
 * 组装二进制响应
 * @param {Array} rows VOC 原始记录（已合并去重）
 * @param {object} meta {lat, lon, span, tilesTotal, tilesReady, truncated, stale, failed}
 */
function encode(rows, meta) {
  const now = Date.now();
  const seen = new Map();
  for (const r of rows) {
    const rec = toRecord(r, now);
    if (!rec) continue;
    const prev = seen.get(rec.mmsi);
    // 同 mmsi 保留更新的那条（age15 更小）
    if (!prev || rec.age15 < prev.age15) seen.set(rec.mmsi, rec);
  }
  const recs = [...seen.values()].sort((a, b) => a.mmsi - b.mmsi);

  const buf = Buffer.alloc(HEADER_BYTES + recs.length * RECORD_BYTES);
  let flags = 0;
  if (meta.truncated) flags |= 1;
  if (meta.stale) flags |= 2;
  if (meta.failed) flags |= 4;

  let maxAge = 0;
  for (const r of recs) if (r.age15 > maxAge) maxAge = r.age15;

  buf.writeUInt32LE(MAGIC, 0);
  buf.writeUInt8(1, 4);
  buf.writeUInt8(flags, 5);
  buf.writeUInt16LE(recs.length, 6);
  buf.writeUInt32LE(Math.floor(now / 1000) >>> 0, 8);
  buf.writeUInt16LE(meta.tilesTotal || 0, 12);
  buf.writeUInt16LE(meta.tilesReady || 0, 14);
  buf.writeInt32LE(clampInt((meta.lat || 0) * 1e5, -18000000, 18000000), 16);
  buf.writeInt32LE(clampInt((meta.lon || 0) * 1e5, -36000000, 36000000), 20);
  buf.writeUInt16LE(clampInt((meta.span || 0) * 100, 0, 65535), 24);
  buf.writeUInt8(clampInt(maxAge, 0, 255), 26);
  buf.writeUInt8(0, 27);
  buf.writeUInt32LE(0, 28);

  let off = HEADER_BYTES;
  for (const r of recs) {
    buf.writeUInt32LE(r.mmsi, off);
    buf.writeInt32LE(r.latE7, off + 4);
    buf.writeInt32LE(r.lonE7, off + 8);
    buf.writeUInt16LE(r.sogE1, off + 12);
    buf.writeUInt16LE(r.cogE1, off + 14);
    buf.writeUInt8(r.hdg, off + 16);
    buf.writeUInt8(r.type, off + 17);
    buf.writeUInt8(r.navstat, off + 18);
    buf.writeUInt8(r.age15, off + 19);
    off += RECORD_BYTES;
  }
  return { buf, count: recs.length, maxAge };
}

/** 供 CLI/调试：把二进制再解回对象 */
function decode(buf) {
  if (buf.length < HEADER_BYTES) throw new Error("包太短");
  if (buf.readUInt32LE(0) !== MAGIC) throw new Error("magic 不匹配");
  const n = buf.readUInt16LE(6);
  const head = {
    version: buf.readUInt8(4),
    flags: buf.readUInt8(5),
    count: n,
    baseTime: buf.readUInt32LE(8),
    tilesTotal: buf.readUInt16LE(12),
    tilesReady: buf.readUInt16LE(14),
    lat: buf.readInt32LE(16) / 1e5,
    lon: buf.readInt32LE(20) / 1e5,
    span: buf.readUInt16LE(24) / 100,
    maxAge: buf.readUInt8(26),
  };
  const recs = [];
  for (let i = 0; i < n; i++) {
    const o = HEADER_BYTES + i * RECORD_BYTES;
    if (o + RECORD_BYTES > buf.length) break;
    const sog = buf.readUInt16LE(o + 12);
    const cog = buf.readUInt16LE(o + 14);
    const hdg = buf.readUInt8(o + 16);
    recs.push({
      mmsi: buf.readUInt32LE(o),
      lat: buf.readInt32LE(o + 4) / 1e7,
      lon: buf.readInt32LE(o + 8) / 1e7,
      sog: sog === INVALID_U16 ? null : sog / 10,
      cog: cog === INVALID_U16 ? null : cog / 10,
      hdg: hdg === 0xff ? null : hdg * 2,
      type: buf.readUInt8(o + 17) === 0xff ? null : buf.readUInt8(o + 17),
      navstat: buf.readUInt8(o + 18) === 0xff ? null : buf.readUInt8(o + 18),
      age: buf.readUInt8(o + 19) === 255 ? null : buf.readUInt8(o + 19) * 15,
    });
  }
  return { head, recs };
}

module.exports = { encode, decode, toRecord, HEADER_BYTES, RECORD_BYTES, MAGIC };
