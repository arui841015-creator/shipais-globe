#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""relay_svc —— SHIPAIS 局域网中继的常驻守护 + 启停管理（纯标准库）

为什么需要它：`node relay/server.js` 是个前台进程，终端一关就没了。
设备（手表）却要求「中继一直在」。所以本脚本做三件事：

  1. 守护：把 node 拉成隐藏窗口子进程，异常退出自动重拉（退避重试）；
  2. 管理：start / stop / restart / status / logs 一套命令，状态看 pid + 端口 + /health；
  3. 自启：在「启动」文件夹放一个 .cmd，登录后自动拉起（可用 autostart off 撤销）。

用法：
  python tools/relay_svc.py start          后台常驻（隐藏窗口）
  python tools/relay_svc.py stop           停止（守护 + node 一起）
  python tools/relay_svc.py restart
  python tools/relay_svc.py status         pid / 端口 / VOC 与快照状态
  python tools/relay_svc.py run            前台跑守护循环（自启用，一般不用手动调）
  python tools/relay_svc.py logs -n 40     看最近日志
  python tools/relay_svc.py autostart on   开机自启（登录时）
  python tools/relay_svc.py autostart off

默认以 RELAY_AUTO_OFFLINE=1 启动：先试 VOC 实时数据，连续失败 12 次自动切本地快照，
VOC 恢复后自动切回。要强制实时加 --no-auto-offline，强制快照加 --offline。

⚠️ 本机 schtasks.exe 被安全策略列入黑名单（计划任务不可用），故自启走「启动文件夹」。
"""

import argparse
import json
import os
import re
import socket
import subprocess
import sys
import time
import urllib.request

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
LOG_DIR = os.path.join(ROOT, "relay", "logs")
PID_FILE = os.path.join(LOG_DIR, "relay.pid")
SERVER_JS = os.path.join(ROOT, "relay", "server.js")
DEFAULT_PORT = 8765

# Windows 进程创建标志
CREATE_NO_WINDOW = 0x08000000
DETACHED_PROCESS = 0x00000008
STILL_ACTIVE = 259
PROCESS_QUERY_LIMITED_INFORMATION = 0x1000


# --------------------------------------------------------------------- 小工具

def ensure_dir(p):
    if not os.path.isdir(p):
        os.makedirs(p, exist_ok=True)


def is_windows():
    return os.name == "nt"


def proc_alive(pid):
    """Windows 上用 OpenProcess 判活。

    不能用 os.kill(pid, 0) —— 在 Windows 上它等价于 TerminateProcess，
    「检查存活」会把进程杀掉（这是个真会踩的坑）。
    """
    if not pid or pid <= 0:
        return False
    if not is_windows():
        try:
            os.kill(pid, 0)
            return True
        except OSError:
            return False
    import ctypes
    k32 = ctypes.windll.kernel32
    h = k32.OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, False, int(pid))
    if not h:
        return False
    try:
        code = ctypes.c_ulong()
        if not k32.GetExitCodeProcess(h, ctypes.byref(code)):
            return False
        return code.value == STILL_ACTIVE
    finally:
        k32.CloseHandle(h)


def kill_pid(pid):
    """终止单个进程。os.kill 在 Windows 上就是 TerminateProcess，无需 taskkill。"""
    if not pid or pid <= 0:
        return False
    try:
        os.kill(int(pid), 9)
        return True
    except OSError:
        return False


def find_node():
    """node 可执行文件：环境变量 > 本机 WorkBuddy 内置 > PATH。"""
    env = os.environ.get("RELAY_NODE")
    if env and os.path.isfile(env):
        return env
    base = os.path.join(os.path.expanduser("~"), ".workbuddy", "binaries", "node", "versions")
    cands = []
    if os.path.isdir(base):
        for d in os.listdir(base):
            exe = os.path.join(base, d, "node.exe" if is_windows() else "node")
            if os.path.isfile(exe):
                cands.append((d, exe))
    if cands:
        cands.sort(key=lambda x: [int(n) for n in re.findall(r"\d+", x[0])] or [0])
        return cands[-1][1]
    import shutil
    return shutil.which("node") or "node"


def read_pid():
    try:
        with open(PID_FILE, "r", encoding="utf-8") as f:
            return json.load(f)
    except (OSError, ValueError):
        return {}


def write_pid(obj):
    ensure_dir(LOG_DIR)
    with open(PID_FILE, "w", encoding="utf-8") as f:
        json.dump(obj, f, ensure_ascii=False, indent=2)


def port_open(port=DEFAULT_PORT, host="127.0.0.1", timeout=1.5):
    s = socket.socket()
    s.settimeout(timeout)
    try:
        s.connect((host, port))
        return True
    except OSError:
        return False
    finally:
        s.close()


def health(port=DEFAULT_PORT, timeout=3.0):
    """直连本机 /health。

    ⚠️ 必须绕过系统代理：本机开着代理时，urllib 会把 127.0.0.1 也发给代理，
    拿到的是代理的 502 "upstream connect failed"，会让人误判成中继挂了。
    """
    opener = urllib.request.build_opener(urllib.request.ProxyHandler({}))
    try:
        with opener.open("http://127.0.0.1:%d/health" % port, timeout=timeout) as r:
            return json.loads(r.read().decode("utf-8"))
    except Exception as e:                       # noqa: BLE001 - 诊断用，任何失败都当不可用
        return {"_error": str(e)}


def log_path():
    return os.path.join(LOG_DIR, time.strftime("relay-%Y%m%d.log"))


def rotate_if_big(path, limit=8 * 1024 * 1024):
    try:
        if os.path.getsize(path) > limit:
            os.replace(path, path + ".1")
    except OSError:
        pass


# ------------------------------------------------------------------ 守护循环

def cmd_run(args):
    """守护本体：拉起 node，退出就按退避重拉。"""
    ensure_dir(LOG_DIR)
    node = find_node()
    if not os.path.isfile(SERVER_JS):
        print("[relay_svc] 找不到 %s" % SERVER_JS, file=sys.stderr)
        return 2

    env = dict(os.environ)
    if args.offline:
        env["RELAY_OFFLINE"] = "1"
        env.pop("RELAY_AUTO_OFFLINE", None)
    elif args.no_auto_offline:
        env.pop("RELAY_AUTO_OFFLINE", None)
    else:
        env["RELAY_AUTO_OFFLINE"] = "1"

    stop_flag = os.path.join(LOG_DIR, "relay.stop")
    try:
        os.remove(stop_flag)
    except OSError:
        pass

    write_pid({"guard": os.getpid(), "node": 0, "started": time.time(),
               "port": args.port, "node_exe": node})
    backoff, fast_fail = 0, 0
    print("[relay_svc] guard pid=%d node=%s" % (os.getpid(), node), flush=True)

    while True:
        if os.path.exists(stop_flag):
            print("[relay_svc] stop flag seen, exiting", flush=True)
            try:
                os.remove(stop_flag)
            except OSError:
                pass
            return 0
        lp = log_path()
        rotate_if_big(lp)
        t0 = time.time()
        with open(lp, "a", encoding="utf-8", errors="replace") as lf:
            lf.write("\n===== %s  start: %s relay/server.js\n"
                     % (time.strftime("%Y-%m-%d %H:%M:%S"), node))
            lf.flush()
            argv = [node, SERVER_JS, "--port", str(args.port)]
            if args.warm:
                argv.append("--warm")
            if args.offline:
                argv.append("--offline")
            kw = {}
            if is_windows():
                kw["creationflags"] = CREATE_NO_WINDOW
            proc = subprocess.Popen(argv, cwd=ROOT, env=env, stdout=lf,
                                    stderr=subprocess.STDOUT, stdin=subprocess.DEVNULL, **kw)
            info = read_pid() or {}
            info.update({"guard": os.getpid(), "node": proc.pid,
                         "started": info.get("started", time.time()), "port": args.port})
            write_pid(info)
            print("[relay_svc] node pid=%d port=%d" % (proc.pid, args.port), flush=True)
        rc = proc.wait()
        ran = time.time() - t0
        fast_fail = fast_fail + 1 if ran < 10 else 0
        with open(lp, "a", encoding="utf-8") as lf:
            lf.write("===== %s  exit rc=%s after %.1fs\n"
                     % (time.strftime("%Y-%m-%d %H:%M:%S"), rc, ran))
        if os.path.exists(stop_flag):
            continue
        # 端口被占（rc=1 且日志报 EADDRINUSE）时多等一会，别打出重启风暴
        backoff = min(30, 2 ** min(fast_fail, 4)) if fast_fail else 3
        time.sleep(backoff)


# ---------------------------------------------------------------- 启停/状态

def spawn_detached(extra_args):
    """用 pythonw + DETACHED_PROCESS 起守护，窗口不出现、不随终端退出。"""
    py = sys.executable
    pyw = os.path.join(os.path.dirname(py), "pythonw.exe")
    if is_windows() and os.path.isfile(pyw):
        py = pyw
    argv = [py, os.path.abspath(__file__), "run"] + extra_args
    kw = {}
    if is_windows():
        kw["creationflags"] = DETACHED_PROCESS | CREATE_NO_WINDOW
    subprocess.Popen(argv, cwd=ROOT, stdin=subprocess.DEVNULL,
                     stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
                     close_fds=True, **kw)
    return py


def cmd_start(args):
    info = read_pid()
    if proc_alive(info.get("guard")) and port_open(info.get("port") or DEFAULT_PORT):
        print("[relay_svc] 已在运行：guard=%s node=%s port=%s"
              % (info.get("guard"), info.get("node"), info.get("port")))
        return 0
    if port_open(DEFAULT_PORT):
        print("[relay_svc] 端口 %d 已被别的进程占用（可能是手动起的 node）。"
              "先停掉它再用本脚本接管。" % DEFAULT_PORT, file=sys.stderr)
        return 1
    extra = ["--port", str(args.port)]
    if args.warm:
        extra.append("--warm")
    if args.offline:
        extra.append("--offline")
    if args.no_auto_offline:
        extra.append("--no-auto-offline")
    ensure_dir(LOG_DIR)
    py = spawn_detached(extra)
    for _ in range(30):
        time.sleep(0.3)
        if port_open(args.port, timeout=0.5):
            inf = read_pid()
            print("[relay_svc] 已启动：guard=%s node=%s port=%d (python=%s)"
                  % (inf.get("guard"), inf.get("node"), args.port, py))
            print("[relay_svc] 日志：%s" % log_path())
            return 0
    print("[relay_svc] 启动超时：端口 %d 未监听，看 %s" % (args.port, log_path()),
          file=sys.stderr)
    return 1


def cmd_stop(args):
    info = read_pid()
    guard, node = info.get("guard"), info.get("node")
    if not guard and not node and not port_open(DEFAULT_PORT):
        print("[relay_svc] 没在运行")
        try:
            os.remove(PID_FILE)
        except OSError:
            pass
        return 0
    ensure_dir(LOG_DIR)
    open(os.path.join(LOG_DIR, "relay.stop"), "w").close()
    for pid, name in ((node, "node"), (guard, "guard")):
        if proc_alive(pid):
            kill_pid(pid)
            print("[relay_svc] 已终止 %s pid=%s" % (name, pid))
    for _ in range(20):
        if not port_open(DEFAULT_PORT, timeout=0.4):
            break
        time.sleep(0.2)
    try:
        os.remove(PID_FILE)
    except OSError:
        pass
    print("[relay_svc] 已停止" if not port_open(DEFAULT_PORT, timeout=0.4)
          else "[relay_svc] 端口仍在监听，可能还有别的 node 进程")
    return 0


def cmd_status(args):
    info = read_pid()
    port = int(info.get("port") or DEFAULT_PORT)
    g_alive = proc_alive(info.get("guard"))
    n_alive = proc_alive(info.get("node"))
    p_open = port_open(port)
    up = ""
    if info.get("started"):
        up = "%.1f h" % ((time.time() - float(info["started"])) / 3600.0)
    print("guard   : %s  (%s)" % (info.get("guard", "-"), "alive" if g_alive else "dead"))
    print("node    : %s  (%s)" % (info.get("node", "-"), "alive" if n_alive else "dead"))
    print("port    : %d  (%s)" % (port, "listening" if p_open else "closed"))
    print("uptime  : %s" % (up or "-"))
    if p_open:
        h = health(port)
        if "_error" in h:
            print("health  : ERROR %s" % h["_error"])
        else:
            off = h.get("offline", {})
            st = h.get("stats", {})
            print("version : %s  (relay protocol %s)"
                  % (h.get("appVersion", "?"), h.get("version", "?")))
            print("ships   : req=%s rows=%s cache_tiles=%s"
                  % (st.get("reqShips"), st.get("rowsSeen"), h.get("cache", {}).get("tiles")))
            print("offline : active=%s ships=%s failStreak=%s"
                  % (off.get("active"), off.get("snapshot", {}).get("ships"),
                     off.get("failStreak")))
    ok = g_alive and n_alive and p_open
    return 0 if ok else 3


# --------------------------------------------------------------- 开机自启

def startup_dir():
    return os.path.join(os.environ.get("APPDATA", os.path.expanduser("~")),
                        "Microsoft", "Windows", "Start Menu", "Programs", "Startup")


def autostart_cmd():
    return os.path.join(startup_dir(), "SHIPAIS Relay.cmd")


def cmd_autostart(args):
    if not is_windows():
        print("[relay_svc] 仅 Windows 支持", file=sys.stderr)
        return 1
    path = autostart_cmd()
    if args.action == "on":
        ensure_dir(startup_dir())
        py = sys.executable
        pyw = os.path.join(os.path.dirname(py), "pythonw.exe")
        if os.path.isfile(pyw):
            py = pyw
        # .cmd 必须纯 ASCII（cmd.exe 在 GBK 代码页下会把中文注释读成命令）
        body = (
            "@echo off\r\n"
            "rem SHIPAIS relay - autostart on logon (generated by tools/relay_svc.py)\r\n"
            "cd /d \"%s\"\r\n"
            "start \"\" /b \"%s\" \"%s\" start\r\n"
            % (ROOT, py, os.path.abspath(__file__))
        )
        with open(path, "w", encoding="ascii", newline="") as f:
            f.write(body)
        print("[relay_svc] 已启用开机自启：%s" % path)
        print("[relay_svc] 撤销：python tools/relay_svc.py autostart off")
        return 0
    if os.path.isfile(path):
        os.remove(path)
        print("[relay_svc] 已移除自启项：%s" % path)
    else:
        print("[relay_svc] 没有自启项")
    return 0


def cmd_logs(args):
    lp = log_path()
    if not os.path.isfile(lp):
        cands = sorted([f for f in os.listdir(LOG_DIR) if f.startswith("relay-")]) \
            if os.path.isdir(LOG_DIR) else []
        if not cands:
            print("[relay_svc] 还没有日志")
            return 1
        lp = os.path.join(LOG_DIR, cands[-1])
    with open(lp, "r", encoding="utf-8", errors="replace") as f:
        lines = f.readlines()
    print("---- %s (last %d) ----" % (lp, args.n))
    sys.stdout.write("".join(lines[-args.n:]))
    return 0


# ---------------------------------------------------------------------- main

def main():
    # 通用参数同时挂到顶层和每个子命令上：`--port 8765 run` 与 `run --port 8765`
    # 两种写法都要能用（守护进程是后者，人手敲常是前者）。
    common = argparse.ArgumentParser(add_help=False)
    common.add_argument("-p", "--port", type=int, default=DEFAULT_PORT)
    common.add_argument("--warm", action="store_true", help="启动时预热热点区域")
    common.add_argument("--offline", action="store_true", help="强制离线快照")
    common.add_argument("--no-auto-offline", action="store_true", help="只用 VOC 实时数据")

    ap = argparse.ArgumentParser(description="SHIPAIS relay 常驻守护/启停", parents=[common])
    sub = ap.add_subparsers(dest="cmd")
    for name in ("start", "stop", "restart", "status", "run"):
        sub.add_parser(name, parents=[common])
    lg = sub.add_parser("logs", parents=[common])
    lg.add_argument("-n", type=int, default=40)
    au = sub.add_parser("autostart", parents=[common])
    au.add_argument("action", choices=["on", "off"])
    args = ap.parse_args()

    cmd = args.cmd or "status"
    if cmd == "run":
        return cmd_run(args)
    if cmd == "start":
        return cmd_start(args)
    if cmd == "stop":
        return cmd_stop(args)
    if cmd == "restart":
        cmd_stop(args)
        time.sleep(0.5)
        return cmd_start(args)
    if cmd == "status":
        return cmd_status(args)
    if cmd == "logs":
        return cmd_logs(args)
    if cmd == "autostart":
        return cmd_autostart(args)
    ap.print_help()
    return 0


if __name__ == "__main__":
    sys.exit(main())
