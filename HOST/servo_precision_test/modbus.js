"use strict";
/* ============================================================
   modbus.js — Web Serial + Modbus RTU 主站
   面向禾川 SV-X3E：9600-8-N-2，功能码 03/06/10
   ============================================================ */
window.X3E = window.X3E || {};

(function () {
  const X = window.X3E;

  function sleep(ms) {
    return new Promise((resolve) => setTimeout(resolve, ms));
  }

  function crc16(bytes) {
    let crc = 0xFFFF;
    for (let i = 0; i < bytes.length; i++) {
      crc ^= bytes[i];
      for (let b = 0; b < 8; b++) {
        crc = crc & 1 ? (crc >> 1) ^ 0xA001 : crc >> 1;
      }
    }
    return crc & 0xFFFF;
  }

  function u16be(bytes, i) {
    return ((bytes[i] << 8) | bytes[i + 1]) & 0xFFFF;
  }

  function s16(v) {
    return v & 0x8000 ? v - 0x10000 : v;
  }

  /* X3E 32 位参数：低 16 位在前（低地址），高 16 位在后 */
  function u32lo(lo, hi) {
    return ((hi & 0xFFFF) * 0x10000) + (lo & 0xFFFF);
  }

  function s32lo(lo, hi) {
    const v = u32lo(lo, hi);
    return v & 0x80000000 ? v - 0x100000000 : v;
  }

  function toWords32(value) {
    const v = value >>> 0;
    return [v & 0xFFFF, (v >>> 16) & 0xFFFF];
  }

  function toHex(bytes) {
    return Array.from(bytes).map((b) => b.toString(16).toUpperCase().padStart(2, "0")).join(" ");
  }

  class ModbusMaster {
    constructor(opts) {
      opts = opts || {};
      this.name = opts.name || "X3E";
      this.opts = Object.assign({
        baudRate: 9600,
        dataBits: 8,
        stopBits: 2,
        parity: "none",
        timeout: 450,
        interFrame: 7,
        logFrames: false
      }, opts);
      this.port = null;
      this.reader = null;
      this.writer = null;
      this.connected = false;
      this.rx = new Uint8Array(0);
      this.chain = Promise.resolve();
      this._closing = false;
      this.onDisconnect = null;
      this.rxBytes = 0;
      this.txBytes = 0;
      this.portLabel = "";
    }

    async connect() {
      if (!("serial" in navigator)) {
        throw new Error("当前浏览器不支持 Web Serial，请使用 Chrome 或 Edge");
      }
      if (this.connected) return;

      const port = await navigator.serial.requestPort();
      await port.open({
        baudRate: this.opts.baudRate,
        dataBits: this.opts.dataBits,
        stopBits: this.opts.stopBits,
        parity: this.opts.parity,
        flowControl: "none",
        bufferSize: 4096
      });

      this.port = port;

      const info = port.getInfo ? port.getInfo() : {};
      this.portLabel = info.usbVendorId
        ? `USB ${info.usbVendorId.toString(16).padStart(4, "0")}:${(info.usbProductId || 0).toString(16).padStart(4, "0")}`
        : "串口";

      /* FTDI/CH340 等 USB-RS485 适配器常需要 DTR/RTS 置位才收发；
         pyserial 默认会拉高，Web Serial 默认可能为低。 */
      let sigBefore = null;
      try {
        if (port.getSignals) sigBefore = await port.getSignals();
      } catch (e) { /* ignore */ }
      if (sigBefore) {
        this.portLabel += ` · 原DTR=${sigBefore.dataTerminalReady ? 1 : 0}/RTS=${sigBefore.requestToSend ? 1 : 0}`;
      }

      this.signalsSet = false;
      try {
        if (port.setSignals) {
          await port.setSignals({ dataTerminalReady: true, requestToSend: true });
          this.signalsSet = true;
          this.portLabel += " · DTR/RTS on";
        } else {
          this.portLabel += " · 无 setSignals API";
        }
      } catch (e) {
        this.portLabel += " · DTR/RTS 设置失败";
      }

      this.writer = port.writable.getWriter();
      this.reader = port.readable.getReader();
      this.connected = true;
      this.rx = new Uint8Array(0);
      this._closing = false;

      await sleep(40);
      this._readLoop();
      return true;
    }

    async _readLoop() {
      try {
        while (this.connected && this.reader) {
          const { value, done } = await this.reader.read();
          if (done) break;
          if (value && value.length) {
            this.rxBytes += value.length;
            const merged = new Uint8Array(this.rx.length + value.length);
            merged.set(this.rx);
            merged.set(value, this.rx.length);
            this.rx = merged.length > 16384 ? merged.slice(merged.length - 16384) : merged;
          }
        }
      } catch (err) {
        if (this.connected && !this._closing) {
          console.warn("[" + this.name + "] 串口读取异常", err);
        }
      } finally {
        if (this.connected) {
          this.connected = false;
          if (this.onDisconnect) {
            try { this.onDisconnect(); } catch (e) { /* ignore */ }
          }
        }
      }
    }

    async disconnect() {
      if (!this.connected && !this.port) return;
      this._closing = true;
      this.connected = false;
      try { if (this.reader) await this.reader.cancel(); } catch (e) { /* ignore */ }
      try { if (this.reader) this.reader.releaseLock(); } catch (e) { /* ignore */ }
      try { if (this.writer) this.writer.releaseLock(); } catch (e) { /* ignore */ }
      try { if (this.port) await this.port.close(); } catch (e) { /* ignore */ }
      this.reader = null;
      this.writer = null;
      this.port = null;
      this.rx = new Uint8Array(0);
    }

    buildFrame(slave, func, payload) {
      const frame = new Uint8Array(2 + payload.length + 2);
      frame[0] = slave & 0xFF;
      frame[1] = func & 0xFF;
      frame.set(payload, 2);
      const crc = crc16(frame.subarray(0, frame.length - 2));
      frame[frame.length - 2] = crc & 0xFF;
      frame[frame.length - 1] = (crc >> 8) & 0xFF;
      return frame;
    }

    _extract(slave, func) {
      const buf = this.rx;
      for (let i = 0; i <= buf.length - 5; i++) {
        if (buf[i] !== slave) continue;
        const f = buf[i + 1];

        if (f === ((func | 0x80) & 0xFF)) {
          if (buf.length >= i + 5 && crc16(buf.subarray(i, i + 3)) === u16be(buf, i + 3)) {
            return { exception: buf[i + 2], consumed: i + 5 };
          }
          continue;
        }
        if (f !== (func & 0xFF)) continue;

        let total = 0;
        if (func === 0x03) {
          const byteCount = buf[i + 2];
          if (byteCount < 2 || byteCount > 250) continue;
          total = 3 + byteCount + 2;
        } else if (func === 0x06 || func === 0x10) {
          total = 8;
        } else {
          continue;
        }
        if (buf.length < i + total) continue;
        const frame = buf.slice(i, i + total);
        if (crc16(frame.subarray(0, total - 2)) !== u16be(frame, total - 2)) continue;
        return { frame, consumed: i + total };
      }
      return null;
    }

    _enqueue(fn) {
      const run = this.chain.then(fn, fn);
      this.chain = run.then(() => {}, () => {});
      return run;
    }

    async request(slave, func, payload, timeout, retries) {
      const t = timeout || this.opts.timeout;
      const r = retries === undefined ? 1 : retries;
      let lastErr = null;
      for (let attempt = 0; attempt <= r; attempt++) {
        try {
          return await this._requestOnce(slave, func, payload, t);
        } catch (err) {
          lastErr = err;
          if (attempt < r) await sleep(40);
        }
      }
      throw lastErr || new Error("Modbus 请求失败");
    }

    async _requestOnce(slave, func, payload, timeout) {
      return this._enqueue(async () => {
        if (!this.connected || !this.writer) throw new Error(this.name + " 未连接");

        const req = this.buildFrame(slave, func, payload);
        this.rx = new Uint8Array(0);

        if (this.opts.logFrames) {
          console.debug("TX " + this.name + " " + toHex(req));
        }

        try {
          await this.writer.write(req);
          this.txBytes += req.length;
        } catch (err) {
          throw new Error("串口写入失败：" + err.message);
        }

        const t0 = performance.now();
        while (performance.now() - t0 < timeout) {
          const found = this._extract(slave, func);
          if (found) {
            if (found.frame && this.opts.logFrames) {
              console.debug("RX " + this.name + " " + toHex(found.frame));
            }
            await sleep(this.opts.interFrame);
            if (found.exception !== undefined) {
              throw new Error(
                "Modbus 异常码 " + found.exception +
                "（站号 " + slave + "，功能码 0x" + func.toString(16).toUpperCase() + "）"
              );
            }
            return found.frame;
          }
          await sleep(4);
        }

        throw new Error(
          "Modbus 超时（" + this.name + "，站号 " + slave +
          "，功能码 0x" + func.toString(16).toUpperCase() + "，" + timeout + "ms）"
        );
      });
    }

    async readHolding(slave, addr, count, timeout, retries) {
      const payload = new Uint8Array([
        (addr >> 8) & 0xFF, addr & 0xFF,
        (count >> 8) & 0xFF, count & 0xFF
      ]);
      const frame = await this.request(slave, 0x03, payload, timeout || 650,
        retries === undefined ? 1 : retries);
      const byteCount = frame[2];
      if (byteCount !== count * 2) {
        throw new Error("返回字节数异常：期望 " + (count * 2) + "，实际 " + byteCount);
      }
      const regs = [];
      for (let i = 0; i < count; i++) regs.push(u16be(frame, 3 + i * 2));
      return regs;
    }

    async writeSingle(slave, addr, value, timeout) {
      const v = value & 0xFFFF;
      const payload = new Uint8Array([
        (addr >> 8) & 0xFF, addr & 0xFF,
        (v >> 8) & 0xFF, v & 0xFF
      ]);
      await this.request(slave, 0x06, payload, timeout || 700, 1);
    }

    async writeMultiple(slave, addr, values, timeout) {
      const n = values.length;
      const payload = new Uint8Array(5 + n * 2);
      payload[0] = (addr >> 8) & 0xFF;
      payload[1] = addr & 0xFF;
      payload[2] = 0;
      payload[3] = n & 0xFF;
      payload[4] = (n * 2) & 0xFF;
      for (let i = 0; i < n; i++) {
        const v = values[i] & 0xFFFF;
        payload[5 + i * 2] = (v >> 8) & 0xFF;
        payload[6 + i * 2] = v & 0xFF;
      }
      await this.request(slave, 0x10, payload, timeout || 800, 1);
    }
  }

  X.crc16 = crc16;
  X.u16be = u16be;
  X.s16 = s16;
  X.u32lo = u32lo;
  X.s32lo = s32lo;
  X.toWords32 = toWords32;
  X.toHex = toHex;
  X.sleep = sleep;
  X.ModbusMaster = ModbusMaster;
})();
