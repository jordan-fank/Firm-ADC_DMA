#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
X3E RS485 诊断 / 参数读写工具（独立于浏览器，直接占用 COM 口）

用法：
  python x3e_diag.py --port COM14 --probe
  python x3e_diag.py --port COM14 --slave 3 --dump
  python x3e_diag.py --port COM14 --slave 3 --configure --yes

注意：
  - 运行前先在上位机页面点“断开”，或关闭页面；同一 COM 口只能一个程序占用。
  - --configure 只写 RAM，不写 EEPROM（不写 +0xE000 地址）。
  - P08.00 / P08.04 / P09.06 / P09.09 是“停机生效”，写入时伺服必须停止。
"""

import argparse
import sys
import time

import serial


def crc16(data: bytes) -> int:
    crc = 0xFFFF
    for b in data:
        crc ^= b
        for _ in range(8):
            crc = (crc >> 1) ^ 0xA001 if (crc & 1) else (crc >> 1)
    return crc & 0xFFFF


def make_frame(slave: int, func: int, payload: bytes) -> bytes:
    p = bytes([slave & 0xFF, func & 0xFF]) + payload
    c = crc16(p)
    return p + bytes([c & 0xFF, (c >> 8) & 0xFF])


def extract(buf: bytes, slave: int, func: int):
    for i in range(0, max(0, len(buf) - 4)):
        if buf[i] != slave:
            continue
        f = buf[i + 1]
        if f == ((func | 0x80) & 0xFF):
            if len(buf) >= i + 5 and crc16(buf[i:i + 3]) == (buf[i + 3] | (buf[i + 4] << 8)):
                return {"exception": buf[i + 2], "consumed": i + 5}
            continue
        if f != (func & 0xFF):
            continue
        if func == 0x03:
            bc = buf[i + 2]
            if bc < 2 or bc > 250:
                continue
            total = 3 + bc + 2
        elif func in (0x06, 0x10):
            total = 8
        else:
            continue
        if len(buf) < i + total:
            continue
        fr = buf[i:i + total]
        if crc16(fr[:-2]) != (fr[-2] | (fr[-1] << 8)):
            continue
        return {"frame": fr, "consumed": i + total}
    return None


def transact(ser: serial.Serial, slave: int, func: int, payload: bytes, timeout: float = 0.35):
    req = make_frame(slave, func, payload)
    ser.reset_input_buffer()
    ser.write(req)
    ser.flush()
    t0 = time.time()
    buf = b""
    while time.time() - t0 < timeout:
        n = ser.in_waiting
        if n:
            buf += ser.read(n)
            got = extract(buf, slave, func)
            if got:
                if "exception" in got:
                    raise RuntimeError(f"Modbus 异常码 {got['exception']} (slave={slave}, func=0x{func:02X})")
                return got["frame"]
        time.sleep(0.005)
    raise TimeoutError(f"超时 slave={slave} func=0x{func:02X} req={req.hex(' ')} rx={buf.hex(' ')}")


def read_regs(ser, slave, addr, count, timeout=0.35):
    fr = transact(ser, slave, 0x03, bytes([addr >> 8, addr & 0xFF, count >> 8, count & 0xFF]), timeout)
    if fr[2] != count * 2:
        raise RuntimeError(f"字节数异常：期望 {count*2} 实际 {fr[2]}")
    return [(fr[3 + 2 * i] << 8) | fr[4 + 2 * i] for i in range(count)]


def write_reg(ser, slave, addr, value, timeout=0.45):
    transact(ser, slave, 0x06, bytes([addr >> 8, addr & 0xFF, (value >> 8) & 0xFF, value & 0xFF]), timeout)


def write_u32(ser, slave, addr, value, timeout=0.55):
    v = value & 0xFFFFFFFF
    lo = v & 0xFFFF
    hi = (v >> 16) & 0xFFFF
    payload = bytes([
        addr >> 8, addr & 0xFF, 0, 2, 4,
        (lo >> 8) & 0xFF, lo & 0xFF,
        (hi >> 8) & 0xFF, hi & 0xFF,
    ])
    transact(ser, slave, 0x10, payload, timeout)


def u32lo(lo, hi):
    return ((hi & 0xFFFF) << 16) | (lo & 0xFFFF)


def s32lo(lo, hi):
    v = u32lo(lo, hi)
    return v - 0x100000000 if v & 0x80000000 else v


def open_port(port, baud, stopbits):
    return serial.Serial(
        port=port,
        baudrate=baud,
        bytesize=8,
        parity=serial.PARITY_NONE,
        stopbits=serial.STOPBITS_TWO if stopbits == 2 else serial.STOPBITS_ONE,
        timeout=0.05,
        write_timeout=0.5,
    )


def probe(port, bauds, stops, slaves):
    for baud in bauds:
        for stop in stops:
            try:
                ser = open_port(port, baud, stop)
            except Exception as e:
                print(f"[OPEN FAIL] {port} {baud}-8-N-{stop}: {e}")
                return None
            time.sleep(0.15)
            for slave in slaves:
                try:
                    regs = read_regs(ser, slave, 0x1529, 1, 0.25)
                    print(f"[OK] {baud}-8-N-{stop} slave={slave} P21.41(故障码)={regs[0]}")
                    return ser, baud, stop, slave
                except Exception as e:
                    print(f"[--] {baud}-8-N-{stop} slave={slave}: {e}")
            ser.close()
    return None


def dump(ser, slave):
    print("\n===== 寄存器读取 =====")
    try:
        r = read_regs(ser, slave, 0x0008, 2)
        p0008 = u32lo(r[0], r[1])
        print(f"P00.08 每转指令单位       = {p0008}  (0x{p0008:08X})")
        if p0008 == 0:
            rn = read_regs(ser, slave, 0x000A, 2)
            rd = read_regs(ser, slave, 0x000C, 2)
            print(f"  P00.10 齿轮分子         = {u32lo(rn[0], rn[1])}")
            print(f"  P00.12 齿轮分母         = {u32lo(rd[0], rd[1])}")
    except Exception as e:
        print(f"P00.08 读取失败: {e}")

    try:
        r = read_regs(ser, slave, 0x0800, 10)
        print(f"P08.00 执行方式           = {r[0]}  (0=单次,1=循环,2=DI切换,3=通信切换,4=单次连续,5=循环连续)")
        print(f"P08.01 起始段             = {r[1]}")
        print(f"P08.02 终点段             = {r[2]}")
        print(f"P08.03                   = {r[3]}")
        print(f"P08.04 指令类型           = {r[4]}  (0=相对,1=绝对)")
        print(f"P08.05 等待时间单位       = {r[5]}")
        print(f"P08.06 第1段位移          = {s32lo(r[6], r[7])}")
        print(f"P08.08 第1段速度          = {r[8]} rpm")
        print(f"P08.09 第1段加减速        = {r[9]} ms")
    except Exception as e:
        print(f"P08 组读取失败: {e}")

    try:
        r = read_regs(ser, slave, 0x140B, 1)
        print(f"P20.11 通信选段           = {r[0]}  (0=无操作，1=第1段)")
    except Exception as e:
        print(f"P20.11 读取失败: {e}")

    try:
        r = read_regs(ser, slave, 0x0906, 6)
        print(f"P09.06 通信DI使能2        = 0x{r[0]:04X}  bit9(DI25)={'1' if r[0] & 0x0200 else '0'}")
        print(f"P09.07 通信DI使能3        = 0x{r[1]:04X}")
        print(f"P09.08 通信DI使能4        = 0x{r[2]:04X}")
        print(f"P09.09 通信DO使能1        = 0x{r[3]:04X}  bit7(COIN)={'1' if r[3] & 0x0080 else '0'}")
        print(f"P09.10 通信DO使能2        = 0x{r[4]:04X}")
        print(f"P09.11 通信保持时间       = {r[5]} s  (0 表示 0.5 s)")
    except Exception as e:
        print(f"P09 组读取失败: {e}")

    try:
        r = read_regs(ser, slave, 0x042F, 2)
        print(f"P04.47 定位完成范围       = {r[0]} P")
        print(f"P04.48 定位完成输出设定   = {r[1]}")
    except Exception as e:
        print(f"P04.47/48 读取失败: {e}")

    try:
        r = read_regs(ser, slave, 0x1529, 1)
        print(f"P21.41 故障码             = {r[0]}")
    except Exception as e:
        print(f"P21.41 读取失败: {e}")

    try:
        r = read_regs(ser, slave, 0x1500, 3)
        print(f"P21.00 伺服状态           = 0x{r[0]:04X}")
        print(f"P21.01 电机转速           = {s32lo(r[1], r[2])} rpm")
    except Exception as e:
        print(f"P21.00/01 读取失败: {e}")

    try:
        r = read_regs(ser, slave, 0x150F, 6)
        print(f"P21.15 指令计数           = {s32lo(r[0], r[1])}")
        print(f"P21.17 反馈计数           = {s32lo(r[2], r[3])}")
        print(f"P21.19 位置偏差           = {s32lo(r[4], r[5])}")
    except Exception as e:
        print(f"P21.15/17/19 读取失败: {e}")


def configure(ser, slave, apply):
    print("\n===== 配置检查 / 写入 =====")
    print("读取当前值...")
    p08 = read_regs(ser, slave, 0x0800, 10)
    p09 = read_regs(ser, slave, 0x0906, 6)
    print(f"当前: P08.00={p08[0]} P08.01={p08[1]} P08.02={p08[2]} P08.04={p08[4]} "
          f"P09.06=0x{p09[0]:04X} P09.09=0x{p09[3]:04X}")

    mode = p08[0]
    issues = []
    if mode == 0:
        if p08[1] != 1:
            issues.append(f"P08.01={p08[1]} 不是 1")
        if p08[2] != 1:
            issues.append(f"P08.02={p08[2]} 不是 1")
    elif mode == 3:
        # 通信切换：软件每步写 P20.11=1 选段，P08.01/02 不参与
        pass
    else:
        issues.append(f"P08.00={mode} 不是 0（单次）或 3（通信切换）")
    if p08[4] != 0:
        issues.append(f"P08.04={p08[4]} 不是相对位置")
    if not (p09[0] & 0x0200):
        issues.append("P09.06 bit9=0，DI25 未启用")
    if not (p09[3] & 0x0080):
        issues.append("P09.09 bit7=0，COIN 未启用")

    if not issues:
        print("配置检查：全部通过，无需写入。")
        return

    print("发现问题：")
    for x in issues:
        print("  - " + x)

    if not apply:
        print("\n未加 --yes，仅检查不写入。")
        return

    print("\n写入（只写 RAM，停机生效）：")
    if mode == 0:
        # 先确保起始段 <= 终点段
        if p08[1] != 1:
            write_reg(ser, slave, 0x0801, 1)
            print("  写 P08.01 = 1")
        if p08[2] != 1:
            write_reg(ser, slave, 0x0802, 1)
            print("  写 P08.02 = 1")
    elif mode not in (0, 3):
        print("  P08.00 不是 0/3，未自动改写；请先在面板改到单次或通信切换模式。")
    if p08[4] != 0:
        write_reg(ser, slave, 0x0804, 0)
        print("  写 P08.04 = 0")
    if not (p09[0] & 0x0200):
        write_reg(ser, slave, 0x0906, p09[0] | 0x0200)
        print(f"  写 P09.06 = 0x{(p09[0] | 0x0200):04X}")
    if not (p09[3] & 0x0080):
        write_reg(ser, slave, 0x0909, p09[3] | 0x0080)
        print(f"  写 P09.09 = 0x{(p09[3] | 0x0080):04X}")

    print("\n写入后回读：")
    dump(ser, slave)


def single_step(ser, slave, units, rpm, accel):
    mode = read_regs(ser, slave, 0x0800, 1)[0]
    fb0 = s32lo(*read_regs(ser, slave, 0x1511, 2))
    print(f"P08.00={mode}, 起点 P21.17={fb0}，写入单步 {units} 单位 / {rpm} rpm / {accel} ms ...")
    write_u32(ser, slave, 0x0806, units)
    write_reg(ser, slave, 0x0808, rpm)
    write_reg(ser, slave, 0x0809, accel)
    if mode == 3:
        write_reg(ser, slave, 0x140B, 1)
        print("  写 P20.11 = 1（选第 1 段）")
        time.sleep(0.02)
    write_reg(ser, slave, 0x3608, 0x0200)
    print("  已触发 DI25，等待 0.45 s ...")
    time.sleep(0.45)
    fb1 = s32lo(*read_regs(ser, slave, 0x1511, 2))
    try:
        st = read_regs(ser, slave, 0x3688, 1, 0.25)[0]
    except Exception:
        st = -1
    write_reg(ser, slave, 0x3608, 0)
    print(f"终点 P21.17={fb1}，增量 {fb1 - fb0} 计数 = {(fb1 - fb0) / 32768:.6f} mm，COIN=0x{st:02X}")
    print("已释放 DI25。")


def main():
    ap = argparse.ArgumentParser(description="X3E RS485 诊断/参数读写")
    ap.add_argument("--port", default="COM14")
    ap.add_argument("--slave", type=int, default=1)
    ap.add_argument("--baud", type=int, default=9600)
    ap.add_argument("--stopbits", type=int, default=2, choices=[1, 2])
    ap.add_argument("--probe", action="store_true", help="扫描波特率/停止位/站号")
    ap.add_argument("--dump", action="store_true", help="读取全部关键参数")
    ap.add_argument("--configure", action="store_true", help="检查并（配合 --yes）写入 DI25/COIN 等")
    ap.add_argument("--single-step", action="store_true", help="发一步（会移动平台，需 --yes）")
    ap.add_argument("--units", type=int, default=27, help="单步指令单位，27=0.3mm@90脉冲/mm")
    ap.add_argument("--rpm", type=int, default=50)
    ap.add_argument("--accel", type=int, default=10, help="加减速 ms")
    ap.add_argument("--yes", action="store_true", help="真正执行写入/运动")
    ap.add_argument("--write", nargs=2, metavar=("ADDR", "VALUE"), help="写单个 16 位寄存器，如 --write 0x0801 1")
    ap.add_argument("--write32", nargs=2, metavar=("ADDR", "VALUE"), help="写 32 位寄存器（低字在前）")
    args = ap.parse_args()

    ser = None
    if args.probe:
        got = probe(args.port, [9600, 19200, 38400, 57600, 115200], [2, 1], list(range(1, 11)))
        if not got:
            print("\n未找到可响应的站号/波特率组合。检查 A/B、GND、终端电阻、驱动是否上电。")
            return 1
        ser, baud, stop, slave = got
        print(f"\n锁定：{args.port} {baud}-8-N-{stop} slave={slave}")
        dump(ser, slave)
        ser.close()
        return 0

    try:
        ser = open_port(args.port, args.baud, args.stopbits)
    except Exception as e:
        print(f"[OPEN FAIL] {args.port} {args.baud}-8-N-{args.stopbits}: {e}")
        print("常见原因：上位机页面/其它软件仍占用 COM 口。请先在页面点“断开”或关闭页面。")
        return 2
    time.sleep(0.15)

    try:
        if args.dump or args.configure or args.single_step:
            # 先确认站号能响应
            read_regs(ser, args.slave, 0x1529, 1, 0.3)
        if args.dump:
            dump(ser, args.slave)
        if args.configure:
            configure(ser, args.slave, args.yes)
        if args.single_step:
            if not args.yes:
                print("单步会移动平台；确认行程安全后加 --yes。")
                return 4
            single_step(ser, args.slave, args.units, args.rpm, args.accel)
        if args.write:
            addr = int(args.write[0], 0)
            val = int(args.write[1], 0)
            write_reg(ser, args.slave, addr, val)
            print(f"写入 0x{addr:04X} = {val} 完成")
        if args.write32:
            addr = int(args.write32[0], 0)
            val = int(args.write32[1], 0)
            write_u32(ser, args.slave, addr, val)
            print(f"写入 32 位 0x{addr:04X} = {val} 完成")
    except Exception as e:
        print(f"[ERROR] {e}")
        return 3
    finally:
        try:
            ser.close()
        except Exception:
            pass
    return 0


if __name__ == "__main__":
    sys.exit(main())
