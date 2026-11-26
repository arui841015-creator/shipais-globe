#!/usr/bin/env python3
"""抓取设备串口输出（带可选复位），用于烧录后验证启动日志。

用法：
    python tools/serial_capture.py COM28 --secs 8
    python tools/serial_capture.py COM28 --secs 8 --reset     # 先复位再从第一行开始抓
    python tools/serial_capture.py COM28 --secs 8 --out log.txt

为什么单独写一个：`idf.py monitor` 是交互式的（需要 Ctrl+] 退出），
在自动化/CI 里会挂住；这里只做「读一段时间就退出」。

关于复位（实测结论，踩过坑）：本机是 **USB-Serial/JTAG**（VID 303A:1001），
不是外置 CH340。复位时序必须这样写：
    1) 正常 open（pyserial 默认把 DTR/RTS 拉高）
    2) 再把 DTR=RTS=False —— 这一步的**电平跳变**才会真正复位芯片，
       日志里可见 `rst:0x15 (USB_UART_CHIP_RESET)`
    3) 在**同一个 handle** 上一直读，CDC 不会重新枚举，能收到 bootloader 首行
反过来（open 前就设 dtr=False/rts=False，或复位后重开端口）会拿到 0 字节：
前者不复位、应用早已启动完毕不打印；后者错过全部启动日志。
"""

import argparse
import sys
import time

try:
    import serial
except ImportError:
    sys.stderr.write("需要 pyserial（在 ESP-IDF 的 python_env 里自带）\n")
    raise SystemExit(2)


def _open(port, baud):
    """正常打开（保持 pyserial 默认的 DTR/RTS 高电平）。"""
    ser = serial.Serial()
    ser.port = port
    ser.baudrate = baud
    ser.timeout = 0.2
    ser.open()
    return ser


def reset_chip(ser):
    """同一个 handle 上做复位：DTR/RTS 高 → 低 的电平跳变 = USB_UART_CHIP_RESET。"""
    ser.dtr = False
    ser.rts = False
    time.sleep(0.1)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("port")
    ap.add_argument("--secs", type=float, default=8.0)
    ap.add_argument("--baud", type=int, default=115200)
    ap.add_argument("--reset", action="store_true", help="先复位芯片再读（从第一行开始）")
    ap.add_argument("--send", default=None, metavar="CHAR",
                    help="打开后先发该字符（固件串口调试命令），再读日志；与 --reset 互斥使用")
    ap.add_argument("--out", help="同时写入该文件（UTF-8）")
    args = ap.parse_args()

    ser = _open(args.port, args.baud)
    if args.reset:
        reset_chip(ser)
    # 不复位时**什么都不要写 dtr/rts**：open 默认把它们拉高，再赋值（哪怕赋 False）
    # 会产生电平跳变 → rst:0x15 复位，于是"抓当前状态"变成"抓开机日志"。
    if args.send:
        time.sleep(0.25)          # 让 CDC 线路稳定，避免首字符被丢
        ser.write(args.send.encode("ascii"))
        ser.flush()

    buf = bytearray()
    end = time.time() + args.secs
    while time.time() < end:
        chunk = ser.read(8192)
        if chunk:
            buf.extend(chunk)
    ser.close()

    text = buf.decode("utf-8", "replace")
    sys.stdout.write(text)
    if args.out:
        with open(args.out, "w", encoding="utf-8") as f:
            f.write(text)
    sys.stdout.write("\n[serial_capture] %d bytes\n" % len(buf))
    return 0


if __name__ == "__main__":
    sys.exit(main())
