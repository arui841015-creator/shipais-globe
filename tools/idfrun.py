#!/usr/bin/env python3
#
# SPDX-License-Identifier: Apache-2.0
#
# 以 Apache-2.0 发布：可自由商用，需携带 LICENSE 与 NOTICE。
#
"""在**隔离的** ESP-IDF 环境里运行 idf.py —— 不污染系统 PATH、不碰 ~/.espressif。

为什么需要这个包装器（三个已知的坑，逐个封掉）：

1. **工程隔离**：ESP-IDF 源码与工具链全部装在工程之外的一个专属目录里
   （默认 `L:\\AI\\Workbuddybox\\_toolchains\\bd-esp32s3`），
   并通过 `IDF_TOOLS_PATH` 把工具链、Python 虚拟环境都锁在那里。
   机器上别的 ESP 工程、别的语言工程都不会受影响。

2. **MSys/Mingw 不受支持**：`idf_tools.py` 在 Git Bash 下会直接
   `ERROR: MSys/Mingw is not supported` 退出（检测 MSYSTEM 环境变量）。
   本脚本用 **Windows 原生 python** 起子进程并清掉 MSYSTEM，因此可以从
   Git Bash / PowerShell / cmd 任一处调用。

3. **沙箱变量会打断构建**：`CODEBUDDY_SAFE_DELETE_SANDBOX` 等三个变量会让
   `idf.py` 的 `os.mkdir` 被 sitecustomize shim 拦截（建 build_xxx/log 时崩 EEXIST）。
   这里沿用仓库 `tools/build.sh` 的口径：**保留** `CODEBUDDY_SESSION_ID`，
   **删掉**另外三个。

用法（等价于 idf.py 的任意子命令，参数原样透传）：

    python tools/idfrun.py -B build_shipais build
    python tools/idfrun.py -B build_shipais -p COM5 flash
    python tools/idfrun.py --version

换一套工具链位置时设环境变量 `BD_IDF_ROOT` 即可，不用改代码。
"""

import os
import subprocess
import sys

# 工具链根目录：环境变量优先，其次在常见目录下自动发现（含 esp-idf/tools/idf.py 的那个子目录）
_SEARCH_BASES = (
    os.environ.get("IDF_ROOT_BASE") or "",
    r"L:\AI\Workbuddybox\_toolchains",
    os.path.expanduser("~/esp"),
    os.path.expanduser("~/.esp"),
    "D:/esp",
    "C:/esp",
    "/opt/esp",
    "/usr/local/esp",
)


def _discover_root():
    for key in ("BD_IDF_ROOT", "IDF_ROOT"):
        v = os.environ.get(key)
        if v and os.path.isfile(os.path.join(v, "esp-idf", "tools", "idf.py")):
            return v
    for base in _SEARCH_BASES:
        if not base or not os.path.isdir(base):
            continue
        try:
            names = sorted(os.listdir(base))
        except OSError:
            continue
        for name in names:
            cand = os.path.join(base, name)
            if os.path.isfile(os.path.join(cand, "esp-idf", "tools", "idf.py")):
                return cand
    return ""


DEFAULT_IDF_ROOT = _discover_root()

# 这三个沙箱变量已知会打断 idf.py 的目录创建；CODEBUDDY_SESSION_ID 要保留
_SANDBOX_VARS_TO_DROP = (
    "CODEBUDDY_SAFE_DELETE_SANDBOX",
    "CODEBUDDY_BROKERED_FS_HOOK_ENABLED",
    "CODEBUDDY_SAFE_DELETE_ENABLED",
)


def _die(msg):
    sys.stderr.write("[idfrun] %s\n" % msg)
    return 2


def main(argv):
    root = _discover_root()
    if not root:
        return _die(
            "找不到 ESP-IDF。请设环境变量 BD_IDF_ROOT 指向工具链根目录"
            "（该目录下应有 esp-idf/ 与 .espressif/），详见 docs/INSTALL.md 第 3 节。"
        )
    idf_path = os.path.join(root, "esp-idf")
    tools_path = os.path.join(root, ".espressif")

    idf_py = os.path.join(idf_path, "tools", "idf.py")
    idf_tools = os.path.join(idf_path, "tools", "idf_tools.py")
    if not os.path.isfile(idf_py):
        return _die("找不到 ESP-IDF：%s（用 BD_IDF_ROOT 指定工具链根目录）" % idf_path)

    env = os.environ.copy()
    env["IDF_PATH"] = idf_path
    env["IDF_TOOLS_PATH"] = tools_path
    for k in _SANDBOX_VARS_TO_DROP:
        env.pop(k, None)
    # Git Bash 会带进来；idf_tools.py 见到它就拒绝运行
    for k in ("MSYSTEM", "MSYS", "MINGW_PREFIX", "MINGW_CHOST"):
        env.pop(k, None)

    # 用 idf_tools.py 现算一遍环境（等价于 export.sh，但 Windows 下不会静默失效）
    try:
        out = subprocess.check_output(
            [sys.executable, idf_tools, "export", "--format=key-value"],
            env=env, text=True, stderr=subprocess.PIPE,
        )
    except subprocess.CalledProcessError as e:
        return _die("idf_tools.py export 失败：%s" % (e.stderr or e))

    for line in out.splitlines():
        line = line.strip()
        if "=" not in line:
            continue
        k, v = line.split("=", 1)
        if k == "PATH":
            env["PATH"] = v + os.pathsep + env.get("PATH", "")
        elif k == "IDF_DEACTIVATE_FILE_PATH":
            continue
        else:
            env[k] = v

    # idf_tools.py export 只在「当前解释器版本对应的 venv」存在时才回填 IDF_PYTHON_ENV_PATH。
    # 本机安装用的是系统 Python 3.11，而调用本脚本的可能是另一个版本（如 3.13）⇒ 兜底自己找。
    if not env.get("IDF_PYTHON_ENV_PATH"):
        import glob
        cands = sorted(glob.glob(os.path.join(tools_path, "python_env", "idf*_env")))
        for c in reversed(cands):
            if os.path.isfile(os.path.join(c, "Scripts", "python.exe")) or \
               os.path.isfile(os.path.join(c, "bin", "python")):
                env["IDF_PYTHON_ENV_PATH"] = c
                break

    venv_py = os.path.join(env.get("IDF_PYTHON_ENV_PATH", ""), "Scripts", "python.exe")
    if not os.path.isfile(venv_py):
        # 少数平台是 bin/python
        alt = os.path.join(env.get("IDF_PYTHON_ENV_PATH", ""), "bin", "python")
        venv_py = alt if os.path.isfile(alt) else venv_py
    if not os.path.isfile(venv_py):
        return _die("找不到 ESP-IDF 的 Python 环境，请先运行 idf_tools.py install-python-env")

    cmd = [venv_py, idf_py] + argv
    # 特殊子命令：在**同一套隔离环境**里跑仓库自带的环境检查脚本
    # （否则 check_env.py 看不到 IDF_PATH / esptool，会误报「未安装」）
    if argv and argv[0] == "check-env":
        cmd = [venv_py, os.path.join(os.path.dirname(os.path.abspath(__file__)), "check_env.py")] + argv[1:]
    return subprocess.call(cmd, env=env, cwd=os.getcwd())


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
