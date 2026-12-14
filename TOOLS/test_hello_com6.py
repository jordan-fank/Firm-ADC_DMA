#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
在 PC 侧直接向 STM32 USB CDC 数据口发 HELLO，验证固件是否解析 USB 帧。

使用前必须先关闭上位机的“数据串口”（或退出上位机），否则 COM6 被占用。

运行：
  python tools/test_hello_com6.py COM6
"""

import sys
import time

import serial

HELLO = bytes.fromhex("AA 55 01 01 00 01 00 04 00 01 50 43 31 E6 74")
ACK_PREFIX = bytes.fromhex("AA 55 01 81")


def main():
    port = sys.argv[1] if len(sys.argv) > 1 else "COM6"
    print("port =", port)

    try:
        ser = serial.Serial(port, 115200, timeout=0.2)
    except Exception as exc:
        print("打开串口失败：", exc)
        print("请先关闭上位机数据串口/退出上位机，再运行本脚本。")
        return 2

    try:
        ser.reset_input_buffer()
        # 先停采集，避免固件因 STREAMING/PAUSED 返回 BUSY。
        ser.write(b"C\x00")
        time.sleep(0.8)
        ser.reset_input_buffer()

        for attempt in range(1, 4):
            ser.write(HELLO)
            time.sleep(0.6)
            data = ser.read(128)
            print("attempt {} RX: {}".format(
                attempt, data.hex(" ") if data else "<no response>"))
            if data:
                if data.startswith(ACK_PREFIX):
                    print("=> HELLO_ACK：固件 USB 分帧链路正常。")
                    return 0
                if data[:4] == bytes.fromhex("AA 55 01 7F"):
                    print("=> ERROR 帧：固件有响应，但当前拒绝 HELLO"
                          "（常见为采集忙/帧格式错）。")
                    return 0
        print("=> 没有收到任何 AA55 应答。")
        print("   说明固件没有处理 USB 接收，或主循环已停/固件不是当前版本。")
        return 1
    finally:
        ser.close()


if __name__ == "__main__":
    sys.exit(main())
