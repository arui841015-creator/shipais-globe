# SHIPAIS Relay（局域网数据中继）

设备端只拉一段定长二进制；港口、船型、去重、脏值过滤、瓦片切分全在这里做完。

## 为什么必须有中继

船视宝（VOC）是唯一能批量取船的来源，但它有一条硬限制：

> `POST /v1/mkt/ais/region` 单次区域面积 **≤ 10000 平方海里**（实测 51,740 被拒、11,610 被拒、9,293 通过）。

10000 nm² ≈ 100×100 海里。而屏幕上 L3 档（14° 跨度）视野约 **55 万 nm²**，差 55 倍。
所以设备不可能直接对 VOC 一次拉完一个视野 —— 必须由中继切瓦片、并发拉、合并后压缩下发。

另外实测确认：`mmsiList` 是**区域内交集**，不能跨区域指定。
（霍尔木兹的框 + 鹿特丹的 3 个 MMSI，只返回了区内那 1 艘。）

## 启动

```bash
# 普通启动
node relay/server.js

# 预热霍尔木兹 + 开热点轮播（推荐）
node relay/server.js --warm

# 指定端口
node relay/server.js --port 8765
```

启动后监听 `0.0.0.0:8765`，设备与电脑需在同一 Wi-Fi。

## 常驻运行（推荐，设备要求中继一直在）

`node relay/server.js` 是前台进程，终端一关就没了。日常请用守护脚本：

```bash
python tools/relay_svc.py start      # 隐藏窗口常驻，node 挂了自动重拉
python tools/relay_svc.py status     # pid / 端口 / 版本 / 快照状态（退出码 0 = 健康）
python tools/relay_svc.py logs -n 60 # 看最近日志（relay/logs/relay-YYYYMMDD.log）
python tools/relay_svc.py stop
python tools/relay_svc.py autostart on   # 开机（登录）自启，撤：autostart off
```

默认以「先实时、失败 12 次自动切快照」模式启动（`RELAY_AUTO_OFFLINE=1`）；
要强制实时加 `--no-auto-offline`，强制快照加 `--offline`，预热加 `--warm`。

几个约束：

- **本机 `schtasks.exe` / `wmic.exe` 在安全策略黑名单里**，所以自启走
  「启动」文件夹里的 `SHIPAIS Relay.cmd`（可随时删除），不用计划任务；
- 本机开着系统代理时，用 `curl http://127.0.0.1:8765/health` 会拿到代理的
  `502 upstream connect failed` —— 那是代理在替你做 DNS/转发，不是中继挂了。
  脚本已绕过代理直连；手工验证请加 `curl --noproxy '*'`；
- 防火墙需放通 node.exe 的入站 `UDP 8766`（发现）与 `TCP 8765`（取数），
  否则设备日志里会看到 `host=-:8765`（发现不到中继）。

## 端点

| 方法 | 路径 | 说明 |
|---|---|---|
| GET | `/health` | 服务状态、缓存瓦片数、VOC 调用数、热点进度 |
| GET | `/ships?lat=&lon=&span=` | **主端点**：视野内船舶，返回二进制 |
| GET | `/ships?...&preset=watch` | 只返回油轮+渔船 |
| GET | `/ships?...&types=80-89,30` | 自定义船型过滤 |
| GET | `/ships?...&sync=4` | 调整首屏同步等待的瓦片数（越小越快越稀） |
| GET | `/vessel?mmsi=` | 单船档案（点选浮窗用）：中英文名、类型、尺寸、DWT、建造年月、船东 |
| GET | `/tiles?lat=&lon=&span=` | 调试：瓦片清单与缓存命中情况 |
| GET | `/all` | 所有已缓存海域的船合并（全球档用） |

### 船型预设

| preset | 含义 | 覆盖 AIS 类型码 |
|---|---|---|
| `watch` | 本项目关注的两类 | 30（渔船）、80-89（油轮） |
| `trade` | 完整航运图景 | 30、60-69、70-79、80-89 |
| `all` | 不过滤 | 全部 |

## 关键设计：渐进填充

14° 视野需要 **119 片**瓦片，50° 需要 **1292 片** —— 同步拉完不可能（每片约 0.5-2 秒）。

所以 `/ships` 的返回策略是：

1. **首屏**：只同步等最靠近视野中心的 `sync` 片（默认 6 片），约 0.8-2 秒返回
2. **其余**：全部丢进后台队列，以 220ms/片的节奏慢慢补齐，不阻塞响应
3. **后续请求**：命中的瓦片直接返回（实测 1-4ms），覆盖自动变密

响应头 `X-Tiles: 8/119` 就是"已有 8 片 / 共需 119 片"。
`X-Queued` 是后台还剩多少片要补。

**设备端应据此显示"正在加载 N%"**，否则用户会把"还没拉完"误认为"这里没船"。

## 全球档怎么来

物理上无法一次拉全球（需要 13,992 片）。靠两件事叠加：

1. 用户拖到哪里就拉哪里（`/ships`）
2. 中继空闲时**轮播全球 42 个主要航道/港口**（`relay/hotspots.js`），把数据池慢慢铺满

实测 2 分钟扫了 17 站、28 片瓦片，就积累了 **24,864 艘**（油轮 3,393 / 渔船 8,541）。
跑满一轮（55 站，约 3 分钟）覆盖更全。

## 配置（环境变量）

| 变量 | 默认 | 说明 |
|---|---|---|
| `RELAY_PORT` | 8765 | 监听端口 |
| `RELAY_WITHIN_H` | 1 | AIS 时间窗（小时）。实测 1h=206 艘 / 6h=233 艘，1 小时只少 12% 但能滤掉大量僵尸船 |
| `RELAY_CONC` | 6 | 同时打 VOC 的并发数（实测 6 并发无限制报错） |
| `RELAY_SYNC` | 6 | 首屏同步等待瓦片数 |
| `RELAY_BUDGET` | 5000 | 单次视野请求最长等待（ms） |
| `RELAY_TTL` | 90000 | 瓦片新鲜期（ms） |
| `RELAY_SPOT` | 1 | 热点轮播开关（`0` 关闭） |
| `RELAY_SPOT_GAP` | 3000 | 轮播间隔（ms） |

## 实测数据（2026-11-24）

| 场景 | 结果 |
|---|---|
| 霍尔木兹 1.6°×1.8° | 233 艘（6h 窗口）/ 206 艘（1h 窗口），124 KB JSON |
| 鹿特丹 1.4°×0.8° | **2,446 艘**，1.29 MB JSON |
| 新加坡 0.4°×0.3° | **1,859 艘** |
| 洛杉矶 1.5°×0.9° | 1,104 艘（其中游艇 533、帆船 205） |
| 二进制约 | **每艘 20 字节**（1994 艘 = 39.9 KB，原始 JSON 需 1 MB+） |
| 缓存命中延迟 | 1-4 ms |
| 冷视野首屏 | 791 ms（6 片同步） |
| 5 并发 | 全部成功，无限流 |
| 157 次连续调用 | 0 失败 |

## 数据质量（已在中继里处理）

| 问题 | 处理 |
|---|---|
| `sog = 102.3` 表示不可用 | 过滤为 null（`0xFFFF`） |
| `cog ≥ 360`、`hdg = 511` 占位 | 过滤为 null |
| `lat=0, lon=0` 空值 | 整条丢弃 |
| 同 MMSI 重复 | 保留 `postime` 最新的那条 |
| 船型是字符串数字（`"80"`） | 解析为 uint8 |
| `status` 可能是 null | 存 `0xFF` |
| 档案接口字段名与 AIS 不同 | 用 `nameCn`/`nameEn`/`vesselTypeNameCn`/`width`/`buildYearMonth` |

## 鉴权

ftprint 指纹模式，**无需手工配置**：

```
uid     = ~/.workbuddy/settings.json 的 claw.legacyOwnerUid
printId = uid 去连字符后的 32 位，自身拼接一次 → 64 位
token   = POST https://svc.data.myvessel.cn/mda/oauth/tk/ftprint?printId=<printId>
```

token 缓存在 `relay/.token.json`（已 gitignore），提前 60 秒续签。

## 文件

```
relay/
  voc.js        鉴权 + 区域查询 + 单船档案
  tiles.js      视野 → 瓦片切分（面积恒定 7056 nm²）
  codec.js      二进制编解码（32B 头 + 20B/艘）
  hotspots.js   全球 42 个热点与轮播序列
  server.js     HTTP 服务、缓存、并发闸、后台补齐
  .token.json   token 缓存（gitignore）
```
