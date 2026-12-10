# 编译与烧录

前置：已按 [INSTALL.md](INSTALL.md) 第 3 节装好 ESP-IDF v5.5 并设好 `SDGOODS_IDF_ROOT`。

下面所有命令都在**仓库根目录**执行（即 `SHIPAIS/`）。

---

## 1. 接上设备

| 项 | 说明 |
|---|---|
| 接口 | 板载 **USB-Serial/JTAG**（原生 USB，不需要 CH340/CP210x 驱动；Windows 10+ 自带） |
| 线 | 必须**带数据功能**的 Type-C 线 |
| 端口 | 设备管理器 → 端口 → 出现 `USB 串行设备 (COMxx)`；Linux 看 `/dev/ttyACM*`，macOS 看 `/dev/cu.usbmodem*` |

把 `COMxx` 记下来，后续命令里的 `-p` 都用它。**这个 COM 号会变**（作者机器上出现过
COM28 → COM47），拔插后要重新确认。

---

## 2. 编译

```bash
# 7 项环境检查（Python / IDF / esptool / 组件 / 素材 / 版本号…），缺啥提示啥
python tools/idfrun.py check-env

# 编译（首次约 3~6 分钟，之后增量十几秒）
python tools/idfrun.py -B build_shipais build
```

- 构建目录固定用 `-B build_shipais`，与仓库的 `build/`、`build_*/` 忽略规则一致；
- 产物：`build_shipais/SHIPAIS.bin`（应用镜像）、`build_shipais/bootloader/bootloader.bin`、
  `build_shipais/partition_table/partition-table.bin`；
- 只改 `main/apps/*.c` 时增量很快；改了 `sdkconfig` 或组件会触发大范围重编。

> 改了 `version.txt` 必须**重新编译**才会进镜像 —— 版本号是编译期写进
> `esp_app_desc.version` 的，光改文件不重编，设备上还是旧值。

---

## 3. 烧录

```bash
# 烧录（会自动先编译）
python tools/idfrun.py -B build_shipais -p COM47 flash

# 烧完直接看串口日志（Ctrl+] 退出）
python tools/idfrun.py -B build_shipais -p COM47 flash monitor
```

成功标志（日志尾部）：

```
Hash of data verified.
Leaving...
Hard resetting via RTS pin...
```

**只想烧应用不动引导层**时也可以直接跑 `flash`，`idf.py` 会按 `flasher_args.json` 自动带上
需要的分区；分区表没变就不必整片擦除。

> 🔴 **不要加 `erase-flash`**，除非你要连 NVS 一起清（WiFi 凭据、中继地址都会丢，
> 得重新配网）。日常升级只 `flash`。

---

## 4. 串口这条链路的三个坑

这三条是反复踩出来的，写在这里省得再排查一遍。

1. **不要碰 DTR/RTS。** 这块 USB-Serial/JTAG 上，`open()` 之后再给 `dtr`/`rts` 赋值
   （哪怕赋 `True`/`False`）都会产生电平跳变 ⇒ `rst:0x15 USB_UART_CHIP_RESET`。
   症状：「截当前屏」变成「截开机首屏」（每次 MD5 一样），「发命令」变成「字符落在
   bootloader 阶段被丢掉」。
2. **关句柄也会复位芯片。** 所以「上一个脚本刚跑完」= 「芯片刚开始重启」。
   发命令/截屏前必须先等控制台就绪（日志出现 `bsp-console: ready`，或串口安静 0.9s）。
   仓库里的 `tools/shipais_cli.py` / `tools/screenshot_recv.py` 已按这个口径实现。
3. **反复开关串口会掉枚举。** 高频开关后 COM 口直接消失，`pnputil /scan-devices` 也扫不回来
   —— 只能**物理拔插 USB**。掉枚举时设备本身仍在正常跑（还在取数、还在画），掉的只是调试通道。

---

## 5. 配网

设备支持两种配网，任选一种。

### 5.1 触摸配网（无电脑也能做）

点屏幕**底部状态胶囊** → 进入配网页 → 选 SSID（列表带信号柱与锁图标）→ 用字母/数字/符号
三套键盘输密码 → 状态页显示 `Connected 192.168.x.x` 即成功。返回按屏幕上的返回键，
或短按电源键。

> ⚠️ 只能连 **2.4GHz**。5GHz 的 SSID 在 ESP32-S3 上必然握手失败，
> 日志表现为 `connect failed: auth/handshake (reason=2)`。

### 5.2 串口配网（免触摸，适合批量/远程）

准备一个两行文本 `cred.txt`（已在 `.gitignore` 里）：

```
你的SSID
你的WiFi密码
```

```bash
python tools/shipais_cli.py -p COM47 prov --from-file cred.txt --watch 20
```

也可以直接给参数：`--ssid "MyAP" --pass "mypassword"`。

原理：串口协议**只能传可打印 ASCII**（分发层只把 `b >= 32 && b < 127` 交给应用钩子，
`TAB`/`LF`/`CR` 在分发层就被丢掉），所以不能用 `ssid<TAB>pass\n` 的行协议，改成
**十六进制负载 + `#` 结束**：`W` + `HEX("<ssid>\t<pass>")` + `#`。脚本负责编码。

凭据写进 NVS 后开机自动回连，实测复位到看到船约 **10 秒**：

```
1.37s radio down → 4.83s 点火并 connect → 4.95s associated → 8.66s got ip → 9.87s 2048 艘船
```

---

## 6. 首启自检

烧完复位，按顺序看这几项：

| 检查 | 怎么看 | 期望 |
|---|---|---|
| 控制台起来 | 串口日志 | `bsp-console: ready` |
| WiFi 连上 | 串口日志 / 屏幕状态栏 | `got ip 192.168.x.x` |
| 找到中继 | 串口发 `i` | `host=192.168.x.x:8765`（不是 `host=-:8765`） |
| 取到船 | 屏幕状态栏 | `1234 SHIPS`（可能带 `18%` 进度） |
| 瓦片在补齐 | 日志 `render ... %d/%d ships in %u ms` | `cov` 逐渐升到 100% |

一条命令搞定后三项：

```bash
python tools/shipais_cli.py -p COM47 cmd i --watch 8
```

`i` 会打印：WiFi 状态 / IP / 中继地址 / 船数 / 瓦片进度。

---

## 7. 烧录/启动故障排查

| 症状 | 原因 | 处理 |
|---|---|---|
| `Failed to connect to ESP32-S3: No serial data received` | 端口被别的程序占着（串口监视器、上个脚本没退），或线只供电 | 关掉占用程序、换数据线、拔插一次 |
| 找不到 COM 口 | 掉枚举 | **物理拔插 USB**；`pnputil /scan-devices` 无效 |
| `rst:0x15 USB_UART_CHIP_RESET` 反复出现 | 有程序在动 DTR/RTS | 见第 4 节第 1 条 |
| 命令发下去没反应、日志里连 warn 都没有 | 芯片还在 bootloader 阶段 / 非可打印字符被丢弃 | 等 `bsp-console: ready`；配网必须走 HEX 协议 |
| 烧完开机屏幕黑 | 分区表与镜像不匹配（改过分区） | 确认用的是同一个 `-B build_shipais` 目录产物 |
| 屏幕显示 `TOUCH FOR WIFI` | NVS 里没有可用凭据 | 重新配网（第 5 节） |
| 一直 `NO RELAY` | 中继没起 / 防火墙挡 UDP 8766 / 设备在 5GHz | 见 [USAGE.md](USAGE.md) 第 8 节 |
| 编译报 `MSys/Mingw is not supported` | 直接调了 `idf_tools.py` 而没走 `idfrun.py` | 一律用 `python tools/idfrun.py ...` |

---

## 8. 版本与镜像一致性

唯一真相源是仓库根的 `version.txt`：

| 读取方 | 用途 |
|---|---|
| `esp_app_desc.version`（编译期） | 固件镜像版本、串口启动日志、关于页 |
| `relay/server.js` → `/health.appVersion` | 中继自报版本 |
| `app_meta.json` → `version` | 发布到开放平台的元信息 |

改版本号只改 `version.txt`（或用 `python tools/bump_version.py --set 1.0.1`），然后
**重新编译**。规则见 [VERSIONING.md](VERSIONING.md)。

---

## 9. 截屏与交互自检（可选）

不开触摸也能验交互，靠串口注入手势 + 串口截屏：

```bash
# 当前画面
python tools/screenshot_recv.py -p COM47 -t --settle 16 -o screenshot/globe_ships.jpg

# 先发命令 d（合成拖动 60px）再截
python tools/screenshot_recv.py -p COM47 --pre d --wait 8 --settle 16 -o screenshot/drag60.jpg

# 双击放大一级
python tools/screenshot_recv.py -p COM47 --pre z --wait 8 --settle 16 -o screenshot/zoom.jpg

# 点选船弹浮窗
python tools/screenshot_recv.py -p COM47 --pre h --wait 6 --settle 22 -o screenshot/popup.jpg
```

`--settle` 是「等联网/首帧数据落地」的秒数，冷启动要 16 秒以上；`--pre` 是截图前要发的命令串。
