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

⚠️ prov 走的是固件的行协议：先发 'W'，再发 "<ssid>\\t<pass>\\n"。
   --from-file 是为"不想在命令行/日志里出现密码"准备的，文件内容两行。
"""

import argparse
import sys
import time

import serial


def open_port(port, baud):
    # 显式保持 DTR/RTS 为高：拉低会触发 USB-Serial/JTAG 的芯片复位
    s = serial.Serial()
    s.port = port
    s.baudrate = baud
    s.timeout = 0.3
    s.open()
    s.dtr = True
    s.rts = True
    time.sleep(0.15)
    return s


def send_bytes(s, data, settle=0.4):
    s.write(data)
    s.flush()
    time.sleep(settle)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("-p", "--port", default="COM28")
    ap.add_argument("--baud", type=int, default=115200)
    sub = ap.add_subparsers(dest="what", required=True)

    c = sub.add_parser("cmd", help="发一个调试命令字符")
    c.add_argument("ch", help="w/b/i/d/t/h 之一")

    p = sub.add_parser("prov", help="串口配网")
    p.add_argument("--ssid")
    p.add_argument("--pass", dest="password", default="")
    p.add_argument("--from-file", help="两行文本：第一行 SSID，第二行密码")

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
        send_bytes(s, b"W", 0.3)
        send_bytes(s, (ssid + "\t" + pw + "\n").encode("utf-8"), 0.8)
        s.close()
        # 只回显 SSID 与密码长度，绝不打印密码本身
        print(f"prov sent: ssid={ssid!r} pass_len={len(pw)}")
        return

    s = open_port(a.port, a.baud)
    send_bytes(s, a.ch.encode("ascii"), 0.6)
    s.close()
    print(f"sent {a.ch!r}")


if __name__ == "__main__":
    main()
