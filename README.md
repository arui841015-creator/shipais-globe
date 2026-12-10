[![中文](https://img.shields.io/badge/lang-中文-red)](README.md) [![English](https://img.shields.io/badge/lang-English-blue)](README_EN.md)

# SHIPAIS · 圆屏船舶瞭望

[![Build](https://github.com/arui841015-creator/shipais-globe/actions/workflows/build.yml/badge.svg)](https://github.com/arui841015-creator/shipais-globe/actions/workflows/build.yml)
[![License: Apache-2.0](https://img.shields.io/badge/license-Apache--2.0-blue.svg)](LICENSE)
[![Version](https://img.shields.io/badge/version-1.0.1-green.svg)](CHANGELOG.md)

> 一块 360×360 圆屏 ESP32-S3 开发板上的 **AIS 船舶瞭望仪**：全球船位铺在球面地球仪上，
> 拖动转球、五档缩放、密集锚地自动聚合计数、点船查档案。数据来自船视宝（VOC）AIS 平台，
> 由一台局域网中继切瓦片、并发拉取、压缩成 **20 字节/艘** 下发。

| 真机 · 霍尔木兹 50° | 放大到 16° · 单船可点 | 点选浮窗 |
|---|---|---|
| ![全球船位](screenshot/globe_ships.jpg) | ![港区船位](screenshot/globe-l2-hormuz.jpg) | ![浮窗](screenshot/popup.jpg) |

---

## 它是什么

一个完整的、可编译可烧录的固件工程 + 配套数据中继，不是 demo：

| 能力 | 说明 |
|---|---|
| 球面渲染 | 全整数定点管线，热路径无 `sin/cos`；360×360 全帧 **285~300ms**，拖动时 3×3 块降级、松手补全分辨率帧 |
| 五档缩放 | 180° → 50° → 28° → 16° → 9°；双击逐级放大、三击逐级缩回 |
| 密集区聚合 | 按 12~17px 格子聚合：1 条画船型箭头、≥2 条画团簇圆盘（半径随条数 3→8px）、≥100 条标条数 |
| 船型配色 | 9 组色相（油轮/货船/客船/渔船/高速船/拖轮/帆船/公务/其他），带 1px 深色描边 |
| 点选浮窗 | 18px 最近邻命中，显示船名/类型/船旗/速度/航行状态/数据年龄/船长 |
| 数据链路 | 中继瓦片化拉取 + 渐进填充（首屏同步 6 片，其余 220ms/片后台补齐），设备侧双缓冲 2×2048 艘 |
| 离线兜底 | VOC 不可用时中继自动回放本地快照，设备状态栏诚实标注 `SNAP` |
| 串口调试 | 免触摸注入手势、配网、截屏；`i` 一条命令看全链路状态 |

```
① 设备固件（ESP32-S3 圆屏） ──WiFi──▶ ② 局域网中继（node） ──HTTPS──▶ ③ 船视宝 VOC
```

**为什么必须有中继**：VOC 单次区域查询面积上限 10000 平方海里，而 16° 视野约 55 万 nm²，
差 55 倍 —— 设备不可能一次拉完，必须由中继切瓦片（7056 nm²/片）、并发拉、合并后压缩下发。

---

## 硬件

本项目在一台 **360×360 圆屏 ESP32-S3 开发板**上完成全部真机验证：

| 部件 | 规格 |
|---|---|
| 主控 | ESP32-S3（双核 Xtensa LX7，8MB Octal PSRAM） |
| 存储 | 16MB+ Flash |
| 显示屏 | 360×360 圆形 IPS，ST77916 驱动，QSPI，RGB565 |
| 触摸 | CST816 电容触摸（I2C） |
| 接口 | 原生 USB-Serial/JTAG（烧录 + 串口 + 截屏，免 USB-TTL） |
| 无线 | 2.4GHz WiFi（**不支持 5GHz**） |

> **想买同款硬件**：淘宝搜索 **「谷仓开发板」** 或 **「AI李探长」** 即可找到。
> 圆屏的四角会被物理裁掉，所以所有 UI 必须落在圆内安全矩形（`bd_ui.h` 里的
> `BD_UI_SAFE_*` 栅格常量），这点和方屏完全不同。

### 用 Vibecoding 换到别的硬件

整套工程是**用 AI 编程助手（Vibecoding）对话式开发**出来的，也按同样方式移植：
所有与板子绑定的代码集中在 `components/bd_board/`（约 20 个 `.c` + `board_pins.h`），
上层应用（`main/`）只依赖 `bd_*.h` 这组接口，不认识任何具体型号。

换主控 / 换屏 / 换触摸时，只需要让 AI 改这一层：

```
读 components/bd_board/ 与 docs/DEVICE-NET.md，把板级层适配到 <你的硬件>：
主控 <型号>、屏幕 <型号+接口>、触摸 <型号>。保持 bd_*.h 的接口不变，
只改实现与 board_pins.h，然后编译验证。
```

- 换屏：改 `bd_lcd.c` 与 `lcd/` 下的驱动；分辨率不是 360×360 时同步改 `bd_ui.h` 的安全区常量；
- 换触摸：改 `bd_input.c`（目前是 CST816，I2C 轮询 + 手势识别）；
- 换主控：改 `board_pins.h` 与 `bd_board.c` 的外设初始化顺序；PSRAM 不足时下调 `BD_MAX_SHIPS` 与双缓冲尺寸。

---

## 快速开始

```bash
git clone https://github.com/arui841015-creator/shipais-globe.git SHIPAIS && cd SHIPAIS

# 1) 编译烧录（工具链要求见 docs/INSTALL.md 第 3 节）
python tools/idfrun.py -B build_shipais build
python tools/idfrun.py -B build_shipais -p COM47 flash

# 2) 中继（另一台常开的机器，与设备同一个 2.4GHz WiFi）
python tools/relay_svc.py start --warm
python tools/relay_svc.py status

# 3) 配网（cred.txt = 两行：SSID / 密码）
python tools/shipais_cli.py -p COM47 prov --from-file cred.txt --watch 20
```

| 文档 | 内容 |
|---|---|
| **[docs/INSTALL.md](docs/INSTALL.md)** | **安装**：依赖、ESP-IDF v5.5 三种装法、中继启动、VOC 授权、装完自检、云服务器部署 |
| **[docs/FLASH.md](docs/FLASH.md)** | **烧录**：接线与端口、编译、烧录、串口三大坑、两种配网、首启自检、烧录故障排查 |
| **[docs/USAGE.md](docs/USAGE.md)** | **使用**：状态栏文案、手势表、五档缩放、配色与聚合图例、浮窗、中继运维、串口命令、故障排查 |

---

## 交互速查

| 动作 | 行为 |
|---|---|
| 单指拖动 | 转球（松手补全分辨率帧并重新取数） |
| 轻点一次 | 点中船 → 弹浮窗；点空白无动作 |
| **双击** | 放大一级 |
| **三击** | 缩小一级，最低回 180° 全球总览 |
| 点底部胶囊 | 进配网页 |
| 短按电源键 | 关浮窗 / 关配网页 / 主页才熄屏深睡 |

### 状态栏

| 显示 | 含义 |
|---|---|
| `1234 SHIPS` | 视野内 1234 艘，瓦片已填满 |
| `1234 SHIPS 18%` | 还有瓦片在补齐，18% 是覆盖率（**不是「没船」**） |
| `2048+ SHIPS` | 撞到单次上限被裁剪 |
| `NO RELAY` | 找不到中继，或中继取数失败 |
| `SNAP` | 数据来自离线快照，非实时 |

---

## 项目结构

```
SHIPAIS/
  main/                 应用层：shipais_globe.c（球面光栅化）· shipais_net.c（取数）
                        ui_shipais.c（交互）· ui_wifi_page.c（配网）· shipais_dbg.c（串口命令）
  main/assets/          陆地掩膜 geo_mask.bin、噪声图、字体位图（随仓库，编译期映射进 flash）
  components/bd_board/  板级层：显示 / 触摸 / 音频 / WiFi / LVGL 移植 / 控制台 / 系统浮层
  components/bd_launcher/  应用框架：appdata、槽清单、控制中心
  relay/                中继：server.js / tiles.js / voc.js / codec.js / hotspots.js
  relay/deploy/         systemd / Docker / 一键安装 / 打包器
  tools/                idfrun.py（编译烧录）· relay_svc.py（中继守护）
                        shipais_cli.py（串口命令/配网）· screenshot_recv.py（串口截屏）
  docs/                 INSTALL / FLASH / USAGE / DEVICE-NET / RELAY-PROTOCOL / VERSIONING
```

**两层边界**：`main/`（应用层）只通过 `bd_*.h` 使用板级能力，不直接碰 `esp_lcd` / `esp_wifi` / NVS；
`components/bd_board/`（板级层）向上承诺这组接口。移植、二次开发、多人协作都按这条线切开。

---

## 已知限制

1. **深档看不清港口内单船**：陆地掩膜 0.176°/px，9° 档时一个掩膜像素已摊到屏幕 6~7px。
   矢量海岸线 `main/assets/coast.bin` 已生成但尚未接渲染器，是现成的下一步。
2. **VOC 鉴权端点可能被 WAF 拦**（外部依赖，客户端无法修复），期间由离线快照兜底并标 `SNAP`。
3. **8765 明文无鉴权**：局域网内谁都能拉。要收紧需前置反向代理 + 设备端带凭证（未做）。
4. **设备靠 UDP 广播发现中继**：跨网段/公网不成立，需固件支持固定地址（待做 `S<host>:<port>`）。
5. **浮窗船型是英文**：字体是按源码字符集生成的子集，运行期中文没有字形。

---

## 许可

本工程以 **Apache-2.0** 发布：可自由商用、可闭源分发，需保留许可与归属声明并携带
[`NOTICE`](NOTICE)。第三方组件（LVGL、字体、ESP-IDF）的许可与归属见 `NOTICE`。

船位数据由 **船视宝（VOC）** 提供，使用前需自备可用的平台授权；
本仓库不分发任何数据，也不包含任何凭证。
