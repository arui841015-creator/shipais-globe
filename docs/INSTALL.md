# 安装

从零把「船舶瞭望」跑起来需要三段链路，缺一段就看不到船：

```
① 设备固件（ESP32-S3 圆屏）  ──WiFi──▶  ② 局域网中继（node）  ──HTTPS──▶  ③ 船视宝 VOC 数据源
   本仓库 main/ + components/           本仓库 relay/                 （需要一份可用授权）
```

- **① 固件**：见 [FLASH.md](FLASH.md)（编译烧录）。
- **② 中继**：本文档第 3 节起。一台常开的电脑或云服务器，负责切瓦片、并发拉数、压缩成 20 字节/艘下发。
- **③ 数据源**：船视宝（VOC）的 AIS 区域查询接口。没有授权时中继会回落到**离线快照**（第 4 节）。

---

## 1. 你需要什么

### 硬件

| 件 | 要求 |
|---|---|
| 设备 | 360×360 圆屏 ESP32-S3 开发板：ESP32-S3-R8 / 8MB Octal PSRAM / 16MB+ Flash / ST77916 QSPI 圆屏 / CST816 触摸。淘宝搜「谷仓开发板」或「AI李探长」可找到同款 |
| 线 | **带数据功能的 Type-C 线**（纯充电线会枚举不出串口） |
| 网络 | 设备与中继在**同一个 2.4GHz WiFi**。ESP32-S3 **不支持 5GHz**，连 5GHz 的 SSID 会一直握手失败 |
| 中继机 | Windows / Linux / macOS 均可，需常开（设备随时可能来取数） |

### 软件

| 依赖 | 版本 | 用途 | 备注 |
|---|---|---|---|
| Python | ≥ 3.10 | 全部 `tools/` 脚本 | 只用标准库，不需要 pip 安装任何东西 |
| ESP-IDF | **v5.5** | 编译固件 | 必须 5.5，`sdkconfig` 与 `dependencies.lock` 按它锁定 |
| Node.js | ≥ 18（实测 22.22.2） | 中继 | **零第三方依赖**，不需要 `npm install` |
| Git | 任意 | 拉代码 | |

---

## 2. 获取代码

```bash
git clone https://github.com/arui841015-creator/shipais-globe.git SHIPAIS
cd SHIPAIS
```

仓库里 `main/assets/*.bin`（陆地掩膜、字体位图）是**随仓库下发**的预生成素材，
`managed_components/`、`build*/`、`dist/` 不进仓库，由构建过程自行生成。

---

## 3. 装 ESP-IDF v5.5（编译固件才需要）

仓库的编译入口是 `tools/idfrun.py`，它要求工具链按下面的**固定布局**放好：

```
<IDF_ROOT>/
  esp-idf/          # ESP-IDF v5.5 源码（含子模块）
  .espressif/       # 工具链 + Python venv（等价于官方 IDF_TOOLS_PATH）
```

`tools/idfrun.py` **自动发现**工具链：先看环境变量 `BD_IDF_ROOT`（或 `IDF_ROOT`），
再在 `~/esp`、`D:\esp`、`C:\esp`、`/opt/esp` 等常见目录下找含 `esp-idf/tools/idf.py`
的子目录。找不到会直接报错并提示设 `BD_IDF_ROOT`：

```bash
# Windows (PowerShell)
$env:BD_IDF_ROOT = "D:\esp\bd-esp32s3"

# Windows (cmd)
set BD_IDF_ROOT=D:\esp\bd-esp32s3

# Linux / macOS
export BD_IDF_ROOT=$HOME/esp/bd-esp32s3
```

### 3.1 装法 A：按上面布局从零装（推荐，隔离干净）

```bash
export IDF_ROOT=$HOME/esp/bd-esp32s3        # Windows 换成 D:\esp\bd-esp32s3
mkdir -p $IDF_ROOT && cd $IDF_ROOT

# 国内建议走极狐镜像，官方源在国内经常断流
git clone -b v5.5 --depth 1 --recursive \
  https://jihulab.com/esp-mirror/espressif/esp-idf.git esp-idf

export IDF_PATH=$IDF_ROOT/esp-idf
export IDF_TOOLS_PATH=$IDF_ROOT/.espressif
$IDF_PATH/install.sh esp32s3          # Windows: install.bat esp32s3
```

`install.*` 会把 xtensa 工具链、cmake、ninja、esptool、Python venv 全部装进
`<IDF_ROOT>/.espressif`，**不碰** `~/.espressif`、不改 PATH、不装系统包。

### 3.2 装法 B：已经用官方 installer 装过 ESP-IDF v5.5

官方 installer 的布局是 `esp-idf/` 与 `.espressif/` 分在两个位置。做一层软链即可复用：

```bash
mkdir -p ~/esp/bd-esp32s3
ln -s /path/to/esp-idf            ~/esp/bd-esp32s3/esp-idf
ln -s ~/.espressif                ~/esp/bd-esp32s3/.espressif
export BD_IDF_ROOT=~/esp/bd-esp32s3
```

Windows 用 `mklink /D`（需管理员）。

### 3.3 装法 C：完全不用 idfrun.py

自己 `export.sh` / `export.bat` 之后直接调 `idf.py`，效果等价：

```bash
idf.py -B build_shipais build
idf.py -B build_shipais -p COM5 flash
```

`idfrun.py` 存在的理由只是封掉三个 Windows 坑（详见文件头注释）：隔离 `IDF_TOOLS_PATH`、
Git Bash 下 `MSYSTEM` 导致 `idf_tools.py` 直接拒绝运行、以及沙箱环境变量打断 `idf.py` 建目录。

---

## 4. 中继：装与起

中继是纯 Node 项目，**没有任何 npm 依赖**：

```bash
cd SHIPAIS
node --version                     # 需 ≥ 18
node relay/server.js --warm        # 前台试跑，Ctrl+C 结束
```

看到 `listening 0.0.0.0:8765` 与 `UDP 发现端口 8766` 即成功。日常不要用前台跑，用守护脚本：

```bash
python tools/relay_svc.py start --warm     # 后台常驻，node 崩了自动重拉
python tools/relay_svc.py status           # 版本 / 端口 / 快照状态；退出码 0 = 健康
python tools/relay_svc.py logs -n 60       # 最近日志
python tools/relay_svc.py stop
python tools/relay_svc.py autostart on     # 开机自启（Windows 走「启动」文件夹）
```

完整命令与环境变量见 [USAGE.md](USAGE.md) 第 6 节，端点契约见 [relay/README.md](../relay/README.md)。

### 4.1 防火墙必须放通

| 端口 | 协议 | 用途 |
|---|---|---|
| 8765 | TCP | 设备取数（HTTP） |
| 8766 | UDP | 设备发现中继（广播） |

不放通的典型症状：设备状态栏一直是 `NO RELAY`，串口 `i` 命令回 `host=-:8765`。

- Windows：首次启动 node 时弹窗选「允许专用网络」；已点过拒绝的话去
  「Windows 安全中心 → 防火墙 → 允许应用通过防火墙」里勾上 node。
- Linux：`ufw allow 8765/tcp && ufw allow 8766/udp`。

### 4.2 让中继拿到数据：VOC 授权

中继的鉴权是船视宝 **ftprint 指纹模式**，需要一个 64 位 `printId`。取值顺序：

1. 环境变量 `VOC_WB_UID`（显式指定，最省事）；
2. 本机 WorkBuddy 配置 `settings.json` 里的 `claw.legacyOwnerUid`
   （目录取 `WORKBUDDY_CONFIG_DIR` / `CODEBUDDY_CONFIG_DIR` / `~/.workbuddy`）。

```bash
# 显式指定（Linux/macOS）
export VOC_WB_UID="xxxxxxxx-xxxx-xxxx-xxxx-xxxxxxxxxxxx"

# Windows
set VOC_WB_UID=xxxxxxxx-xxxx-xxxx-xxxx-xxxxxxxxxxxx
```

两者都没有时中继会直接报
`无法解析 WorkBuddy uid（claw.legacyOwnerUid）。可用环境变量 VOC_WB_UID 显式指定。`

> 这个 uid 是**你的**凭证，不要提交进仓库、不要贴给别人。仓库已把
> `relay/.token.json`（token 缓存）与 `cred.txt`（WiFi 密码）写进 `.gitignore`。

---

## 5. 没有 VOC 授权时：离线快照兜底

中继可以完全脱离 VOC 运行，回放一份本地快照（协议一致，只是数据是快照时刻的）：

```bash
node relay/server.js --offline
# 或：RELAY_AUTO_OFFLINE=1（默认）= VOC 连续失败 12 次后自动接管，恢复后自动切回
```

快照文件默认 `docs/preview/ships_global.json`（约 5.7MB / 25 661 艘），**不进仓库**，
需要自己生成一次：

```bash
node tools/fetch_preview_data.js --all
```

或用 `RELAY_SNAPSHOT=/path/to/ships.json` 指向自己的文件。设备端会照实标注 `SNAP`。

---

## 6. 装完自检

```bash
# 1) 固件工具链（7 项检查，缺啥提示啥）
python tools/idfrun.py check-env

# 2) 通用环境（Python / ESP-IDF / esptool）
python tools/check_env.py

# 3) 中继起来了没
python tools/relay_svc.py status

# 4) 中继真能取数（注意 --noproxy：本机开系统代理时 127.0.0.1 会被代理转走返回 502）
curl --noproxy '*' http://127.0.0.1:8765/health

# 5) 取一帧真实船位（约 30KB 二进制）
curl --noproxy '*' -o /tmp/s.bin \
  "http://127.0.0.1:8765/ships?lat=26.6&lon=56.5&span=50" && ls -l /tmp/s.bin

# 6) 设备发现链路（发一次广播，应立刻收到 SHIPAIS-RELAY 回包）
python -c "import socket;s=socket.socket(2,2);s.settimeout(3);s.sendto(b'SHIPAIS-DISCOVER 1',('127.0.0.1',8766));print(s.recvfrom(256)[0])"
```

`/health` 里三个关键字段：`appVersion`（应与 `cat version.txt` 一致）、
`offline.active`（`true`=走快照，`false`=VOC 实时）、`tiles`（已缓存瓦片数）。

---

## 7. 部署到云服务器（可选）

想让设备在任何网络下都能用，把中继搬到有公网 IP 的服务器：

```bash
python relay/deploy/pack.py                    # → dist/shipais-relay-<版本>.tar.gz
scp dist/shipais-relay-*.tar.gz root@<服务器>:/root/
ssh root@<服务器> 'mkdir -p /root/sr && tar xzf /root/shipais-relay-*.tar.gz -C /root/sr \
  && bash /root/sr/shipais-relay-*/install.sh'
```

**还必须在云厂商控制台的安全组里放通入方向 TCP 8765** —— 脚本做不了这一步，
漏了就是「服务器上 curl 通、公网 curl 不通」。

注意两点：① 当前固件靠 UDP 广播发现中继，公网广播不成立，设备端需固件支持固定
地址（下一版加 `S<host>:<port>` 串口命令）；② 8765 明文无鉴权，暴露公网后任何
扫到端口的人都能拉数据。详见 [relay/deploy/DEPLOY.md](../relay/deploy/DEPLOY.md)。

---

## 8. 目录速览

```
SHIPAIS/
  main/apps/            应用层：shipais_globe.c（渲染）· shipais_net.c（取数）
                        ui_shipais.c（交互）· ui_wifi_page.c（配网）· shipais_dbg.c（串口命令）
  main/assets/          陆地掩膜 geo_mask.bin、矢量海岸线 coast.bin、字体位图（随仓库）
  components/bd_board/  平台层：板级驱动、WiFi、控制台、UI 外壳
  relay/                中继：server.js / tiles.js / voc.js / codec.js / hotspots.js
  relay/deploy/         systemd / Docker / 一键安装 / 打包器
  tools/                idfrun.py（编译烧录）· relay_svc.py（中继守护）
                        shipais_cli.py（串口命令/配网）· screenshot_recv.py（串口截屏）
  docs/                 INSTALL / FLASH / USAGE / DEVICE-NET / RELAY-PROTOCOL / VERSIONING
```

---

## 9. 卸载 / 回退

| 想清掉什么 | 怎么做 |
|---|---|
| 编译产物 | 删 `build_shipais/`（约 1GB，可随时重建） |
| 中继自启 | `python tools/relay_svc.py autostart off` |
| 中继后台进程 | `python tools/relay_svc.py stop` |
| 整套工具链 | 直接删 `<IDF_ROOT>` 目录；没有写过系统 PATH / 注册表 / `~/.espressif` |
| 设备配网记忆 | 点底部状态胶囊进配网页 → 状态页的 `Forget` 按钮清 NVS 凭据；或串口发 `W` + HEX 覆盖 |
