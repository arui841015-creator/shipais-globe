/*
 * SHIPAIS relay - 船视宝（VOC）数据访问层
 *
 * 鉴权：ftprint 指纹模式
 *   uid      = WorkBuddy settings.json 的 claw.legacyOwnerUid
 *   printId  = uid 去连字符后的 32 位，自身拼接一次 -> 64 位
 *   token    = POST https://svc.data.myvessel.cn/mda/oauth/tk/ftprint?printId=<printId>
 *              响应含 access_token / expires_in，本地缓存提前 60s 续签
 *
 * 唯一可批量取船的端点：POST /v1/mkt/ais/region
 *   硬限制：单次区域面积 <= 10000 平方海里（实测 51740 被拒，11610 被拒，9293 通过）
 *   mmsiList 是「区域内交集」，不能跨区域指定（已实测：霍尔木兹框 + 鹿特丹 MMSI 只返回区内那艘）
 */
"use strict";

const fs = require("node:fs");
const https = require("node:https");
const os = require("node:os");
const path = require("node:path");

const API_BASE = process.env.VOC_API_BASE || "https://svc.data.myvessel.cn/sdc";
const TOKEN_URL =
  process.env.VOC_TOKEN_URL || "https://svc.data.myvessel.cn/mda/oauth/tk/ftprint";
const TIMEOUT_MS = Number(process.env.VOC_TIMEOUT_MS || 25000);
const TOKEN_CACHE = path.join(__dirname, ".token.json");

/* ------------------------------------------------------------------ 身份 */

function readUid() {
  if (process.env.VOC_WB_UID) return process.env.VOC_WB_UID;
  const dirs = [
    process.env.WORKBUDDY_CONFIG_DIR,
    process.env.CODEBUDDY_CONFIG_DIR,
    path.join(os.homedir(), ".workbuddy"),
  ].filter(Boolean);
  for (const d of dirs) {
    const p = path.join(d, "settings.json");
    try {
      const j = JSON.parse(fs.readFileSync(p, "utf8"));
      const uid = j && j.claw && j.claw.legacyOwnerUid;
      if (typeof uid === "string" && uid.length >= 32) return uid;
    } catch {
      /* 继续找下一个目录 */
    }
  }
  throw new Error(
    "无法解析 WorkBuddy uid（claw.legacyOwnerUid）。可用环境变量 VOC_WB_UID 显式指定。"
  );
}

function computePrintId(uid) {
  const noDash = String(uid).replace(/-/g, "");
  let pid = noDash + noDash;
  if (pid.length < 64) {
    const base = noDash.length ? noDash : pid;
    while (pid.length < 64) pid += base;
    pid = pid.slice(0, 64);
  } else if (pid.length > 64) {
    pid = pid.slice(0, 64);
  }
  return pid;
}

/* --------------------------------------------------------------- HTTP 底层 */

function requestRaw(method, urlStr, headers, body, timeoutMs) {
  return new Promise((resolve, reject) => {
    const u = new URL(urlStr);
    const mod = u.protocol === "http:" ? require("node:http") : https;
    const req = mod.request(u, { method, headers, timeout: timeoutMs }, (res) => {
      const chunks = [];
      res.on("data", (c) => chunks.push(c));
      res.on("end", () =>
        resolve({
          status: res.statusCode || 0,
          headers: res.headers || {},
          text: Buffer.concat(chunks).toString("utf8"),
        })
      );
      res.on("error", reject);
    });
    req.on("timeout", () =>
      req.destroy(new Error(`请求超时（${timeoutMs}ms）`))
    );
    req.on("error", reject);
    if (body !== undefined) req.write(body);
    req.end();
  });
}

/* ----------------------------------------------------------------- Token */

let cachedToken = null;

function loadTokenCache() {
  try {
    const c = JSON.parse(fs.readFileSync(TOKEN_CACHE, "utf8"));
    if (c.access_token && c.expires_at - Date.now() > 60000) return c;
  } catch {
    /* 无缓存 */
  }
  return null;
}

function saveTokenCache(t) {
  try {
    fs.writeFileSync(TOKEN_CACHE, JSON.stringify(t, null, 2), "utf8");
  } catch {
    /* 缓存失败不影响调用 */
  }
}

async function getToken(force = false) {
  if (!force && cachedToken && cachedToken.expires_at - Date.now() > 60000) {
    return cachedToken.access_token;
  }
  if (!force) {
    const c = loadTokenCache();
    if (c) {
      cachedToken = c;
      return c.access_token;
    }
  }
  const printId = computePrintId(readUid());
  const url = new URL(TOKEN_URL);
  url.searchParams.set("printId", printId);
  // 该端点为 POST（GET 会 400 Request method 'GET' not supported）
  const res = await requestRaw("POST", url.toString(), { Accept: "application/json" }, undefined, TIMEOUT_MS);
  let body = {};
  try {
    body = JSON.parse(res.text);
  } catch {
    /* 非 JSON */
  }
  if (!(res.status >= 200 && res.status < 300) || typeof body.access_token !== "string") {
    const msg = body.error_description || body.message || res.text.slice(0, 200);
    throw new Error(`换取 access_token 失败：HTTP ${res.status} - ${msg}`);
  }
  const now = Date.now();
  cachedToken = {
    access_token: body.access_token,
    expires_at: now + (Number(body.expires_in) || 3600) * 1000,
  };
  saveTokenCache(cachedToken);
  return cachedToken.access_token;
}

async function apiPost(apiPath, payload, retry = true) {
  const token = await getToken();
  const res = await requestRaw(
    "POST",
    API_BASE + apiPath,
    {
      Accept: "application/json",
      "Content-Type": "application/json",
      Authorization: "Bearer " + token,
    },
    JSON.stringify(payload),
    TIMEOUT_MS
  );
  if (res.status === 401 && retry) {
    await getToken(true); // 网关偶发对刚签发的 token 返回 401，强制刷新后重试一次
    return apiPost(apiPath, payload, false);
  }
  let body;
  try {
    body = JSON.parse(res.text);
  } catch {
    throw new Error(`非 JSON 响应（HTTP ${res.status}）：${res.text.slice(0, 200)}`);
  }
  return { status: res.status, body, bytes: Buffer.byteLength(res.text) };
}

/* --------------------------------------------------------------- 业务接口 */

/**
 * 按矩形区域拉最新 AIS。
 * @param {{latTop:number, lonLeft:number, latBottom:number, lonRight:number}} box
 * @param {number} withinHours AIS 最后更新窗口（小时），默认 6
 * @returns {Promise<{rows:Array, ms:number, bytes:number}>}
 */
async function regionAis(box, withinHours = 6) {
  const payload = {
    lastUpdateWithinHour: withinHours,
    region: {
      regionType: "rectangle",
      leftTop: { lon: box.lonLeft, lat: box.latTop },
      rightBottom: { lon: box.lonRight, lat: box.latBottom },
    },
  };
  const t0 = Date.now();
  const r = await apiPost("/v1/mkt/ais/region", payload);
  const ms = Date.now() - t0;
  if (!r.body || r.body.success !== true) {
    const code = (r.body && r.body.code) || "UNKNOWN";
    const msg = (r.body && r.body.message) || JSON.stringify(r.body).slice(0, 200);
    const err = new Error(`${code}: ${msg}`);
    err.code = code;
    throw err;
  }
  return { rows: r.body.data || [], ms, bytes: r.bytes };
}

/** 单船档案（点选浮窗用）：mmsi -> 名称/类型/尺寸/目的港/ETA */
async function vesselDetail(mmsi) {
  const token = await getToken();
  const url = `${API_BASE}/v1/mkt/vessels/detail/mmsi?mmsi=${encodeURIComponent(mmsi)}`;
  const res = await requestRaw("GET", url, { Accept: "application/json", Authorization: "Bearer " + token }, undefined, TIMEOUT_MS);
  try {
    return JSON.parse(res.text);
  } catch {
    return { success: false, message: `非 JSON（HTTP ${res.status}）` };
  }
}

module.exports = { regionAis, vesselDetail, getToken, computePrintId, readUid };
