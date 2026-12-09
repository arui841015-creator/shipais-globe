# 设备端：配网 + 数据链路 + 交互

这份文档对应 2026-11-26 这一版固件（真机上第一次「联网看到船」，并把配网、
拉数、叠加、拖动、点船全部在局域网里验完）。

## 1. 配网（移植自 VibecodingPet 派生工程）

平台层与界面层**整段复用**了 `L:\AI\Workbuddybox\gucangpaishengAPPxiaozhi`
（同一块 SDGOODS 圆屏硬件）的配网实现，只改了「关页回哪里」一处：

| 文件 | 来源 | 改动 |
|---|---|---|
| `components/sdgoods_board/include/sdgoods_wifi.h` | 派生工程 | 原样复制（scan/connect/autoconnect/forget/state 等接口） |
| `components/sdgoods_board/src/sdgoods_wifi.c` | 派生工程 | 原样复制（事件回调、退避重连、NVS 记忆、8.5dBm 限功率、射频按需点火） |
| `main/apps/ui_wifi_page.c/.h` | 派生工程 | 只把 `ui_nav_back()` 换成 `ui_shipais_start()` |

界面上：**点底部状态胶囊**进入配网页 → 列表（信号柱 / 锁）→ 密码页（字母 / 大号数字 / 符号三套键盘）→ 状态页（连接中 / 已连接显示 IP / 失败给原因码人话）。
已连接时列表页顶部显示绿字 `Connected 192.168.1.57`。

为什么不在 `main` 里自己写一套：这些坑已经在派生工程里踩完了，且**平台层的
`sdgoods_wifi.h` 本来就承诺了这个边界**（界面不认识 `esp_wifi`，也不碰 NVS）。
复用后本工程零射频代码。

字体依赖：数字键盘用 `lv_font_montserrat_24/28`，已在 `sdkconfig` 打开；
中文键面走 `cn_font_14`（平台已带）。

### 1.1 开机自动回连：三个必须记住的坑

参考工程是在 `main.c` 里紧跟 `sdgoods_wifi_init()` 调 `sdgoods_wifi_autoconnect()`。
本工程一开始照抄，结果**每次开机都连不上**（凭据明明是对的）。真机日志：

```
I (1293) sdgoods_wifi: saved network: 'CU_JNS2R18 2.4G'
I (1333) sdgoods_wifi: radio up                 ← init 里有凭据就点火
I (4293) sdgoods_wifi: connecting to '... (secured)
W (5313) sdgoods_wifi: connect failed: auth/handshake (reason=2)   ← 第一次必失败
W (5313) sdgoods_wifi: will retry '...' in 60 s (slow re-arm, radio parks)
I (10963) sdgoods_wifi: radio up                ← 第二次（connect 自己点火）
I (11043) sdgoods_wifi: sta associated, waiting for ip               ← 70ms 就关联上了
```

结论与做法（都在 `main/apps/ui_shipais.c` 的 `wifi_autoconnect_tick()` 里）：

1. **不要**在 `main.c` 里回连。射频在 init 里 `esp_wifi_start()` 之后**隔几秒**
   再 `esp_wifi_connect()`，第一次关联必以 `reason=2 (AUTH_EXPIRE)` 失败，而平台把
   2 归类为「凭据/握手错」⇒ 直接判 FAILED 并进 60 秒慢通道（中间还熄火省电）。
2. 应用启动时先 `sdgoods_wifi_radio_hold(false)` 把 init 点的火关掉，让
   `sdgoods_wifi_autoconnect()` 里的 `connect()` **自己紧邻着点火** —— 这条路径
   70 ms 内就能 associate。改完后开机 → 见到船：**约 10 秒**（此前 30 秒以上）。
3. 保险起见再加一层「失败快重试」：FAILED 时每 3 s 重试一次，最多 8 次；
   次数用尽就交回平台慢通道（密码真错时不会 3 秒一次地空转射频）。

实测时序（`serial_capture.py`，复位后）：
`1.37s radio down → 4.83s 点火并 connect → 4.95s associated → 8.66s got ip → 9.87s 2048 艘船`。

### 1.2 「按电源键返回」需要自己注册钩子

配网页底部写着 `Power key to go back`，但平台默认的短按动作是**熄屏 + 深度睡眠**。
参考工程在 `ui_home.c` 里注册了 `ui_app_power_short_handler()`，移植时漏了 ——
于是电源键会把设备睡过去。本工程在 `ui_shipais.c` 注册同名钩子，做「一级一级返回」：

| 当前状态 | 短按结果 |
|---|---|
| 浮窗打开 | 关浮窗（并清掉选中环） |
| 配网页在前台 | 关配网页，回地球仪 |
| 地球仪主页 | 返回 `false`，交回平台（熄屏 + 深睡，设备唯一省电入口） |

## 2. 中继地址：UDP 广播发现（不用手输 IP）

```
设备  255.255.255.255:8766  "SHIPAIS-DISCOVER 1"
中继  → 设备（源地址即中继 IP）  "SHIPAIS-RELAY 1 8765"
设备  记住 IP:port（NVS namespace shipais_net/host），下次开机直接用
```

- 同时向「全局广播」和「子网广播」各发一次（有些 AP 不转发 255.255.255.255）。
- 3 秒没发现就重试；HTTP 打开失败会把 host 标记为未知，下一轮重新发现。
- 中继侧实现见 `relay/server.js` 的「UDP 自动发现」段（`RELAY_DISCO_PORT`，默认 8766）。
- 真机实测：拿到 IP 后 **400 ms** 就完成发现（`relay discovered: 192.168.1.5:8765`）。

### 2.1 坑：`reuseAddr` 会让中继「假成功」绑定，设备永远 NO RELAY

node `dgram` 建 socket 时**不能用 `reuseAddr: true`**。Windows 的 `SO_REUSEADDR` 允许第二个进程
也「成功」绑定同一个 UDP 端口，但报文只投给其中一个 —— 现象是：

- 中继日志明明打印了 `UDP 发现端口 8766`（bind 回调确实被调用）；
- `curl /health` 正常、TCP 8765 正常取数；
- 设备开机就显示 `NO RELAY`，`i` 命令回 `online=0 host=-:8765`；
- 最迷惑的一点：**重启中继前后行为不一致**（旧实例残留时新实例绑了个聋子）。

现在改 `reuseAddr: false`，冲突会直接报 `EADDRINUSE` 并提示「旧实例没退干净」。
自测一条命令就能验：
`python -c "import socket;s=socket.socket(2,2);s.settimeout(3);s.sendto(b'SHIPAIS-DISCOVER 1',('127.0.0.1',8766));print(s.recvfrom(256)[0])"`

## 3. 船位：二进制，不做 JSON

`GET /ships?lat&lon&span&sync=6&max=2048` → 32B 头 + N×20B（见 `docs/RELAY-PROTOCOL.md`）。

设备端要点（`main/apps/shipais_net.c`）：

| 项 | 值 / 做法 |
|---|---|
| 接收缓冲 | **160 KB PSRAM**（50° 视野实测可达 5,200 艘 / 105 KB） |
| 解析后缓冲 | 双缓冲 2×2048×20B（PSRAM），写完在临界区切指针 → UI 永远看到自洽快照 |
| 请求去抖 | 800 ms 合并 + 1.2 s 最小间隔；拖动松手才请求，拖动过程不请求 |
| 保温刷新 | 静止时刷新；**间隔自适应**：瓦片没填满 2.5 s，填满后 60 s |
| 上限 | 请求带 `max=2048`；中继按「油轮 > 货船 > 渔船 > 客船 > 其他，同级取新」裁剪 |
| 覆盖进度 | **读回包协议头** `tilesTotal(u16@12) / tilesReady(u16@14)` |
| 在线判定 | 最近一次取数成功，且未超过 2 个刷新周期；取数失败立刻置离线 |

两个踩过的坑：

- **别用 HTTP 响应头 `X-Tiles`**：设备侧 `esp_http_client_get_header()` 拿不到值，
  `cov` 恒为 0，状态栏一直显示 `2048+ SHIPS 0%`。协议头里本来就有这两个字段，
  直接读 12/14 字节偏移，少一次字符串解析也少一处跨层耦合。
- **在线判定的阈值必须大于刷新周期**：原来写「15 s 没取到数就判离线」，而保温刷新
  是 60 s 一次 ⇒ 每个周期有 45 秒把在线判成离线，状态栏在 `N SHIPS` 与
  `NO RELAY` 之间反复横跳（截图复现过）。
- 中继侧的 `tilesTotal` 分母用「实际纳入考虑的瓦片数(≤ maxTiles=240)」，
  不是全视野瓦片数（50° 视野是 1295 片）——否则进度永远只有 0~18%，看着像没数据。

状态栏文案：船数到标记上限时显示 `2048+ SHIPS`（`+` = 装不下了，不是正好 2048 艘）；
瓦片进度 < 90% 时附带百分比（`1234 SHIPS 18%`），填满后只留船数。

> ⚠️ 协议里的魔数是 u32 **小端**写出去的，实际字节是 `S I A S`；文档写作 "SAIS"。
> 设备端两种拼法都认（`shipais_net.c`），避免以后中继改字节序时静默不认。

### 3.1 数据源不可用：离线快照回放

船视宝（VOC）的 ftprint 鉴权端点是**单点依赖**：

```
POST https://svc.data.myvessel.cn/mda/oauth/tk/ftprint?printId=<64位>
```

2026-11-26 实测该路径被其 WAF 直接拦掉（`Server: Tengine`，
`405 访问请求已被安全策略阻断`）——**带不带 printId、POST 还是 GET、带不带浏览器 UA/Referer
都是 405**。同一时刻 `/sdc/v1/mkt/ais/region` 无 token 返回的是正常的 `401 请求未授权`，
站点根 200，说明不是 IP/账号被封，而是该鉴权路径的规则变了。token 一旦过期，
中继就再也换不到新 token，整条链路归零。

中继为此提供了离线回放，**协议完全一致，设备端无需任何改动**（只是置 stale 位）：

```bash
node relay/server.js --offline            # 强制走本地快照
RELAY_AUTO_OFFLINE=1 node relay/server.js # VOC 连续失败 12 次后自动接管
RELAY_SNAPSHOT=/path/to/ships.json        # 指定快照文件（默认 docs/preview/ships_global.json）
```

- 快照来源：`docs/preview/ships_global.json`（25 661 艘，含 mmsi/经纬度/航速航向/类型）。
- 裁剪：按球冠半径 `span/2 + 1°` 过滤，再按「油轮 > 货船 > 渔船 > 客船 > 其他」截到 `max`。
- 时间戳：回放时把 `postime` 打成「2 分钟前」，否则 `age=255` 会让设备把所有船画成灰点。
  ⚠️ 这个时间戳必须**每次请求现打**，不能在载入快照时算一次：中继连续跑过 20 分钟后，
  写死的时间戳会让全部船越过「20 分钟」阈值，设备端按规定只画淡点 —— 症状是
  「状态栏还写着 1540 SHIPS，屏幕上一条船都没有」（本轮实际踩到，靠 `age15` 全是 8
  才定位到是中继侧问题）。
- **必须诚实标注**：快照包里 flags.bit1 恒置位，设备端状态栏显示 `1540 SHIPS SNAP`。

配套还修了一个真实缺陷：`fetchTile` 失败时原来会
`cache.set(key, {rows: [], ok: false})`，**一次网络抖动就把整片海域抹空**。现在失败只记录
`failAt`，保留上一次成功的 `rows` —— 中继短暂抖动不该让屏幕上 2000 艘船瞬间全没。

## 4. 船位叠加：投影在光栅化器里做

`main/apps/shipais_globe.c` 的 `overlay_draw()`：

- 建标记时把 `(lat,lon)` 一次性转成**地球系单位向量**，并额外存「航向前方 0.4°」的点；
- 每帧只做绕 Y / 绕 X 两次旋转（纯乘加，**没有 sin/cos**），2000 条 < 1 ms；
- 屏幕航向 = 两个投影点的差分方向（比直接用 COG 正确：球面弯曲会带来视觉旋转），
  结果存成 Q10 单位向量，绘制图标时连 `cos/sin` 都省了；
- **图标分级**：随缩放档位从 5 px 长到 10 px（`ICON[]`，见 4.1）；
- **配色即船型**：9 组色相（油轮橙红 / 货船天蓝 / 客船紫 / 渔船嫩绿 / 高速船青 /
  拖轮金黄 / 帆船粉 / 公务白 / 其他银灰），一律带 1 px 深色描边；
- **拥挤聚合**：按 `nose+tail+2` px 的格子分组（12~17 px）；格内 1 条画正常图标，
  ≥2 条画一个**团簇圆盘**（半径 3→8 px 随条数增长），≥100 条再在圆盘上方标条数；
- 数据年龄 >5 min 转淡（保留色相），>20 min 只留一个淡点且不可点；
- 每帧把屏幕坐标缓存下来，**点击命中就是在这份缓存上做最近邻反查**（18 px 半径，
  同距优先航行中的船，且只认真的画出来了的船 —— 团簇按它的代表船响应）。

### 4.1 为什么是「聚合」而不是「去重」

先看实测数字（默认 50° 档，中继离线快照 1540 条船）：

| 事实 | 数字 |
|---|---|
| 1° 经度在屏幕上 | ≈ 6.9 px |
| 1540 条船落在多少个**不同像素**上 | **213 个** |
| 富士拉锚地最挤的一格 | **79 条同一个像素** |
| 按 16 px 最小间距丢弃后剩几个图标 | **6~8 个** |

结论很直接：两条相距 0.3 n mile 的锚泊船只差 **0.03 px**，
所以「按最小间距丢弃」在真实数据上会把 1540 条船丢成 7 个图标，
屏幕空得像坏了；而「每条都画」又叠成一团墨 —— 这就是用户看到的「糊成一团」。

聚合把两件事分开：**看得清**（开阔水域的格子只有 1 条，画 11~15 px 的箭头/圆点）
与**知道那里有多少**（锚地画圆盘 + 条数）。放大后格子里的条数变少，
自然散成单船图标。

`ICON[]` 档位与 `SPAN_LEVELS[]` 一一对应，改档位表时两边要同时改。

**标签避让**：≥100 条的簇才标数字，且按条数从大到小落位，撞到已占矩形（含 4 px
间隙）就跳过 —— 不这么做时，9° 档霍尔木兹一带三个大簇会叠成「153 264 147」一坨。
数字用 5×7 点阵 ×2（每字 12×14 px），不用 3×5：3×5 在 1.8 寸屏上 3 与 8、5 与 S
分不出来（实拍确认）。


## 5. 交互

| 动作 | 行为 |
|---|---|
| 单指拖动 | 转球（3×3 块降级渲染，松手补一帧全分辨率并重新取数） |
| 轻点一次 | 点中船弹浮窗；点空白无动作（避免与双击打架） |
| 双击 | 放大一级：50° → 28° → 16° → 9°（共 4 级） |
| 三击 | 缩小一级，最低回 180° 全球总览；连续三击可逐级缩回 |
| 点船 | 高亮环 + 浮窗（船名 / 类型 / 船旗 / 速度 + 航行状态 / 数据年龄 + 船长） |
| 再点任意处 | 关浮窗 |
| 点底部胶囊 | 进配网页 |
| 电源键短按 | 见 1.2：关浮窗 / 关配网页 / 主页才交给平台 |
| 顶部下滑 | 平台控制中心 |

点按动作**不在 `RELEASED` 里直接执行**：LVGL 8 不开 double-click 定时器，
单点 / 双击 / 三击只能自己攒 —— 每次点按把计数 +1 并重置 300 ms 定时器，
到点才分发（1 次＝点船，2 次＝放大，≥3 次＝缩小）。
代价是点船多 300 ms 延迟，换来的是「双击放大」不会顺带误选一条船。

⚠️ **`RELEASED` 里绝不能补画全分辨率帧**：整帧渲染实测 285~300 ms，
而双击的第二下通常在 150~250 ms 后就按下 —— 一次同步重绘会把第二、三击整段吞掉，
表现出来就是「双击偶尔不放大、三击反而放大一级」。点按没有拖动时画面本来就是
全分辨率的（只有 `PRESSING` 里产生位移才降级 3×3），所以点按分支不重绘是安全的；
只有拖动结束才补那一帧。

缩放档位的上限受陆地掩膜分辨率限制：`geo_mask.bin` 是 0.176°/px，
9° 档时一个掩膜像素已经摊到屏幕 6~7 px，再往深就只有模糊色块。
需要更深的话，`main/assets/coast.bin`（矢量海岸线，已生成但未接渲染器）是现成的下一步。

浮窗先显示 MMSI 与实时字段，`/vessel` 档案回来后再补船名与船长（异步，不卡界面）。

### 5.1 🔴 画布必须声明「有意交互」

`sdgoods_app_shell_bind()` 会对整棵树做手势规范化（`sdgoods_tap_normalize`），
规则是「`lv_canvas` 一律当装饰物，清掉 CLICKABLE 让触摸穿透」。而本工程的地球
**就是那块 canvas** —— 漏了 `sdgoods_tap_keep_interactive(s_canvas)` 的后果是：

- 真机上手怎么划球都不动；
- 连合成手势也收不到（日志只有 `synth: 6 frames`，一次 `globe: render` 都没有）。

### 5.2 浮窗文案为什么用英文类型

本工程的字体是**按源码字符集生成的子集字体**（`tools/gen_fonts.py` 扫源码），
运行期才出现的中文（VOC 的 `typeName`/`subType`，如「特种船」「干散货」）没有字形，
屏上就是方框 —— 实测「船」(U+8239) 就不在 `cn_font_14/16` 与 `si_yuan_black_*` 里。
所以浮窗的类型用本地 AIS 类型码映射（`type_text()`），英文、必然有字。
要改成中文类型：先把这些字加进 `gen_fonts.py` 的字符集再重新生成字体。

## 6. 无触摸调试：串口命令

`main/apps/shipais_dbg.c` 覆盖了平台的弱符号 `sdgoods_console_ext_cmd`：

| 字符 | 作用 |
|---|---|
| `w` | 打开配网页 |
| `b` | 配网页返回上一级 |
| `i` | 打印 wifi 状态 / IP / 中继地址 / 船数 / 瓦片进度 |
| `d` | 合成拖动 60 px（转球） |
| `t` | 点屏幕中心（船群中心，通常弹浮窗） |
| `y` | 点左下角空白海面（单点已不切档，应无动作） |
| `z` | 连点两次（双击）→ 放大一级 |
| `Z` | 连点三次（三击）→ 缩小一级 |
| `h` | 选中当前视野第一艘可见船（弹浮窗）。**标记为空时每 400ms 重试，最多 16s** —— 冷启动到首包上屏要 10~14s，固定延迟必撞空窗 |
| `1`~`5` | 直接跳到第 0~4 档（`5` = 最深 9°）。存在理由：每次开串口都会复位芯片，连击攒出来的档位在截屏前就回默认，逐档核对画面需要一个确定性入口 |
| `P` | 模拟电源键短按（生产路径，投递到 LVGL 线程执行） |
| `W` + `HEX("<ssid>\t<pass>")` + `#` | 串口配网（免触摸） |

主机侧脚本：`tools/shipais_cli.py`（`cmd` / `prov` 两个子命令，`--watch N` 可继续读日志）。

⚠️ 两个必须知道的约束：

1. **覆盖弱符号 = 平台命令表整个消失**。`sdgoods_console.c` 里的 `1`..`9` 合成手势、
   `P`（模拟电源键）、`p`（深睡）、`C/D/B`（控制中心分页）都在那张弱符号表里，
   一旦被应用覆盖就全部不可用 —— 需要用哪个就自己补一个。`R`（重启）、`s`（截屏）、
   `?`（能力查询）在平台的分发层，不受影响。
2. **串口协议只能传可打印 ASCII**。分发层只把 `b >= 32 && b < 127` 交给应用钩子，
   `TAB(9)` / `LF(10)` / `CR(13)` 在分发层就被丢掉。所以配网不能用
   `"ssid<TAB>pass\n"` 的行协议（永远等不到换行，且**日志里连 warn 都没有**），
   改成「十六进制负载 + `#` 结束」：载荷只含 `0-9A-F`，结束符不会冲突。

## 7. 本机联调步骤

中继必须**一直在**（设备随时可能连上来）。日常用 `tools/relay_svc.py` 而不是直接
`node relay/server.js`：它是守护进程，node 异常退出会退避重拉，日志按天落在
`relay/logs/`，`status` 的退出码可直接给脚本判断健康。

三个本机特有的坑，踩过一次就不用再踩：

1. **`schtasks.exe` / `wmic.exe` 在安全策略黑名单里** —— 不能注册计划任务，
   自启改成「启动」文件夹里的 `SHIPAIS Relay.cmd`（`autostart on/off` 负责增删）；
2. **系统代理会让 `curl 127.0.0.1:8765` 返回 502 `upstream connect failed`** ——
   这是代理在替你转发，不是中继挂了；手工验证要加 `--noproxy '*'`；
3. **防火墙不放通 node.exe 的入站 `UDP 8766`**，设备发现不到中继，
   日志表现为 `host=-:8765`（广播发出去了、回包被拦）。

```bash
# 1) 起中继（隐藏窗口常驻，node 挂了自动重拉）
python tools/relay_svc.py start --warm
python tools/relay_svc.py status          # 退出码 0 = 健康；打印版本 / 端口 / 快照状态

# 2) 烧录
python tools/idfrun.py -B build_shipais -p COM28 flash

# 3) 配网（免触摸；cred.txt = 两行：SSID / 密码，已在 .gitignore 里）
python tools/shipais_cli.py -p COM28 prov --from-file cred.txt --watch 20

# 4) 看状态
python tools/shipais_cli.py -p COM28 cmd i --watch 8

# 5) 交互自检 + 截屏（--settle 让联网/首帧数据落地，--pre 切页后再截）
python tools/screenshot_recv.py -p COM28 -t --settle 16 -o screenshot/globe_ships.jpg
python tools/screenshot_recv.py -p COM28 --pre d --wait 8 --settle 16 -o screenshot/drag60.jpg
python tools/screenshot_recv.py -p COM28 --pre y --wait 8 --settle 16 -o screenshot/span180.jpg
python tools/screenshot_recv.py -p COM28 --pre h --wait 6 --settle 22 -o screenshot/popup.jpg
python tools/screenshot_recv.py -p COM28 --pre w --wait 6 --settle 20 -o screenshot/wifi_connected.jpg
python tools/screenshot_recv.py -p COM28 --pre wP --wait 8 --settle 20 -o screenshot/power_back.jpg
```

### 7.1 🔴 串口工具的两个通用坑（所有脚本都踩过）

1. **不要碰 DTR/RTS**。这块 USB-Serial/JTAG 上，`open()` 之后再给 `dtr`/`rts`
   赋值（哪怕赋 `True`/`False`）都会产生电平跳变 ⇒ `rst:0x15 USB_UART_CHIP_RESET`。
   于是「截当前屏」变成「截开机首屏」（每次 MD5 完全一样），「发命令」变成
   「字符落在 bootloader 阶段被丢掉」。
2. **关句柄也会复位芯片**。所以「上一次脚本刚跑完」= 「芯片刚开始重启」。
   发命令/截屏前必须先等控制台就绪（看到 `bsp-console: ready`，或串口安静 0.9 s），
   否则命令必丢。三个脚本都已按这个口径实现（`wait_console()` / `wait_console_ready()`）。

PC 侧还可以不开板子先验数据与投影：
`python tools/ships_preview.py <回包文件> --lat 26.6 --lon 56.5 --span 50`
（用中继真实回包，复算与固件完全相同的正交投影）。
