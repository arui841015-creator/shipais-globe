/*
 * 从本地中继抓一个视野的真实船位，导出成 globe_preview.py 吃的 JSON。
 *
 * 用法：
 *   node tools/fetch_preview_data.js --lat 26.5 --lon 56.4 --span 14 \
 *        --out docs/preview/ships_hormuz.json [--preset trade] [--names 30]
 *
 * 说明：
 *   二进制里不含船名（省体积，点选时才拉详情），但预览图要展示浮窗，
 *   所以对前 N 艘调一次 /vessel 补名字。默认 0 = 不补。
 */
"use strict";

const http = require("node:http");
const fs = require("node:fs");
const path = require("node:path");

const ROOT = path.resolve(__dirname, "..");
const codec = require(path.join(ROOT, "relay", "codec.js"));

function argv(name, dflt) {
  const i = process.argv.indexOf("--" + name);
  return i > 0 && process.argv[i + 1] ? process.argv[i + 1] : dflt;
}

const LAT = Number(argv("lat", 26.5));
const LON = Number(argv("lon", 56.4));
const SPAN = Number(argv("span", 14));
const PRESET = argv("preset", "trade");
const NAMES = Number(argv("names", 0));
const OUT = path.resolve(ROOT, argv("out", "docs/preview/ships.json"));
const PORT = Number(argv("port", process.env.RELAY_PORT || 8765));
const ALL = process.argv.includes("--all");

function get(pathname) {
  return new Promise((resolve, reject) => {
    http
      .get({ host: "127.0.0.1", port: PORT, path: pathname, timeout: 30000 }, (res) => {
        const chunks = [];
        res.on("data", (c) => chunks.push(c));
        res.on("end", () => resolve({ status: res.statusCode, headers: res.headers, buf: Buffer.concat(chunks) }));
      })
      .on("timeout", () => reject(new Error("中继请求超时")))
      .on("error", reject);
  });
}

function typeName(t) {
  if (t === null || t === undefined) return "other";
  if (t >= 80 && t <= 89) return "tanker";
  if (t === 30) return "fishing";
  if (t >= 70 && t <= 79) return "cargo";
  if (t >= 60 && t <= 69) return "passenger";
  return "other";
}

(async () => {
  const q = ALL
    ? "/all" + (PRESET ? `?preset=${PRESET}` : "")
    : `/ships?lat=${LAT}&lon=${LON}&span=${SPAN}` + (PRESET ? `&preset=${PRESET}` : "");
  const r = await get(q);
  if (r.status !== 200) {
    console.error("中继返回", r.status);
    process.exit(1);
  }
  const { head, recs } = codec.decode(r.buf);
  console.log(
    `拉取 ${recs.length} 艘（瓦片 ${r.headers["x-tiles"]}），${(r.buf.length / 1024).toFixed(1)}KB`
  );

  // 补船名：优先油轮/渔船，其次按 age 升序（新的先补）
  const picks = NAMES > 0
    ? [...recs]
        .filter((x) => x.type !== null)
        .sort((a, b) => {
          const w = (x) => (x.type >= 80 && x.type <= 89 ? 0 : x.type === 30 ? 1 : 2);
          return w(a) - w(b) || (a.age ?? 9e9) - (b.age ?? 9e9);
        })
        .slice(0, NAMES)
    : [];
  const nameMap = new Map();
  for (const s of picks) {
    try {
      const vr = await get(`/vessel?mmsi=${s.mmsi}`);
      const j = JSON.parse(vr.buf.toString("utf8"));
      if (j.ok && (j.nameCn || j.nameEn)) {
        nameMap.set(s.mmsi, { name: j.name || j.nameEn, cn: j.nameCn, typeName: j.typeName, flag: j.flag });
      }
    } catch {
      /* 单个失败忽略 */
    }
  }
  if (picks.length) console.log(`补到 ${nameMap.size}/${picks.length} 艘船名`);

  const ships = recs.map((s) => {
    const nm = nameMap.get(s.mmsi);
    return {
      mmsi: s.mmsi,
      name: (nm && nm.name) || String(s.mmsi),
      nameCn: (nm && nm.cn) || "",
      type: typeName(s.type),
      typeCode: s.type,
      lat: +s.lat.toFixed(6),
      lon: +s.lon.toFixed(6),
      sog: s.sog === null ? 0 : s.sog,
      cog: s.cog === null ? (s.hdg === null ? 0 : s.hdg) : s.cog,
      hdg: s.hdg,
      navstat: s.navstat,
      age: s.age,
    };
  });

  const out = {
    generatedAt: new Date().toISOString(),
    source: "voc-relay",
    center: { lat: LAT, lon: LON },
    span: SPAN,
    header: head,
    count: ships.length,
    ships,
  };
  fs.mkdirSync(path.dirname(OUT), { recursive: true });
  fs.writeFileSync(OUT, JSON.stringify(out, null, 1), "utf8");
  const tank = ships.filter((s) => s.type === "tanker").length;
  const fish = ships.filter((s) => s.type === "fishing").length;
  const moving = ships.filter((s) => s.sog >= 0.5).length;
  console.log(
    `写入 ${path.relative(ROOT, OUT)}：${ships.length} 艘（油轮 ${tank} / 渔船 ${fish} / 航行 ${moving}）`
  );
})().catch((e) => {
  console.error(e.message);
  process.exit(1);
});
