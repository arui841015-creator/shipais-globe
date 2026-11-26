# 设备端：配网 + 数据链路 + 交互

这份文档对应 2026-11-26 这一版固件（真机上第一次「联网看到船」）。

## 1. 配网（移植自 VibecodingPet 派生工程）

平台层与界面层**整段复用**了 `L:\AI\Workbuddybox\gucangpaishengAPPxiaozhi`
（同一块 SDGOODS 圆屏硬件）的配网实现，只改了「关页回哪里」一处：

| 文件 | 来源 | 改动 |
|---|---|---|
| `components/sdgoods_board/include/sdgoods_wifi.h` | 派生工程 | 原样复制（新增 scan/connect/autoconnect/forget/state 等接口） |
| `components/sdgoods_board/src/sdgoods_wifi.c` | 派生工程 | 原样复制（902 行：事件回调、退避重连、NVS 记忆、8.5dBm 限功率、射频按需点火） |
| `main/apps/ui_wifi_page.c/.h` | 派生工程 | 只把 `ui_nav_back()` 换成 `ui_shipais_start()` |

界面上：**点底部状态胶囊**进入配网页 → 列表（信号柱 / 锁）→ 密码页（字母 / 大号数字 / 符号三套键盘）→ 状态页（连接中 / 已连接显示 IP / 失败给原因码人话）。

为什么不在 `main` 里自己写一套：这些坑已经在派生工程里踩完了，且**平台层的
`sdgoods_wifi.h` 本来就承诺了这个边界**（界面不认识 `esp_wifi`，也不碰 NVS）。
复用后本工程零射频代码。

字体依赖：数字键盘用 `lv_font_montserrat_24/28`，已在 `sdkconfig` 打开；
中文键面走 `cn_font_14`（平台已带）。

## 2. 中继地址：UDP 广播发现（不用手输 IP）

```
设备  255.255.255.255:8766  "SHIPAIS-DISCOVER 1"
中继  → 设备（源地址即中继 IP）  "SHIPAIS-RELAY 1 8765"
设备  记住 IP:port（NVS namespace shipais_net/host），下次开机直接用
```

- 同时向「全局广播」和「子网广播」各发一次（有些 AP 不转发 255.255.255.255）。
- 3 秒没发现就重试；HTTP 打开失败会把 host 标记为未知，下一轮重新发现。
- 中继侧实现见 `relay/server.js` 的「UDP 自动发现」段（`RELAY_DISCO_PORT`，默认 8766）。

## 3. 船位：二进制，不做 JSON

`GET /ships?lat&lon&span&sync=6&max=2048` → 32B 头 + N×20B（见 `docs/RELAY-PROTOCOL.md`）。

设备端要点（`main/apps/shipais_net.c`）：

| 项 | 值 / 做法 |
|---|---|
| 接收缓冲 | **160 KB PSRAM**（50° 视野实测可达 5,200 艘 / 105 KB） |
| 解析后缓冲 | 双缓冲 2×2048×20B（PSRAM），写完在临界区切指针 → UI 永远看到自洽快照 |
| 请求去抖 | 800 ms 合并 + 1.2 s 最小间隔；拖动松手才请求，拖动过程不请求 |
| 保温刷新 | 静止 60 s 一次 |
| 上限 | 请求带 `max=2048`；中继按「油轮 > 货船 > 渔船 > 客船 > 其他，同级取新」裁剪 |
| 覆盖进度 | `X-Tiles: ready/total` → 状态栏 `1234 SHIPS 18%` |

> ⚠️ 协议里的魔数是 u32 **小端**写出去的，实际字节是 `S I A S`；文档写作 "SAIS"。
> 设备端两种拼法都认（`shipais_net.c`），避免以后中继改字节序时静默不认。

## 4. 船位叠加：投影在光栅化器里做

`main/apps/shipais_globe.c` 的 `overlay_draw()`：

- 建标记时把 `(lat,lon)` 一次性转成**地球系单位向量**，并额外存「航向前方 0.4°」的点；
- 每帧只做绕 Y / 绕 X 两次旋转（纯乘加，**没有 sin/cos**），2000 条 < 1 ms；
- 屏幕航向 = 两个投影点的差分方向（比直接用 COG 正确：球面弯曲会带来视觉旋转）；
- 配色按类型（砖红油轮 / 橄榄绿渔船 / 靛蓝货船 / 紫客船 / 灰其他）；
- 静止船画空心圆，航行中画箭头；数据年龄 >5 min 转灰，>20 min 只留一个淡点；
- 每帧把屏幕坐标缓存下来，**点击命中就是在这份缓存上做最近邻反查**（18 px 半径，
  同距优先航行中的船）。

## 5. 交互

| 动作 | 行为 |
|---|---|
| 单指拖动 | 转球（3×3 块降级渲染，松手补一帧全分辨率并重新取数） |
| 点空白 | 在 50° / 180° 两档间切换，并重新取数 |
| 点船 | 高亮环 + 浮窗（船名 / 类型 / 船旗 / 速度 + 航行状态 / 数据年龄 + 船长） |
| 再点任意处 | 关浮窗 |
| 点底部胶囊 | 进配网页 |
| 顶部下滑 | 平台控制中心 |

浮窗先显示 MMSI 与实时字段，`/vessel` 档案回来后再补船名与船长（异步，不卡界面）。

## 6. 无触摸调试：串口命令

`main/apps/shipais_dbg.c` 覆盖了平台的弱符号 `sdgoods_console_ext_cmd`：

| 字符 | 作用 |
|---|---|
| `w` | 打开配网页 |
| `b` | 配网页返回上一级 |
| `i` | 打印 wifi 状态 / IP / 中继地址 / 船数 |
| `d` | 合成拖动 60 px（转球） |
| `t` | 点屏幕中心（切档） |
| `h` | 选中当前视野第一艘可见船（弹浮窗） |
| `W` + `"<ssid>\t<pass>\n"` | 串口配网（免触摸） |

主机侧脚本：`tools/shipais_cli.py`（`cmd` / `prov` 两个子命令）。

⚠️ 覆盖弱符号意味着平台自带的 `1`..`5`/`6`/`7`/`9` 合成手势在这套固件里不可用。

## 7. 本机联调步骤

```bash
# 1) 起中继（会打印 UDP 发现端口）
node relay/server.js --warm

# 2) 烧录
python tools/idfrun.py -B build_shipais -p COM28 -b 921600 flash

# 3) 配网（免触摸；凭据从文件读，不进日志）
python tools/shipais_cli.py -p COM28 prov --from-file cred.txt

# 4) 看状态
python tools/shipais_cli.py -p COM28 cmd i
python tools/serial_capture.py COM28 --secs 6 --reset

# 5) 交互自检 + 截屏
python tools/shipais_cli.py -p COM28 cmd h
python tools/screenshot_recv.py -p COM28 -t -o screenshot/pop.png -n 1
```

PC 侧还可以不开板子先验数据与投影：
`python tools/ships_preview.py .tmp/s.bin --lat 26.6 --lon 56.5 --span 50`
（用中继真实回包，复算与固件完全相同的正交投影）。
