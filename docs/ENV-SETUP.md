# 本机开发环境配置说明（隔离式，2026-11-22 建立）

> 本文记录这台电脑上为「谷仓次元屏 / SHIPAIS」项目**新装**的开发环境。
> 核心原则：**全部装在一个专属目录里，不碰系统环境、不碰 `~/.espressif`、不改全局 PATH**，
> 因此机器上其他工程（其他 ESP 版本、其他语言工具链）完全不受影响。

---

## 1. 隔离边界：装在哪、不装在哪

| 内容 | 位置 | 说明 |
|---|---|---|
| ESP-IDF v5.5 源码（含 23 个子模块） | `L:\AI\Workbuddybox\_toolchains\sdgoods-esp32s3\esp-idf` | 1.8 GB，浅克隆（`--depth 1`）走极狐国内镜像 |
| 工具链 + Python 虚拟环境 | `L:\AI\Workbuddybox\_toolchains\sdgoods-esp32s3\.espressif` | 5.0 GB（含 `dist/` 里的下载缓存，可安全删除回收约 1.5 GB） |
| 工程本体（有自己的 git） | `L:\AI\Workbuddybox\gucangTanker\SHIPAIS` | 独立仓库 |
| 官方参考固件（只读） | `L:\AI\Workbuddybox\gucangTanker\upstream\sdgoods-esp32s3` | 保留 `.git`，可 `git pull` 跟进官方 |

**刻意没做的事**（这是"隔离"的实际含义）：

- ❌ 没往 `%USERPROFILE%\.espressif` 写任何东西 —— 靠 `IDF_TOOLS_PATH` 把工具链锁进专属目录；
- ❌ 没改系统级 / 用户级 `PATH`、没装系统包、没动注册表；
- ❌ 没用系统的 Python 装 pip 包 —— ESP-IDF 的依赖全装在自己的 venv（`idf5.5_py3.11_env`）里；
- ❌ 没有全局 `git config` 改动（镜像只在本次命令里生效）；
- ✅ 唯一共享的是系统已有的 `node v22` / `git 2.55`，这两个只读使用、不修改。

---

## 2. 装了什么（版本清单）

| 组件 | 版本 | 来源 |
|---|---|---|
| ESP-IDF | **v5.5**（`idf.py --version` → `ESP-IDF v5.5`） | 极狐镜像 `esp-mirror/espressif/esp-idf` |
| xtensa-esp-elf-gcc | 随 IDF v5.5 锁定版本 | 乐鑫国内站 `dl.espressif.cn/github_assets` |
| cmake / ninja / openocd-esp32 / esp-rom-elfs / esp32ulp-elf | 随 IDF 锁定版本 | 同上 |
| Python（IDF venv） | 3.11.9 | 系统已有的 `C:\Program Files\Python311` |
| esptool | 4.14.0 | 清华 PyPI 源 |
| idf-component-manager | 2.5.2 | 清华 PyPI 源 |
| LVGL | 8.3.11（离线包，SHA256 `a73174a9…831baf` 已核对） | Gitee Release `deps-lvgl-8.3.11` |
| Node / npm（字体工具链用） | v22.22.2 | 系统已有，未改动 |

> 只用 `install --targets=esp32s3`，跳过用不到的 RISC-V 工具链（省约 285 MB）。

---

## 3. 怎么用（唯一入口）

所有 IDF 操作统一走 `SHIPAIS/tools/idfrun.py` —— 它负责：算出隔离环境变量、清掉会打断构建的
沙箱变量、清掉让 `idf_tools.py` 直接拒绝运行的 `MSYSTEM`（Git Bash 下必须），再用 IDF 的 venv
Python 起 `idf.py`。

```bash
cd L:/AI/Workbuddybox/gucangTanker/SHIPAIS

python tools/idfrun.py check-env                      # 仓库自带的环境检查（7 项）
python tools/idfrun.py -B build_shipais build         # 编译
python tools/idfrun.py -B build_shipais -p COM5 flash # 烧录（串口先确认）
python tools/idfrun.py --version                      # 看 IDF 版本
```

换工具链位置不用改代码，设环境变量 `SDGOODS_IDF_ROOT` 指向新的根目录即可。

**为什么不用官方 `export.sh`**：Windows 上官方入口是 `export.bat` / `export.ps1`，且
`idf_tools.py` 检测到 `MSYSTEM` 会直接 `fatal: MSys/Mingw is not supported` 退出；
另外本机 PowerShell 执行策略为 Restricted，`.ps1` 需要额外绕过。包装器把这些坑一次性封掉。

---

## 4. 环境检查结果（`python tools/idfrun.py check-env`）

| # | 检查项 | 级别 | 结果 |
|---|---|---|---|
| 1 | python3 | MUST | ✅ 3.11.9 |
| 2 | ESP-IDF | MUST | ✅ 5.5 |
| 3 | esptool | MUST | ✅ 4.14.0 |
| 4 | git | WARN | ✅ 2.55.0 |
| 5 | node/npm（字体工具链） | WARN | ✅ node v22.22.2 |
| 6 | 编译产物 | INFO | ✅ `build_shipais/SHIPAIS.bin`（1,688,176 字节） |
| 7 | 烧录串口 | INFO | ℹ️ Windows / COMx，需 CP210x 或 USB-Serial-JTAG 驱动 |

**结论：`✓ 编译/烧录所需环境齐全`，退出码 `0`。**

编译实测：全新构建 1628 个目标，产物 `SHIPAIS.bin` = 1,688,176 字节，
打包校验通过（占多应用槽 56%）。

---

## 5. 过程中修掉的两个脚本缺陷（已随代码提交）

官方 `tools/check_env.py` 在**派生工程 + IDF v5.5** 这个组合下会误报两类问题，均已修正：

1. **版本正则强求三段**：`idf.py --version` 在 v5.5 输出的是 `ESP-IDF v5.5`（不是 `v5.5.0`），
   旧正则 `(\d+\.\d+\.\d+)` 匹配失败 → 显示 `ESP-IDF ?` → **误判为 MUST 缺失**。
   已改为允许两段版本号。
2. **产物路径写死**：旧逻辑只看 `build/SDGOODS_EBADGE.bin`。派生工程的产物叫
   `build_*/<工程名>.bin`，因此永远显示"尚未编译"。已改为读根 `CMakeLists.txt` 的
   `project()` 名并在 `build*/` 下查找。

另外 `tools/sdgoods_publish.py` 补了 `User-Agent`：urllib 默认的 `Python-urllib/x.y`
会被平台前面那层 Cloudflare 以 `Error 1010 browser_signature_banned` 拦成 **403**。

---

## 6. 复用 / 迁移 / 卸载

- **同一台机器上新开一个 ESP32-S3 工程**：直接把该工程的构建命令也走 `idfrun.py` 即可
  （它是通用包装器，不绑定本工程），无需重复安装 6.8 GB。
- **想彻底清掉这套环境**：删除 `L:\AI\Workbuddybox\_toolchains\sdgoods-esp32s3` 整个目录即可，
  系统其余部分零残留（因为没有写 `~/.espressif`、没改 PATH）。
- **想节省空间**：删 `_toolchains\sdgoods-esp32s3\.espressif\dist\`（下载缓存）约 1.5 GB，
  不影响编译；只有重装工具链时需要重新下载。
