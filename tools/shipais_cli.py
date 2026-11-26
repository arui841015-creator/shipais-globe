"""
shipais_cli.py —— 串口侧的真机调试入口（与 main/apps/shipais_dbg.c 的命令表一一对应）

为什么不用触摸：这块屏是单点电容屏，手上没有第二个人配合时，脚本没法"点某艘船"。
固件里用 sdgoods_tap_synth 做了几个合成手势，这里只负责把命令字符发下去。

用法：
    python tools/shipais_cli.py -p COM28 cmd w            # 打开配网页
    python tools/shipais_cli.py -p COM28 cmd i            # 打印网络/船数状态
    python tools/shipais_cli.py -p COM28 cmd h            # 选中第一艘可见船（弹浮窗）
    python tools/shipais_cli.py -p COM28 cmd d            # 合成拖动 60px（转球）
    python tools/shipais_cli.py -p COM28 cmd t            # 点屏幕中心（切档）
    python tools/shipais_cli.py -p COM28 prov --ssid XXX --pass YYY
    python tools/shipais_cli.py -p COM28 prov --from-file cred.txt   # 两行：ssid / pass

⚠️ prov 的线路协议：先发 'W'，再发 HEX("<ssid>\\t<pass>") + '#'。
   不能发明文行 + 换行 —— 平台串口分发只转发可打印 ASCII（32..126），
   TAB/LF 在分发层被丢掉，行协议永远等不到换行（见 shipais_dbg.c 的 prov_finish 注释）。
   --from-file 是为"不想在命令行/日志里出现密码"准备的，文件内容两行。
   --watch N 会在发完后继续读 N 秒设备日志（同一个句柄，才看得到结果）。
"""

import argparse
import sys
import time

import serial


def open_port(port, baud):
    """打开串口，**不要碰 DTR/RTS**。

    踩过的坑：在这块 USB-Serial/JTAG 上，open 之后再写 s.dtr / s.rts（哪怕写的是
    同样的 True）都会让 CDC 线路状态变化，芯片立刻 `rst:0x15 USB_UART_CHIP_RESET`
    重启 —— 于是刚发下去的命令字符落在 bootloader 阶段被丢掉，表现为"命令没反应"。
    默认 open（不赋值）不会触发复位，截屏脚本一直这么用。
    """
    for i in range(20):
        try:
            return serial.Serial(port, baud, timeout=0.3)
        except serial.SerialException:
            if i == 19:
                raise
            time.sleep(0.3)


def send_bytes(s, data, settle=0.4):
    s.write(data)
    s.flush()
    time.sleep(settle)


def drain(s, secs):
    """在同一个 handle 上把设备日志读出来（避免"发完命令就关端口"看不到结果）。"""
    buf = bytearray()
    end = time.time() + secs
    while time.time() < end:
        chunk = s.read(4096)
        if chunk:
            buf.extend(chunk)
    sys.stdout.write(buf.decode("utf-8", "replace"))
    sys.stdout.write("[log] %d bytes\n" % len(buf))


def wait_console(s, timeout=8.0, quiet=0.9):
    """等设备控制台就绪后返回，**不要一发完命令就以为它收到了**。

    坑：这块 USB-Serial/JTAG 在**关闭句柄**时 CDC 线路状态掉落，会让芯片
    `rst:0x15 USB_UART_CHIP_RESET` 复位；于是「上一次脚本刚跑完」等于「芯片刚开始
    重启」。如果下一次脚本一打开就往里写命令字符，字符落在 bootloader 阶段被丢掉，
    表现为"命令没反应/配网没生效"。

    判定就绪有两种情况，谁先到都算：
      · 看到平台横幅 `bsp-console: ready`（真正刚重启过）；
      · 串口连续 quiet 秒没有任何输出（芯片早就在跑，应用不会主动打日志）。
    """
    buf = bytearray()
    t_end = time.time() + timeout
    last_data = time.time()
    while time.time() < t_end:
        chunk = s.read(2048)
        if chunk:
            buf.extend(chunk)
            last_data = time.time()
            if b"bsp-console: ready" in buf:
                return True
        elif time.time() - last_data > quiet:
            return True
    return False


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("-p", "--port", default="COM28")
    ap.add_argument("--baud", type=int, default=115200)
    sub = ap.add_subparsers(dest="what", required=True)

    c = sub.add_parser("cmd", help="发一个调试命令字符")
    c.add_argument("ch", help="w/b/i/d/t/h 之一")
    c.add_argument("--watch", type=float, default=0.0, help="发完继续读 N 秒设备日志")

    p = sub.add_parser("prov", help="串口配网")
    p.add_argument("--ssid")
    p.add_argument("--pass", dest="password", default="")
    p.add_argument("--from-file", help="两行文本：第一行 SSID，第二行密码")
    p.add_argument("--watch", type=float, default=0.0, help="发完继续读 N 秒设备日志")

    a = ap.parse_args()

    if a.what == "prov":
        if a.from_file:
            lines = open(a.from_file, "r", encoding="utf-8").read().splitlines()
            ssid = lines[0].strip()
            pw = lines[1] if len(lines) > 1 else ""
        else:
            ssid, pw = a.ssid, a.password
        if not ssid:
            sys.exit("prov 需要 --ssid 或 --from-file")
        s = open_port(a.port, a.baud)
        wait_console(s)
        # 负载必须编码成十六进制并以 '#' 收尾：平台串口分发只转发可打印 ASCII，
        # TAB/LF 在分发层就被丢掉，明文行协议永远等不到换行（详见 shipais_dbg.c）。
        payload = (ssid + "\t" + pw).encode("utf-8")
        send_bytes(s, b"W", 0.3)
        send_bytes(s, payload.hex().encode("ascii") + b"#", 0.8)
        # 只回显 SSID 与密码长度，绝不打印密码本身
        print(f"prov sent: ssid={ssid!r} pass_len={len(pw)}")
        if a.watch:
            drain(s, a.watch)
        s.close()
        return

    s = open_port(a.port, a.baud)
    wait_console(s)
    send_bytes(s, a.ch.encode("ascii"), 0.6)
    if a.watch:
        drain(s, a.watch)
    s.close()
    print(f"sent {a.ch!r}")


if __name__ == "__main__":
    main()
