/*
 * SHIPAIS relay - 局域网数据中继
 *
 * 设备端只做一件事：GET /ships?lat=&lon=&span= 拿一段定长二进制，
 * 里面积木切分、多请求合并、去重、脏值过滤、JSON->二进制 全在这里做完。
 *
 * 关键约束（实测）：VOC 单次区域 <= 10000 nm²，瓦片固定 7056 nm²。
 *   于是 14° 视野要 119 片、50° 要 1292 片 —— 同步拉完不可能。
 *   采用「渐进填充」：首屏只同步等中心 N 片（快），其余进后台队列持续补齐，
 *   用户停留十几秒后覆盖自动变密；重复请求全部命中缓存。
 *
 * 端点：
 *   GET /health                      服务与数据源状态
 *   GET /ships?lat&lon&span[&sync=N] 船舶位置二进制（32B 头 + N×20B）
 *   GET /vessel?mmsi                 单船档案（点选浮窗用）
 *   GET /tiles?lat&lon&span          调试：瓦片清单与缓存命中情况
 *
 * 启动：node relay/server.js [--port 8765] [--warm]
 */
"use strict";

const http = require("node:http");
const dgram = require("node:dgram");

const voc = require("./voc");
const { tilesFor, TILE_AREA_NM2 } = require("./tiles");
const codec = require("./codec");
const { buildSchedule } = require("./hotspots");

/* ------------------------------------------------------------------ 配置 */

const CFG = {
  port: Number(process.env.RELAY_PORT || 8765),
  host: process.env.RELAY_HOST || "0.0.0.0",
  ttlMs: Number(process.env.RELAY_TTL || 90_000),
  staleMs: Number(process.env.RELAY_STALE || 900_000),
  // 实测：霍尔木兹 1 小时窗口 206 艘 / 2 小时 221 / 6 小时 233。
  // 1 小时只少 12%，却能滤掉大量「AIS 早已关闭但记录还在」的僵尸船（6 小时窗口里见过 63 分钟前的船）。
  withinHours: Number(process.env.RELAY_WITHIN_H || 1),
  concurrency: Number(process.env.RELAY_CONC || 6),
  maxTiles: Number(process.env.RELAY_MAX_TILES || 240), // 单视野最多考虑的瓦片数
  syncTiles: Number(process.env.RELAY_SYNC || 6), // 首屏同步等待的瓦片数
  budgetMs: Number(process.env.RELAY_BUDGET || 5_000),
  queueGapMs: Number(process.env.RELAY_QGAP || 220), // 后台补齐节奏
  queueMax: Number(process.env.RELAY_QMAX || 600),
  spotGapMs: Number(process.env.RELAY_SPOT_GAP || 3000), // 热点轮播节奏
  spotEnabled: process.env.RELAY_SPOT !== "0",
};

/* -------------------------------------------------------------- 瓦片缓存 */

/** key -> { ts, rows, ok, err, ms, bytes } */
const cache = new Map();
const stats = {
  startedAt: Date.now(),
  reqShips: 0,
  reqVessel: 0,
  vocCalls: 0,
  vocFail: 0,
  rowsSeen: 0,
  bgFilled: 0,
  lastError: null,
  lastLatencyMs: 0,
};

const fresh = (t) => t && Date.now() - t.ts < CFG.ttlMs;
const usable = (t) => t && t.ok && Date.now() - t.ts < CFG.staleMs;

/* ---------------------------------------------------------------- 并发闸 */

let active = 0;
const waiting = [];
function acquire() {
  if (active < CFG.concurrency) {
    active++;
    return Promise.resolve();
  }
  return new Promise((res) => waiting.push(res));
}
function release() {
  active--;
  const next = waiting.shift();
  if (next) {
    active++;
    next();
  }
}

/* ------------------------------------------------------------ 拉一片瓦片 */

async function fetchTile(tile) {
  await acquire();
  try {
    stats.vocCalls++;
    const r = await voc.regionAis(
      {
        latTop: tile.latTop,
        latBottom: tile.latBottom,
        lonLeft: tile.lonLeft,
        lonRight: tile.lonRight,
      },
      CFG.withinHours
    );
    const entry = { ts: Date.now(), rows: r.rows, ok: true, ms: r.ms, bytes: r.bytes };
    cache.set(tile.key, entry);
    stats.rowsSeen += r.rows.length;
    return entry;
  } catch (e) {
    stats.vocFail++;
    stats.lastError = { at: new Date().toISOString(), key: tile.key, msg: e.message };
    cache.set(tile.key, { ts: Date.now(), rows: [], ok: false, err: e.message });
    return null;
  } finally {
    release();
  }
}

/* ---------------------------------------------------------- 后台补齐队列 */

/** key -> tile；Map 保证去重，且保持插入顺序便于淘汰最旧 */
const bgQueue = new Map();
let bgRunning = false;

function enqueueMissing(tiles) {
  for (const t of tiles) {
    if (cache.has(t.key) && fresh(cache.get(t.key))) continue;
    bgQueue.delete(t.key); // 重插到末尾，实现「最近的视野优先」
    bgQueue.set(t.key, t);
  }
  while (bgQueue.size > CFG.queueMax) {
    const k = bgQueue.keys().next().value;
    bgQueue.delete(k);
  }
  if (!bgRunning) runBg();
}

async function runBg() {
  bgRunning = true;
  while (bgQueue.size > 0) {
    const it = bgQueue.entries().next();
    if (it.done) break;
    const [key, tile] = it.value;
    bgQueue.delete(key);
    if (cache.has(key) && fresh(cache.get(key))) continue;
    await fetchTile(tile);
    stats.bgFilled++;
    await new Promise((r) => setTimeout(r, CFG.queueGapMs));
  }
  bgRunning = false;
}

/* -------------------------------------------------------- 全球热点轮播 */

const spotSeq = buildSchedule();
let spotIdx = 0;
let spotRunning = false;
const spotStats = { scanned: 0, last: null, errors: 0 };

async function runSpots() {
  spotRunning = true;
  while (spotRunning) {
    const h = spotSeq[spotIdx % spotSeq.length];
    spotIdx++;
    try {
      const t = tilesFor(h.lat, h.lon, 1.4, 1)[0];
      if (t && !fresh(cache.get(t.key))) {
        await fetchTile(t);
        spotStats.scanned++;
        spotStats.last = { name: h.name, at: new Date().toISOString() };
      }
    } catch {
      spotStats.errors++;
    }
    await new Promise((r) => setTimeout(r, CFG.spotGapMs));
  }
}

/* ------------------------------------------------------------------ 视野 */

async function shipsFor(lat, lon, span, syncOverride, typeMatch, maxRows) {
  const t0 = Date.now();
  const tiles = tilesFor(lat, lon, span, CFG.maxTiles);
  const totalNeeded = tiles.total || tiles.length;
  /* 分母用「实际纳入考虑的瓦片数」(<= maxTiles)，不是全视野瓦片数。
   * 原因：tilesFor 会按到视野中心的距离排序后截断到 maxTiles(240)，而 ready 也只
   * 在这 240 片里数；若分母写成 1295（50° 视野的真实瓦片数），进度永远只有 0~18%，
   * 设备端状态栏就会一直显示 "0%"，看着像没数据。分母换成 240 后，
   * ready/240 才是「这一屏填了多少」的真实进度，能一路涨到 100%。 */
  const considered = tiles.length;

  // 需要拉取的瓦片（不新鲜）
  const need = tiles.filter((t) => !fresh(cache.get(t.key)));

  // 首屏保证：只看「最靠近视野中心的前 N 片」。眼睛盯着的地方先有数据，
  // 边缘靠后台补齐；这样重复请求不会被反复补片拖慢。
  const wantSync = syncOverride != null ? syncOverride : CFG.syncTiles;
  const core = tiles.slice(0, wantSync);
  const syncList = core.filter((t) => !fresh(cache.get(t.key)));

  // 首屏：同步等中心这几片
  if (syncList.length) {
    const deadline = t0 + CFG.budgetMs;
    await Promise.race([
      Promise.allSettled(syncList.map((t) => fetchTile(t))),
      new Promise((r) => setTimeout(r, Math.max(0, deadline - Date.now()))),
    ]);
  }

  // 其余进后台慢慢补齐（不阻塞本次响应）
  const syncKeys = new Set(syncList.map((t) => t.key));
  enqueueMissing(need.filter((t) => !syncKeys.has(t.key)));

  // 合并
  const rows = [];
  let ready = 0;
  let stale = false;
  let failed = false;
  for (const t of tiles) {
    const c = cache.get(t.key);
    if (!c) continue;
    if (!c.ok) {
      failed = true;
      continue;
    }
    if (!fresh(c)) stale = true;
    if (usable(c)) {
      ready++;
      for (const r of c.rows) {
        if (typeMatch) {
          const tv = Number(r.vesselType);
          if (!Number.isFinite(tv) || !typeMatch(tv)) continue;
        }
        rows.push(r);
      }
    }
  }

  /* 上限裁剪：屏幕只有 360px，2000 条以上纯属互相遮挡。
   * 取舍按「瞭望优先级」而不是随机截断：油轮 > 货船 > 渔船 > 客船 > 其他，
   * 同级里数据新的优先 —— 用户盯的是航道上的大船，不是锚地里的游艇。 */
  let capped = false;
  if (maxRows && rows.length > maxRows) {
    const rank = (t) => {
      if (t >= 80 && t <= 89) return 0;
      if (t >= 70 && t <= 79) return 1;
      if (t === 30) return 2;
      if (t >= 60 && t <= 69) return 3;
      return 4;
    };
    rows.sort((a, b) => rank(Number(a.type)) - rank(Number(b.type)) ||
                         (a.age15 ?? 255) - (b.age15 ?? 255));
    rows.length = maxRows;
    capped = true;
  }

  const { buf, count, maxAge } = codec.encode(rows, {
    lat,
    lon,
    span,
    tilesTotal: considered,
    tilesReady: ready,
    truncated: !!tiles.truncated,
    stale,
    failed,
  });

  return {
    buf,
    count,
    maxAge,
    tilesTotal: considered,
    tilesNeeded: totalNeeded,
    tilesReady: ready,
    queued: bgQueue.size,
    truncated: !!tiles.truncated,
    stale,
    failed,
    capped,
    ms: Date.now() - t0,
  };
}

/* ------------------------------------------------------------------- HTTP */

function json(res, code, obj) {
  const s = JSON.stringify(obj);
  res.writeHead(code, {
    "Content-Type": "application/json; charset=utf-8",
    "Content-Length": Buffer.byteLength(s),
    "Access-Control-Allow-Origin": "*",
    "Cache-Control": "no-store",
  });
  res.end(s);
}

function parseNum(v, lo, hi, dflt) {
  const n = Number(v);
  if (!Number.isFinite(n)) return dflt;
  return Math.max(lo, Math.min(hi, n));
}

/**
 * 解析船型过滤表达式，如 "80-89,30" 表示只保留油轮(80-89)与渔船(30)。
 * 返回 null 表示不过滤。
 */
function parseTypes(spec) {
  if (!spec || !spec.trim()) return null;
  const ranges = [];
  for (const part of spec.split(",")) {
    const p = part.trim();
    if (!p) continue;
    const m = /^(\d{1,2})\s*-\s*(\d{1,2})$/.exec(p);
    if (m) {
      ranges.push([Number(m[1]), Number(m[2])]);
    } else if (/^\d{1,2}$/.test(p)) {
      const v = Number(p);
      ranges.push([v, v]);
    }
  }
  if (!ranges.length) return null;
  return (type) => {
    if (type === null || type === undefined) return false;
    return ranges.some(([a, b]) => type >= a && type <= b);
  };
}

const TYPE_PRESETS = {
  // 本项目关注的两类
  watch: "30,80-89",
  // 关注两类 + 货船与客船（更完整的航运图景）
  trade: "30,60-69,70-79,80-89",
  all: "",
};

const server = http.createServer(async (req, res) => {
  const u = new URL(req.url, `http://${req.headers.host || "localhost"}`);
  const p = u.pathname;

  try {
    if (p === "/health" || p === "/") {
      return json(res, 200, {
        ok: true,
        service: "shipais-relay",
        version: 1,
        uptimeSec: Math.round((Date.now() - stats.startedAt) / 1000),
        serverTime: new Date().toISOString(),
        tile: { dLat: 1.4, areaNm2: Math.round(TILE_AREA_NM2) },
        cache: { tiles: cache.size, ttlSec: CFG.ttlMs / 1000 },
        queue: { pending: bgQueue.size, filled: stats.bgFilled },
        spot: {
          enabled: CFG.spotEnabled,
          seqLen: spotSeq.length,
          scanned: spotStats.scanned,
          last: spotStats.last,
        },
        stats: {
          reqShips: stats.reqShips,
          reqVessel: stats.reqVessel,
          vocCalls: stats.vocCalls,
          vocFail: stats.vocFail,
          rowsSeen: stats.rowsSeen,
          lastLatencyMs: stats.lastLatencyMs,
        },
        lastError: stats.lastError,
      });
    }

    if (p === "/ships") {
      stats.reqShips++;
      const lat = parseNum(u.searchParams.get("lat"), -90, 90, NaN);
      const lon = parseNum(u.searchParams.get("lon"), -180, 180, NaN);
      const span = parseNum(u.searchParams.get("span"), 0.1, 180, NaN);
      if (Number.isNaN(lat) || Number.isNaN(lon) || Number.isNaN(span)) {
        return json(res, 400, { ok: false, message: "需要 lat / lon / span 三个数值参数" });
      }
      const sync = u.searchParams.get("sync")
        ? parseNum(u.searchParams.get("sync"), 1, 32, CFG.syncTiles)
        : null;

      // 船型过滤：types=80-89,30；或预设 preset=watch|trade|all
      let typeSpec = u.searchParams.get("types");
      const preset = u.searchParams.get("preset");
      if (!typeSpec && preset && preset in TYPE_PRESETS) typeSpec = TYPE_PRESETS[preset];
      const typeMatch = parseTypes(typeSpec);

      const maxRows = u.searchParams.get("max")
        ? parseNum(u.searchParams.get("max"), 16, 20000, 0)
        : 0;

      const r = await shipsFor(lat, lon, span, sync, typeMatch, maxRows);
      res.writeHead(200, {
        "Content-Type": "application/octet-stream",
        "Content-Length": r.buf.length,
        "X-Ships": String(r.count),
        "X-Tiles": `${r.tilesReady}/${r.tilesTotal}`,
        "X-Capped": r.capped ? "1" : "0",
        "X-Queued": String(r.queued),
        "X-Flags": `${r.truncated ? 1 : 0}${r.stale ? 1 : 0}${r.failed ? 1 : 0}`,
        "X-Gen-Ms": String(r.ms),
        "Access-Control-Allow-Origin": "*",
        "Cache-Control": "no-store",
      });
      console.log(
        `[ships] ${lat.toFixed(2)},${lon.toFixed(2)} span=${span} -> ${r.count} 艘, ` +
          `瓦片 ${r.tilesReady}/${r.tilesTotal}, 队列 ${r.queued}` +
          `${r.truncated ? " [截断]" : ""}${r.stale ? " [含过期]" : ""}${r.failed ? " [有失败]" : ""}, ` +
          `${r.ms}ms, ${(r.buf.length / 1024).toFixed(1)}KB`
      );
      return res.end(r.buf);
    }

    if (p === "/vessel") {
      stats.reqVessel++;
      const mmsi = u.searchParams.get("mmsi") || "";
      if (!/^\d{6,10}$/.test(mmsi)) {
        return json(res, 400, { ok: false, message: "mmsi 需为 6-10 位数字" });
      }
      let d = null;
      let err = null;
      try {
        d = await voc.vesselDetail(mmsi);
      } catch (e) {
        err = e.message;
      }
      // 档案字段名与 AIS 不同：nameCn/nameEn/vesselTypeNameCn/width/buildYearMonth
      const v = (d && d.data) || {};
      const nameCn = v.nameCn || "";
      const nameEn = v.nameEn || v.vesselNameEn || v.vesselName || "";
      return json(res, 200, {
        ok: !!(d && d.success),
        mmsi,
        err,
        name: nameCn || nameEn,
        nameCn,
        nameEn,
        callsign: v.callsign || "",
        imo: v.imo || "",
        typeCode: v.vesselType || "", // 档案内部编码（20000=集装箱），非 AIS 码
        typeName: v.vesselTypeNameCn || v.vesselTypeNameEn || "",
        subType: v.vesselSubTypeNameCn || "",
        flag: v.flagCtryNameCn || v.flagCtry || "",
        length: v.length ?? null,
        width: v.width ?? v.breadth ?? null,
        dwt: v.dwt ?? null,
        grt: v.grt ?? null,
        teu: v.teu ?? null,
        draught: v.draught ?? null,
        buildYearMonth: v.buildYearMonth || "",
        registryPort: v.registryPort || "",
        owner: v.manageBody || v.owner || "",
      });
    }

    if (p === "/tiles") {
      const lat = parseNum(u.searchParams.get("lat"), -90, 90, 26.5);
      const lon = parseNum(u.searchParams.get("lon"), -180, 180, 56.4);
      const span = parseNum(u.searchParams.get("span"), 0.1, 180, 14);
      const tiles = tilesFor(lat, lon, span, CFG.maxTiles);
      return json(res, 200, {
        center: { lat, lon },
        span,
        total: tiles.total,
        considered: tiles.length,
        truncated: tiles.truncated,
        tiles: tiles.slice(0, 60).map((t) => {
          const c = cache.get(t.key);
          return {
            key: t.key,
            latTop: +t.latTop.toFixed(3),
            latBottom: +t.latBottom.toFixed(3),
            lonLeft: +t.lonLeft.toFixed(3),
            lonRight: +t.lonRight.toFixed(3),
            areaNm2: t.areaNm2,
            cached: c ? (fresh(c) ? "fresh" : "stale") : "none",
            rows: c ? c.rows.length : 0,
          };
        }),
      });
    }

    if (p === "/all") {
      // 把所有已缓存海域的船合并输出（全球档用：热点轮播 + 用户探索过的海域都在里面）
      let typeSpec = u.searchParams.get("types");
      const presetAll = u.searchParams.get("preset");
      if (!typeSpec && presetAll && presetAll in TYPE_PRESETS) typeSpec = TYPE_PRESETS[presetAll];
      const typeMatch = parseTypes(typeSpec);
      const rows = [];
      let tiles = 0;
      for (const [, c] of cache) {
        if (!usable(c)) continue;
        tiles++;
        for (const r of c.rows) {
          if (typeMatch) {
            const tv = Number(r.vesselType);
            if (!Number.isFinite(tv) || !typeMatch(tv)) continue;
          }
          rows.push(r);
        }
      }
      const { buf, count } = codec.encode(rows, {
        lat: 0,
        lon: 0,
        span: 180,
        tilesTotal: tiles,
        tilesReady: tiles,
      });
      res.writeHead(200, {
        "Content-Type": "application/octet-stream",
        "Content-Length": buf.length,
        "X-Ships": String(count),
        "X-Tiles": String(tiles),
        "Access-Control-Allow-Origin": "*",
        "Cache-Control": "no-store",
      });
      console.log(`[all] ${count} 艘（来自 ${tiles} 片缓存），${(buf.length / 1024).toFixed(1)}KB`);
      return res.end(buf);
    }

    return json(res, 404, {
      ok: false,
      message: "未知路径",
      paths: ["/health", "/ships", "/vessel", "/tiles", "/all"],
    });
  } catch (e) {
    console.error("[error]", e && e.stack ? e.stack : e);
    return json(res, 500, { ok: false, message: String(e && e.message ? e.message : e) });
  }
});

/* ------------------------------------------------------------------ 启动 */

async function warm() {
  const list = tilesFor(26.5, 56.4, 3.5, 12);
  console.log(`[warm] 预热霍尔木兹 ${list.length} 片…`);
  const t0 = Date.now();
  await Promise.allSettled(list.map((t) => fetchTile(t)));
  const n = list.reduce((s, t) => {
    const c = cache.get(t.key);
    return s + (c && c.ok ? c.rows.length : 0);
  }, 0);
  console.log(`[warm] 完成 ${Date.now() - t0}ms，原始记录 ${n} 条`);
}

let portOverride = null;
for (let i = 2; i < process.argv.length; i++) {
  if (process.argv[i] === "--port" && process.argv[i + 1]) portOverride = Number(process.argv[i + 1]);
  if (process.argv[i] === "--warm") process.env.__WARM = "1";
}
if (portOverride) CFG.port = portOverride;

server.listen(CFG.port, CFG.host, async () => {
  console.log(`SHIPAIS relay -> http://${CFG.host}:${CFG.port}`);
  console.log(`  瓦片 ${Math.round(TILE_AREA_NM2)} nm²（VOC 上限 10000）`);
  console.log(
    `  TTL ${CFG.ttlMs / 1000}s, 并发 ${CFG.concurrency}, 首屏同步 ${CFG.syncTiles} 片, 后台 ${CFG.queueGapMs}ms/片`
  );
  try {
    await voc.getToken();
    console.log("  VOC token: OK");
  } catch (e) {
    console.error("  VOC token 失败:", e.message);
  }
  if (process.env.__WARM === "1") await warm();
  if (CFG.spotEnabled) {
    console.log(`  热点轮播: 开（${spotSeq.length} 站，${CFG.spotGapMs}ms/站）`);
    runSpots();
  } else {
    console.log("  热点轮播: 关");
  }
  console.log("  端点: /health  /ships?lat&lon&span  /vessel?mmsi  /tiles?lat&lon&span");
});

/* ------------------------------------------------------------------ UDP 自动发现
 *
 * 设备不知道中继装在哪台机器上，也不该要求用户在屏上输入 IP。
 * 开机 / 连上 WiFi 后设备向 255.255.255.255:8766（以及子网广播）发
 * "SHIPAIS-DISCOVER 1"，这里回一行 "SHIPAIS-RELAY 1 <httpPort>"，
 * 设备从**回包的源地址**得到 IP（不需要在报文里放 IP，NAT/多网卡也不会错）。
 *
 * 端口 8766 与 HTTP 的 8765 分开：HTTP 端口可能被占用或改过，发现端口固定。
 */
const DISCO_PORT = Number(process.env.RELAY_DISCO_PORT || 8766);
const disco = dgram.createSocket({ type: "udp4", reuseAddr: true });
disco.on("message", (msg, rinfo) => {
  const text = msg.toString("utf8").trim();
  if (!text.startsWith("SHIPAIS-DISCOVER")) return;
  const reply = Buffer.from(`SHIPAIS-RELAY 1 ${CFG.port}\n`);
  disco.send(reply, rinfo.port, rinfo.address, (err) => {
    if (!err) console.log(`[disco] ${rinfo.address}:${rinfo.port} <- relay ${CFG.port}`);
  });
});
disco.on("error", (e) => console.error("[disco]", e.message));
disco.bind(DISCO_PORT, () => {
  try { disco.setBroadcast(true); } catch {}
  console.log(`  UDP 发现端口 ${DISCO_PORT}（设备广播 SHIPAIS-DISCOVER 即可拿到本机地址）`);
});

process.on("SIGINT", () => {
  console.log("\n关闭…");
  server.close(() => process.exit(0));
  setTimeout(() => process.exit(0), 1500);
});
