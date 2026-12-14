"use strict";
/* ============================================================
   app.js — SV-X3E 伺服精度测试台
   ------------------------------------------------------------
   测试方法：
     1. 写 P08.06 = ±(step_mm × 脉冲/mm) 的 32 位相对位移；
     2. 写 0x3608 = 0x0200 触发 DI25（内部多段位置使能）；
     3. 轮询 0x3688 bit7（COIN），到位后释放 DI25；
     4. 每步读 P21.15 / P21.17 / P21.19（指令/反馈/偏差）；
     5. 外部量具读数由操作员录入，机械精度以外部读数为准。
   ============================================================ */

(function () {
  const $ = (id) => document.getElementById(id);
  const X = window.X3E;
  const sleep = X.sleep;

  /* ---------------- 寄存器 ---------------- */
  const REG = {
    P0008: 0x0008,
    P0010: 0x000A,
    P0012: 0x000C,
    P0447: 0x042F,
    P0448: 0x0430,
    P0800: 0x0800,
    P0801: 0x0801,
    P0802: 0x0802,
    P0804: 0x0804,
    P0806: 0x0806,
    P0808: 0x0808,
    P0809: 0x0809,
    P0906: 0x0906,
    P0909: 0x0909,
    P090B: 0x090B,
    P2011: 0x140B,
    DI_WRITE2: 0x3608,
    DO_READ1: 0x3688,
    P1500: 0x1500,
    P1501: 0x1501,
    P150F: 0x150F,
    P1529: 0x1529
  };

  const DI25_BIT = 0x0200;
  const COIN_BIT = 0x0080;

  const MODE_TEXT = {
    0: "0 单次运行",
    1: "1 循环运行",
    2: "2 DI 切换",
    3: "3 通信切换",
    4: "4 单次连续",
    5: "5 循环连续"
  };

  const ALARM_TEXT = {
    0: "正常",
    1: "超速",
    2: "主电路过压",
    3: "主电路欠压",
    4: "位置超差",
    5: "驱动器过热",
    7: "驱动禁止异常",
    8: "位置偏差计数器溢出",
    11: "IPM 模块故障",
    13: "驱动器/电机过负载",
    14: "制动故障",
    18: "继电器故障",
    21: "FPGA 模块故障",
    29: "用户转矩过载",
    42: "AC 输入电压过低",
    47: "上电主电路电压过高",
    48: "电子齿轮设定错误",
    50: "编码器通信故障"
  };

  const C_EXT = "#3987e5";
  const C_FB = "#d95926";

  const KEY_SETTINGS = "svx3e_precision_settings_v1";
  const KEY_RUN = "svx3e_precision_last_run_v1";

  const CFG_DEFAULTS = {
    slave: 3,
    stepMm: 0.3,
    count: 100,
    dir: 1,
    speedRpm: 100,
    accelMs: 10,
    writeAccel: false,
    settleMs: 60,
    timeoutMs: 3000,
    maxTravel: 40,
    lead: 4,
    cpr: 131072,
    useUnitsOverride: false,
    unitsOverride: null,
    extStart: 0,
    extEnd: null,
    thresholdUm: 0,
    stepByStep: false,
    logFrames: false
  };

  /* ---------------- 状态 ---------------- */
  const S = {
    connected: false,
    master: null,
    slave: 3,
    cfg: Object.assign({}, CFG_DEFAULTS),
    params: {
      unitsPerRev: null,
      unitsPerRevRaw: null,
      gearNum: null,
      gearDen: null,
      p0800: null,
      p0801: null,
      p0802: null,
      p0804: null,
      p0808: null,
      p0809: null,
      p0447: null,
      p0448: null,
      p0906: null,
      p0909: null,
      p0911: null,
      p2011: null,
      alarm: null,
      servoStatus: null,
      speed: null,
      criticalOk: false,
      readAt: 0
    },
    run: null,
    result: null,
    displayZero: 0,
    cmdZero: 0,
    zeroInitialized: false,
    idleTimer: null,
    idleBusy: false,
    busy: false,
    lastCounters: null,
    lastSave: 0,
    modalResolve: null,
    modalRequireCheck: false,
    charts: {}
  };

  /* ---------------- 基础工具 ---------------- */
  function clamp(v, a, b) { return Math.min(b, Math.max(a, v)); }

  function fmt(v, digits) {
    if (!Number.isFinite(v)) return "—";
    const e = Math.pow(10, -digits) / 2;
    if (Math.abs(v) < e) v = 0;
    return Number(v).toFixed(digits);
  }

  function fmtSigned(v, digits) {
    if (!Number.isFinite(v)) return "—";
    const s = fmt(v, digits);
    return (v > 0 ? "+" : "") + s;
  }

  function setText(id, text) {
    const el = $(id);
    if (el) el.textContent = text;
  }

  function nowTime() {
    const d = new Date();
    const p = (n, w) => String(n).padStart(w || 2, "0");
    return p(d.getHours()) + ":" + p(d.getMinutes()) + ":" + p(d.getSeconds()) + "." + p(d.getMilliseconds(), 3);
  }

  function stamp() {
    const d = new Date();
    const p = (n) => String(n).padStart(2, "0");
    return d.getFullYear() + p(d.getMonth() + 1) + p(d.getDate()) + "_" + p(d.getHours()) + p(d.getMinutes()) + p(d.getSeconds());
  }

  function fmtElapsed(ms) {
    if (!Number.isFinite(ms) || ms < 0) ms = 0;
    const total = ms / 1000;
    const m = Math.floor(total / 60);
    const s = Math.floor(total % 60);
    const d = Math.floor((total - Math.floor(total)) * 10);
    return String(m).padStart(2, "0") + ":" + String(s).padStart(2, "0") + "." + d;
  }

  function log(msg, level) {
    const box = $("log");
    if (!box) return;
    const line = document.createElement("div");
    line.className = "log-line";
    const t = document.createElement("span");
    t.className = "log-time";
    t.textContent = nowTime();
    const m = document.createElement("span");
    m.className = level ? "log-" + level : "";
    m.textContent = msg;
    line.appendChild(t);
    line.appendChild(m);
    box.appendChild(line);
    while (box.children.length > 500) box.removeChild(box.firstChild);
    box.scrollTop = box.scrollHeight;
    if (level !== "tx") {
      const le = $("lastEvent");
      if (le) le.textContent = msg;
    }
  }

  function toast(msg, level, ms) {
    const wrap = $("toastWrap");
    if (!wrap) return;
    const el = document.createElement("div");
    el.className = "toast " + (level || "");
    el.textContent = msg;
    wrap.appendChild(el);
    setTimeout(() => {
      el.style.opacity = "0";
      el.style.transition = "opacity .2s";
      setTimeout(() => el.remove(), 220);
    }, ms || 3500);
  }

  function setBadge(badgeId, textId, cls, text) {
    const b = $(badgeId);
    if (b) b.className = "badge " + (cls || "");
    setText(textId, text);
  }

  function setTag(id, text, cls) {
    const el = $(id);
    if (!el) return;
    el.className = "tag " + (cls || "");
    el.textContent = text;
  }

  function setHeroNum(id, text, unit) {
    const el = $(id);
    if (!el) return;
    el.textContent = text;
    if (unit) {
      const s = document.createElement("span");
      s.className = "hero-unit";
      s.textContent = unit;
      el.appendChild(s);
    }
  }

  function setStat(id, text, unit) {
    const el = $(id);
    if (!el) return;
    el.textContent = text;
    if (unit) {
      const s = document.createElement("small");
      s.textContent = unit;
      el.appendChild(s);
    }
  }

  function escapeCsv(v) {
    if (v === null || v === undefined) return "";
    const s = String(v);
    if (/[",\r\n]/.test(s)) return '"' + s.replace(/"/g, '""') + '"';
    return s;
  }

  function download(name, text, mime) {
    const blob = new Blob([text], { type: mime || "text/plain;charset=utf-8" });
    const url = URL.createObjectURL(blob);
    const a = document.createElement("a");
    a.href = url;
    a.download = name;
    document.body.appendChild(a);
    a.click();
    a.remove();
    setTimeout(() => URL.revokeObjectURL(url), 1200);
  }

  async function copyText(text) {
    try {
      await navigator.clipboard.writeText(text);
      return true;
    } catch (e) {
      const ta = document.createElement("textarea");
      ta.value = text;
      ta.style.position = "fixed";
      ta.style.opacity = "0";
      document.body.appendChild(ta);
      ta.select();
      let ok = false;
      try { ok = document.execCommand("copy"); } catch (err) { ok = false; }
      ta.remove();
      return ok;
    }
  }

  /* ---------------- 配置读写 ---------------- */
  function loadSettings() {
    try {
      const raw = localStorage.getItem(KEY_SETTINGS);
      if (!raw) return;
      const obj = JSON.parse(raw);
      if (obj && typeof obj === "object") {
        for (const k of Object.keys(CFG_DEFAULTS)) {
          if (obj[k] !== undefined) S.cfg[k] = obj[k];
        }
      }
    } catch (e) { /* ignore */ }
    S.slave = clamp(parseInt(S.cfg.slave, 10) || 3, 1, 254);
    S.cfg.slave = S.slave;
  }

  function saveSettings() {
    try { localStorage.setItem(KEY_SETTINGS, JSON.stringify(S.cfg)); } catch (e) { /* ignore */ }
  }

  function syncCfgFromUI() {
    const num = (id, def) => {
      const v = parseFloat($(id).value);
      return Number.isFinite(v) ? v : def;
    };
    S.cfg.slave = clamp(parseInt($("slaveId").value, 10) || 3, 1, 254);
    S.slave = S.cfg.slave;
    S.cfg.stepMm = Math.max(0.0001, num("stepMm", 0.3));
    S.cfg.count = clamp(Math.round(num("stepCount", 100)), 1, 10000);
    S.cfg.dir = $("dirSel").value === "-1" ? -1 : 1;
    S.cfg.speedRpm = clamp(Math.round(num("speedRpm", 100)), 1, 9000);
    S.cfg.accelMs = clamp(Math.round(num("accelMs", 10)), 1, 65535);
    S.cfg.writeAccel = $("chkWriteAccel").checked;
    S.cfg.settleMs = clamp(Math.round(num("settleMs", 60)), 0, 2000);
    S.cfg.timeoutMs = clamp(Math.round(num("timeoutMs", 3000)), 300, 60000);
    S.cfg.maxTravel = Math.max(0.1, num("maxTravel", 40));
    S.cfg.lead = Math.max(0.1, num("leadMm", 4));
    S.cfg.cpr = Math.max(1, Math.round(num("cprVal", 131072)));
    S.cfg.useUnitsOverride = $("chkUnitsOverride").checked;
    const uo = parseFloat($("unitsOverride").value);
    S.cfg.unitsOverride = Number.isFinite(uo) && uo > 0 ? uo : null;
    S.cfg.extStart = num("extStart", 0);
    const ee = parseFloat($("extEnd").value);
    S.cfg.extEnd = Number.isFinite(ee) ? ee : null;
    S.cfg.thresholdUm = Math.max(0, num("thresholdUm", 0));
    S.cfg.stepByStep = $("chkStepByStep").checked;
    S.cfg.logFrames = $("chkLogFrames").checked;
  }

  function syncUIFromCfg() {
    $("slaveId").value = S.cfg.slave;
    $("stepMm").value = S.cfg.stepMm;
    $("stepCount").value = S.cfg.count;
    $("dirSel").value = String(S.cfg.dir);
    $("speedRpm").value = S.cfg.speedRpm;
    $("accelMs").value = S.cfg.accelMs;
    $("chkWriteAccel").checked = !!S.cfg.writeAccel;
    $("settleMs").value = S.cfg.settleMs;
    $("timeoutMs").value = S.cfg.timeoutMs;
    $("maxTravel").value = S.cfg.maxTravel;
    $("leadMm").value = S.cfg.lead;
    $("cprVal").value = S.cfg.cpr;
    $("chkUnitsOverride").checked = !!S.cfg.useUnitsOverride;
    $("unitsOverride").value = S.cfg.unitsOverride === null ? "" : S.cfg.unitsOverride;
    $("extStart").value = S.cfg.extStart;
    $("extEnd").value = S.cfg.extEnd === null ? "" : S.cfg.extEnd;
    $("thresholdUm").value = S.cfg.thresholdUm;
    $("chkStepByStep").checked = !!S.cfg.stepByStep;
    $("chkLogFrames").checked = !!S.cfg.logFrames;
  }

  function unitsPerMm() {
    if (S.cfg.useUnitsOverride && Number.isFinite(S.cfg.unitsOverride) && S.cfg.unitsOverride > 0) {
      return S.cfg.unitsOverride / S.cfg.lead;
    }
    if (Number.isFinite(S.params.unitsPerRev) && S.params.unitsPerRev > 0) {
      return S.params.unitsPerRev / S.cfg.lead;
    }
    /* 旧系统标定：360 单位/转 + 4 mm 导程 = 90 脉冲/mm */
    return 360 / S.cfg.lead;
  }

  function unitsPerRevForRun() {
    if (S.cfg.useUnitsOverride && Number.isFinite(S.cfg.unitsOverride) && S.cfg.unitsOverride > 0) {
      return S.cfg.unitsOverride;
    }
    if (Number.isFinite(S.params.unitsPerRev) && S.params.unitsPerRev > 0) {
      return S.params.unitsPerRev;
    }
    return 360;
  }

  function countsPerMm() {
    return S.cfg.cpr / S.cfg.lead;
  }

  function updateQuantization() {
    const upm = unitsPerMm();
    const cpm = countsPerMm();
    const stepU = Math.round(S.cfg.stepMm * upm);
    const actualStep = stepU / upm;
    const resUm = 1000 / upm;
    const encUm = 1000 / cpm;
    const total = (stepU * S.cfg.count) / upm;
    const src = (S.cfg.useUnitsOverride && Number.isFinite(S.cfg.unitsOverride) && S.cfg.unitsOverride > 0)
      ? "手动单位/转 = " + S.cfg.unitsOverride
      : (Number.isFinite(S.params.unitsPerRev) && S.params.unitsPerRev > 0
        ? "P00.08 = " + S.params.unitsPerRev
        : "未读取 P00.08，按旧标定 360 单位/转估算");

    const parts = [];
    parts.push(`${S.cfg.stepMm} mm → ${stepU} 指令单位（实际 ${actualStep.toFixed(6)} mm）`);
    parts.push(`${S.cfg.count} 步累计 ${total.toFixed(4)} mm`);
    parts.push(`指令分辨率 ${resUm.toFixed(2)} µm`);
    parts.push(`编码器 ${encUm.toFixed(4)} µm/计数`);
    parts.push(`来源：${src}`);
    $("quantInfo").textContent = parts.join(" · ");
    if (!S.result || !S.result.rows || S.result.rows.length === 0) {
      setStat("statQuant", String(stepU), " u");
      $("statQuantSub").textContent = `${actualStep.toFixed(4)} mm/步 · ${src}`;
    }
  }

  function snapshotCfg() {
    const c = {};
    for (const k of Object.keys(CFG_DEFAULTS)) c[k] = S.cfg[k];
    c.slave = S.slave;
    return c;
  }

  /* ---------------- 串口连接 ---------------- */
  function updateConnUI() {
    if (S.connected) {
      setBadge("connBadge", "connText", "ok", "已连接 · 站号 " + S.slave);
      $("btnConnect").disabled = true;
      $("btnDisconnect").disabled = false;
    } else {
      setBadge("connBadge", "connText", "", "未连接");
      $("btnConnect").disabled = false;
      $("btnDisconnect").disabled = true;
    }
    updateButtons();
  }

  async function connect() {
    if (S.connected) return;
    if (!("serial" in navigator)) {
      toast("当前浏览器不支持 Web Serial，请使用 Chrome 或 Edge", "err", 6000);
      return;
    }
    syncCfgFromUI();
    saveSettings();
    try {
      const m = new X.ModbusMaster({ name: "X3E", logFrames: S.cfg.logFrames });
      m.onDisconnect = onSerialDisconnect;
      await m.connect();
      S.master = m;
      S.connected = true;
      S.zeroInitialized = false;
      updateConnUI();
      log("串口已打开（" + m.portLabel + "），站号 " + S.slave + "，9600-8-N-2", "ok");
      await autoDetectSlave();
      updateConnUI();
      await readParams(false);
      startIdlePoll();
    } catch (e) {
      S.connected = false;
      S.master = null;
      updateConnUI();
      log("连接失败：" + e.message, "err");
      toast("连接失败：" + e.message, "err", 6000);
    }
  }

  async function autoDetectSlave() {
    if (!S.connected || !S.master) return;
    const probe = async (slave) => {
      try {
        await S.master.readHolding(slave, REG.P1529, 1, 240, 0);
        return true;
      } catch (e) {
        return false;
      }
    };
    if (await probe(S.slave)) return;

    log(`站号 ${S.slave} 无响应，扫描 1～10…`, "warn");
    for (let s = 1; s <= 10; s++) {
      if (s === S.slave) continue;
      if (await probe(s)) {
        S.slave = s;
        S.cfg.slave = s;
        $("slaveId").value = s;
        saveSettings();
        updateConnUI();
        log(`自动识别站号：${s}`, "ok");
        toast(`自动识别站号 ${s}`, "ok");
        return;
      }
    }
    log("扫描 1～10 无响应；请检查 A/B、GND、驱动器上电、9600-8-N-2。", "warn");
  }

  async function disconnect() {
    stopIdlePoll();
    if (S.run && S.run.active) {
      S.run.abort = true;
      if (S.run.pauseResolve) { const r = S.run.pauseResolve; S.run.pauseResolve = null; r(); }
    }
    try {
      if (S.connected) await S.master.writeSingle(S.slave, REG.DI_WRITE2, 0, 500);
    } catch (e) { /* ignore */ }
    try { if (S.master) await S.master.disconnect(); } catch (e) { /* ignore */ }
    S.connected = false;
    S.master = null;
    updateConnUI();
    log("串口已断开", "warn");
  }

  function onSerialDisconnect() {
    S.connected = false;
    S.master = null;
    stopIdlePoll();
    if (S.run && S.run.active) {
      S.run.abort = true;
      if (S.run.pauseResolve) { const r = S.run.pauseResolve; S.run.pauseResolve = null; r(); }
    }
    updateConnUI();
    log("串口连接已断开（USB 拔出或驱动异常）", "err");
    toast("串口连接已断开", "err", 6000);
  }

  /* ---------------- 驱动器参数 ---------------- */
  async function readParams(quiet) {
    if (!S.connected) {
      if (!quiet) toast("请先连接串口", "warn");
      return false;
    }
    if (S.run && S.run.active) {
      if (!quiet) toast("测试运行中，不能读取参数", "warn");
      return false;
    }

    setBusy(true);
    const p = S.params;
    const fails = [];
    p.criticalOk = false;

    async function rd(label, addr, count) {
      try {
        return await S.master.readHolding(S.slave, addr, count);
      } catch (e) {
        fails.push(label + "：" + e.message);
        return null;
      }
    }

    try {
      /* P00.08 每转指令单位 */
      const r08 = await rd("P00.08", REG.P0008, 2);
      if (r08) {
        let v = X.u32lo(r08[0], r08[1]);
        if (!(v > 0 && v <= 1073741824)) {
          const sw = X.u32lo(r08[1], r08[0]);
          if (sw > 0 && sw <= 1073741824) {
            v = sw;
            log("P00.08 高低字疑似颠倒，已自动交换", "warn");
          }
        }
        p.unitsPerRevRaw = v;
        if (v === 0) {
          const rn = await rd("P00.10", REG.P0010, 2);
          const rd2 = await rd("P00.12", REG.P0012, 2);
          if (rn && rd2) {
            const num = X.u32lo(rn[0], rn[1]);
            const den = X.u32lo(rd2[0], rd2[1]);
            p.gearNum = num;
            p.gearDen = den;
            if (num > 0 && den > 0) {
              p.unitsPerRev = Math.round(S.cfg.cpr * den / num);
            } else {
              p.unitsPerRev = null;
            }
          } else {
            p.unitsPerRev = null;
          }
        } else {
          p.unitsPerRev = v;
        }
      }

      /* P08.00 ~ P08.09 */
      const r08g = await rd("P08 组", REG.P0800, 10);
      if (r08g) {
        p.p0800 = r08g[0];
        p.p0801 = r08g[1];
        p.p0802 = r08g[2];
        p.p0804 = r08g[4];
        p.p0808 = r08g[8];
        p.p0809 = r08g[9];
      }

      /* P09.06、P09.09、P09.11 */
      const r09 = await rd("P09 组", REG.P0906, 6);
      if (r09) {
        p.p0906 = r09[0];
        p.p0909 = r09[3];
        p.p0911 = r09[5];
        const otherDi = p.p0906 & ~DI25_BIT & 0xFFFF;
        if (otherDi !== 0) {
          log(`注意：P09.06 还启用了其它通信 DI（0x${otherDi.toString(16).toUpperCase()}）。` +
              `触发/释放会写 0x3608，可能同时改写这些位，请确认无影响。`, "warn");
        }
      }

      const r20 = await rd("P20.11", REG.P2011, 1);
      if (r20) p.p2011 = r20[0];

      /* P04.47 / P04.48 */
      const r04 = await rd("P04.47", REG.P0447, 2);
      if (r04) {
        p.p0447 = r04[0];
        p.p0448 = r04[1];
      }

      /* 故障码 */
      const ra = await rd("P21.41", REG.P1529, 1);
      if (ra) p.alarm = ra[0];

      /* 伺服状态 / 转速 */
      const rs = await rd("P21.00", REG.P1500, 3);
      if (rs) {
        p.servoStatus = rs[0];
        p.speed = X.s32lo(rs[1], rs[2]);
      }

      /* 计数器 */
      const rc = await rd("P21.15/17/19", REG.P150F, 6);
      if (rc) {
        const c = {
          cmd: X.s32lo(rc[0], rc[1]),
          fb: X.s32lo(rc[2], rc[3]),
          dev: X.s32lo(rc[4], rc[5])
        };
        S.lastCounters = c;
        if (!S.zeroInitialized) {
          S.displayZero = c.fb;
          S.cmdZero = c.cmd;
          S.zeroInitialized = true;
        }
        updateLiveFromData({ counters: c, alarm: p.alarm, speed: p.speed });
      }

      const unitsOk = !!r08 && Number.isFinite(p.unitsPerRev) && p.unitsPerRev > 0;
      const manualUnitsOk = !!(S.cfg.useUnitsOverride && Number.isFinite(S.cfg.unitsOverride) && S.cfg.unitsOverride > 0);
      p.criticalOk = !!(r08g && r09 && ra && (unitsOk || manualUnitsOk));
      p.readAt = Date.now();

      updateParamUI();
      updateQuantization();
      updateLiveParams();

      if (fails.length) {
        log("部分参数读取失败：" + fails.join("；"), "warn");
      } else {
        log("驱动器参数读取完成", "ok");
      }
      if (!quiet && fails.length) {
        toast("部分参数读取失败，请检查站号/A-B 线/波特率", "warn", 5000);
      }
      return fails.length === 0;
    } finally {
      setBusy(false);
    }
  }

  function updateParamUI() {
    const p = S.params;
    const cpm = countsPerMm();

    if (p.unitsPerRev !== null) {
      let t = String(p.unitsPerRev) + " 单位/转";
      if (p.unitsPerRevRaw === 0) t += "（由齿轮比计算）";
      setText("pUnitsPerRev", t);
    } else {
      setText("pUnitsPerRev", "—");
    }
    setText("pPulsesPerMm", fmt(unitsPerMm(), 4) + " pulse/mm");

    if (p.p0800 !== null) {
      const mt = p.p0800 === 3
        ? "3 通信切换（每步 P20.11=1 选段）"
        : (MODE_TEXT[p.p0800] || String(p.p0800));
      setText("pMode", mt);
    } else setText("pMode", "—");

    if (p.p0801 !== null && p.p0802 !== null) {
      setText("pSeg", `${p.p0801} → ${p.p0802}`);
    } else setText("pSeg", "—");

    if (p.p0804 !== null) {
      setText("pAbsRel", p.p0804 === 0 ? "0 相对位置" : "1 绝对位置");
    } else setText("pAbsRel", "—");

    if (p.p0808 !== null) setText("pSpeedCfg", `${p.p0808} rpm`);
    else setText("pSpeedCfg", "—");
    if (p.p0809 !== null) setText("pAccelCfg", `${p.p0809} ms`);
    else setText("pAccelCfg", "—");
    if (p.p2011 !== null) setText("pSegSel", `${p.p2011}（0=无操作，1=第1段）`);
    else setText("pSegSel", "—");

    if (p.p0447 !== null) {
      setText("pCoinRange", `${p.p0447} P ≈ ${(p.p0447 / cpm * 1000).toFixed(2)} µm`);
    } else setText("pCoinRange", "—");

    if (p.p0906 !== null && p.p0909 !== null) {
      setText("pCommCfg", "0x" + p.p0906.toString(16).toUpperCase().padStart(4, "0") +
        " / 0x" + p.p0909.toString(16).toUpperCase().padStart(4, "0"));
    } else setText("pCommCfg", "—");

    if (p.p0911 !== null) setText("pHold", `${p.p0911} s（0 表示 0.5 s）`);
    else setText("pHold", "—");

    if (p.alarm !== null) {
      setText("pAlarm", p.alarm === 0 ? "0 正常" : `${p.alarm}：${ALARM_TEXT[p.alarm] || "未知"}`);
    } else setText("pAlarm", "—");

    if (p.servoStatus !== null) {
      setText("pServo", "0x" + p.servoStatus.toString(16).toUpperCase().padStart(4, "0"));
    } else setText("pServo", "—");

    /* 标签 */
    const mode0Ok = p.p0800 === 0 && p.p0801 === 1 && p.p0802 === 1 && p.p0804 === 0;
    const mode3Ok = p.p0800 === 3 && p.p0804 === 0;
    if (p.p0800 === null) {
      setTag("tagSingle", "执行方式 —", "");
    } else if (mode0Ok) {
      setTag("tagSingle", "单次 / 相对 ✓", "ok");
    } else if (mode3Ok) {
      setTag("tagSingle", "通信选段 / 相对 ✓", "ok");
    } else {
      setTag("tagSingle", `执行方式 ✗（${p.p0800} / ${p.p0801}/${p.p0802}）`, "bad");
    }

    if (p.p0906 === null) {
      setTag("tagDi25", "DI25 —", "");
    } else {
      const diOk = (p.p0906 & DI25_BIT) !== 0;
      setTag("tagDi25", diOk ? "DI25 ✓" : "DI25 ✗", diOk ? "ok" : "bad");
    }

    if (p.p0909 === null) {
      setTag("tagCoin", "COIN —", "");
    } else {
      const coinOk = (p.p0909 & COIN_BIT) !== 0;
      setTag("tagCoin", coinOk ? "COIN ✓" : "COIN ✗", coinOk ? "ok" : "bad");
    }

    const alarmOk = p.alarm === null ? null : p.alarm === 0;
    setTag("tagAlarm", p.alarm === null ? "报警 —" : (alarmOk ? "无报警 ✓" : `报警 ${p.alarm}`),
      p.alarm === null ? "" : (alarmOk ? "ok" : "bad"));
  }

  function updateLiveParams() {
    const p = S.params;
    if (p.speed !== null && p.speed !== undefined) {
      setText("liveSpeed", p.speed + " rpm");
    }
    if (p.alarm !== null) {
      const el = $("pAlarm");
      if (el) el.textContent = p.alarm === 0 ? "0 正常" : `${p.alarm}：${ALARM_TEXT[p.alarm] || "未知"}`;
    }
  }

  function configIssues() {
    const p = S.params;
    const issues = [];

    if (!p.criticalOk) {
      issues.push("驱动器关键参数未成功读取。请先点“读取驱动器参数”，确认站号、A/B 线、9600-8-N-2。");
    }
    if (p.p0800 === null) {
      issues.push("P08.00 未读取。");
    } else if (p.p0800 === 0) {
      if (p.p0801 !== null && p.p0801 !== 1) issues.push(`P08.01 = ${p.p0801}，起始段必须是 1。`);
      if (p.p0802 !== null && p.p0802 !== 1) {
        issues.push(`P08.02 = ${p.p0802}，终点段必须是 1。若为 2，会继续执行第 2 段（P08.11 默认 10000 单位），导致大幅超程。`);
      }
    } else if (p.p0800 === 3) {
      /* 通信切换：P20.11 选段，P08.01/P08.02 不参与；软件每步写 P20.11=1 */
    } else {
      issues.push(`P08.00 = ${p.p0800}（${MODE_TEXT[p.p0800] || "未知"}），只支持 0（单次运行）或 3（通信切换）。循环/连续/DI 切换模式会不受控重复。`);
    }
    if (p.p0804 !== null && p.p0804 !== 0) issues.push(`P08.04 = ${p.p0804}，必须是 0（相对位置指令）。`);
    if (p.p0906 !== null && (p.p0906 & DI25_BIT) === 0) {
      issues.push("P09.06 bit9 = 0：DI25（内部多段位置使能）未启用通信控制，触发无效。");
    }
    if (p.p0909 !== null && (p.p0909 & COIN_BIT) === 0) {
      issues.push("P09.09 bit7 = 0：COIN 未启用通信读取，无法判断到位。");
    }
    if (p.alarm !== null && p.alarm !== 0) {
      issues.push(`驱动器当前故障码 ${p.alarm}（${ALARM_TEXT[p.alarm] || "未知"}），请先排除报警。`);
    }
    if (!(unitsPerRevForRun() > 0)) {
      issues.push("指令单位/转无效：请读取 P00.08，或勾选“手动”填入正确值。");
    }
    return issues;
  }

  /* ---------------- 配置写入 ---------------- */
  async function writeParam(addr, value, label) {
    await S.master.writeSingle(S.slave, addr, value);
    log(`写入 ${label} = ${value}`, "ok");
  }

  async function applySingleConfig() {
    if (!S.connected || S.busy || (S.run && S.run.active)) return;
    await readParams(true);
    const p = S.params;
    const html = `
      <p>将写入以下参数（只改 RAM，掉电恢复驱动器原值）：</p>
      <ul>
        <li><span class="mono">P08.01 = 1</span> 起始段 1（当前 ${p.p0801 ?? "—"}）</li>
        <li><span class="mono">P08.02 = 1</span> 终点段 1（当前 ${p.p0802 ?? "—"}）</li>
        <li><span class="mono">P08.00 = 0</span> 单次运行（当前 ${p.p0800 ?? "—"}）</li>
        <li><span class="mono">P08.04 = 0</span> 相对位置（当前 ${p.p0804 ?? "—"}）</li>
      </ul>
      <p style="margin-top:10px"><b style="color:#ffd06a">若当前 P08.00=3（通信切换），软件已经支持，不需要点这个按钮。</b>此按钮只用于把驱动器切回“单次运行”模式。</p>
      <p>P08.00 / P08.04 为“停机生效”，写入时伺服必须处于停止状态。写入后会自动重新读取并校验。</p>
    `;
    const ok = await showModal({
      title: "配置为单段相对模式",
      body: html,
      okText: "写入并校验",
      requireCheck: true,
      checkText: "伺服已停止，机械行程安全，允许写入 P08 组"
    });
    if (!ok) return;

    setBusy(true);
    try {
      await writeParam(REG.P0801, 1, "P08.01");
      await writeParam(REG.P0802, 1, "P08.02");
      await writeParam(REG.P0800, 0, "P08.00");
      await writeParam(REG.P0804, 0, "P08.04");
      await readParams(true);
      const bad = configIssues();
      if (bad.length) {
        log("写入后仍有配置问题：" + bad.join("；"), "warn");
        toast("写入完成，但检查未通过，请看日志", "warn", 6000);
      } else {
        toast("已配置为单段相对模式", "ok");
      }
    } catch (e) {
      log("配置写入失败：" + e.message, "err");
      toast("配置写入失败：" + e.message, "err", 6000);
    } finally {
      setBusy(false);
    }
  }

  async function applyCommConfig() {
    if (!S.connected || S.busy || (S.run && S.run.active)) return;
    await readParams(true);
    const p = S.params;
    const old06 = p.p0906 ?? 0;
    const old09 = p.p0909 ?? 0;
    const new06 = old06 | DI25_BIT;
    const new09 = old09 | COIN_BIT;
    const html = `
      <p>将启用通信控制 DI25 与 COIN 状态读取（只改 RAM）：</p>
      <ul>
        <li><span class="mono">P09.06: 0x${old06.toString(16).toUpperCase().padStart(4, "0")} → 0x${new06.toString(16).toUpperCase().padStart(4, "0")}</span>（bit9 = DI25）</li>
        <li><span class="mono">P09.09: 0x${old09.toString(16).toUpperCase().padStart(4, "0")} → 0x${new09.toString(16).toUpperCase().padStart(4, "0")}</span>（bit7 = COIN）</li>
      </ul>
      <p style="margin-top:10px"><b style="color:#ffd06a">前提：</b>P04.05 不能把物理 DI5 分配给功能 25，P04.21～P04.29 不能重复分配 COIN，否则驱动器会报 Err.27（DI 分配重复）。</p>
      <p>P09.06 / P09.09 为“停机生效”，写入时伺服必须停止。</p>
    `;
    const ok = await showModal({
      title: "启用通信 DI25 / COIN",
      body: html,
      okText: "写入并校验",
      requireCheck: true,
      checkText: "已确认 P04 组没有重复分配，且伺服已停止"
    });
    if (!ok) return;

    setBusy(true);
    try {
      await writeParam(REG.P0906, new06, "P09.06");
      await writeParam(REG.P0909, new09, "P09.09");
      await readParams(true);
      const bad = configIssues();
      if (bad.length) {
        log("写入后仍有配置问题：" + bad.join("；"), "warn");
        toast("写入完成，但检查未通过，请看日志", "warn", 6000);
      } else {
        toast("通信 DI25 / COIN 已启用", "ok");
      }
    } catch (e) {
      log("配置写入失败：" + e.message, "err");
      toast("配置写入失败：" + e.message, "err", 6000);
    } finally {
      setBusy(false);
    }
  }

  /* ---------------- 底层运动 ---------------- */
  async function readCounters() {
    if (!S.connected) throw new Error("未连接驱动器");
    const r = await S.master.readHolding(S.slave, REG.P150F, 6, 700);
    return {
      cmd: X.s32lo(r[0], r[1]),
      fb: X.s32lo(r[2], r[3]),
      dev: X.s32lo(r[4], r[5])
    };
  }

  async function readCoin() {
    const r = await S.master.readHolding(S.slave, REG.DO_READ1, 1, 600);
    return r[0] & 0xFF;
  }

  async function writeDisplacement(units) {
    const [lo, hi] = X.toWords32(units);
    await S.master.writeMultiple(S.slave, REG.P0806, [lo, hi], 800);
  }

  async function trigger() {
    await S.master.writeSingle(S.slave, REG.DI_WRITE2, DI25_BIT, 700);
  }

  async function releaseTrigger() {
    if (!S.connected) return;
    await S.master.writeSingle(S.slave, REG.DI_WRITE2, 0x0000, 700);
  }

  async function interruptibleSleep(ms) {
    const end = performance.now() + ms;
    while (performance.now() < end) {
      if (S.run && S.run.abort) return;
      await sleep(Math.min(25, Math.max(1, end - performance.now())));
    }
  }

  /* ---------------- 运行对象 ---------------- */
  function makeRun(opts) {
    opts = opts || {};
    const cfg = S.cfg;
    const upm = unitsPerMm();
    const cpm = countsPerMm();
    const stepUnits = Math.round(cfg.stepMm * upm);
    return {
      active: true,
      paused: false,
      abort: false,
      mode: opts.mode || "test",
      record: opts.record !== false,
      stepMm: cfg.stepMm,
      count: opts.count === undefined ? cfg.count : opts.count,
      dir: opts.dir === undefined ? cfg.dir : opts.dir,
      speedRpm: cfg.speedRpm,
      accelMs: cfg.accelMs,
      settleMs: cfg.settleMs,
      timeoutMs: cfg.timeoutMs,
      stepByStep: !!opts.stepByStep,
      p0800: S.params.p0800,
      stepUnits: stepUnits,
      unitsPerMm: upm,
      countsPerMm: cpm,
      cpr: cfg.cpr,
      unitsPerRev: unitsPerRevForRun(),
      cfg: snapshotCfg(),
      rows: [],
      startFb: 0,
      startCmd: 0,
      prevFb: 0,
      prevCmd: 0,
      startTime: 0,
      endTime: null,
      demo: false,
      restored: false,
      pauseResolve: null,
      token: performance.now()
    };
  }

  function signText(dir) {
    return dir > 0 ? "正向" : "反向";
  }

  /* ---------------- 单步执行 ---------------- */
  async function executeStep(run, index, signOverride) {
    if (!S.connected) throw new Error("未连接驱动器");
    const dir = signOverride === undefined ? run.dir : signOverride;
    const signedUnits = dir * run.stepUnits;
    if (signedUnits === 0) throw new Error("单步指令单位为 0，请检查步长/脉冲换算");

    const t0 = performance.now();
    let coin = 0;
    let finalCounters = null;
    let releaseError = null;

    try {
      await writeDisplacement(signedUnits);
      if (run.p0800 === 3) {
        /* 通信切换模式：先选第 1 段，再触发 DI25 */
        await S.master.writeSingle(S.slave, REG.P2011, 1, 700);
        await sleep(10);
      }
      await trigger();

      const stepMsEst = (run.stepMm / Math.max(0.0001, (run.speedRpm * run.cfg.lead) / 60)) * 1000 + run.accelMs;
      const firstWait = Math.max(12, Math.min(stepMsEst * 0.6, 5000));
      await interruptibleSleep(firstWait);

      const expectedCounts = dir * run.stepUnits * (run.cpr / run.unitsPerRev);
      const deadline = performance.now() + run.timeoutMs;
      let guardOk = false;

      while (performance.now() < deadline) {
        if (run.abort) throw new Error("已停止");
        coin = await readCoin();
        if (coin & COIN_BIT) {
          const c = await readCounters();
          const delta = c.fb - run.prevFb;
          if (Math.abs(delta) >= Math.abs(expectedCounts) * 0.5) {
            guardOk = true;
            break;
          }
        }
        await sleep(6);
      }

      if (!guardOk) {
        const c = await readCounters();
        const delta = c.fb - run.prevFb;
        if (delta !== 0 && Math.sign(delta) !== Math.sign(expectedCounts) && Math.abs(delta) > 100) {
          throw new Error(
            `第 ${index} 步运动方向与指令相反：反馈增量 ${delta} 计数，期望 ${expectedCounts.toFixed(0)}。` +
            `请检查“运动方向”或 P08.06 符号。`
          );
        }
        const errToExpected = Math.abs(delta - expectedCounts);
        if (errToExpected <= Math.max(80, Math.abs(expectedCounts) * 0.06)) {
          log(`第 ${index} 步 COIN 未按预期出现，按位置判定完成（反馈 ${delta} / 期望 ${expectedCounts.toFixed(0)} 计数）`, "warn");
        } else if (Math.abs(delta) < Math.max(200, Math.abs(expectedCounts) * 0.2)) {
          throw new Error(`第 ${index} 步未检测到运动（反馈增量 ${delta} 计数）。检查伺服使能、DI25、P08.06。`);
        } else {
          throw new Error(`第 ${index} 步 COIN 超时：反馈增量 ${delta} 计数，期望 ${expectedCounts.toFixed(0)}。`);
        }
      }

      if (run.settleMs > 0) await sleep(run.settleMs);
      finalCounters = await readCounters();
    } finally {
      try {
        await releaseTrigger();
      } catch (e) {
        releaseError = e;
      }
    }

    if (releaseError) {
      throw new Error(`第 ${index} 步释放 DI25 失败：${releaseError.message}。已中止，避免下一步误触发。`);
    }

    const ms = performance.now() - t0;
    const fbStepCounts = finalCounters.fb - run.prevFb;
    const cmdStepCounts = finalCounters.cmd - run.prevCmd;
    const expectedCounts = dir * run.stepUnits * (run.cpr / run.unitsPerRev);

    const ratio = expectedCounts === 0 ? 1 : fbStepCounts / expectedCounts;
    if (index === 1 && (ratio < 0.8 || ratio > 1.2)) {
      const impliedUnitsPerRev = Math.abs(fbStepCounts) > 0
        ? (Math.abs(run.stepUnits) * run.cpr / Math.abs(fbStepCounts))
        : NaN;
      throw new Error(
        `首步比例异常：反馈 ${fbStepCounts} 计数 / 期望 ${expectedCounts.toFixed(0)}（比例 ${ratio.toFixed(3)}）。` +
        `驱动器实际约 ${Number.isFinite(impliedUnitsPerRev) ? impliedUnitsPerRev.toFixed(0) : "—"} 单位/转，` +
        `上位机当前使用 ${run.unitsPerRev} 单位/转。请核对 P00.08 或勾选“手动”填正确值；` +
        `导程 ${run.cfg.lead} mm 只影响 mm 换算，不影响该比例。`
      );
    }
    if (Math.abs(cmdStepCounts - dir * run.stepUnits) > 2 && !run.cmdMismatchWarned) {
      run.cmdMismatchWarned = true;
      log(
        `P21.15 指令计数增量 ${cmdStepCounts}，期望 ${dir * run.stepUnits}。` +
        `若该驱动器此计数器不统计内部多段位置指令，后续以 P21.17 反馈和外部量具为准；` +
        `报告中的“指令累计”仍按上位机实际下发的 P08.06 累加计算。`,
        "warn"
      );
    }

    const fbStep = fbStepCounts / run.countsPerMm;
    const cmdStep = (dir * run.stepUnits) / run.unitsPerMm;
    const fbAbs = (finalCounters.fb - run.startFb) / run.countsPerMm;
    const cmdAbs = (index * dir * run.stepUnits) / run.unitsPerMm;

    const rec = {
      i: index,
      fbAbs: fbAbs,
      cmdAbs: cmdAbs,
      fbStep: fbStep,
      cmdStep: cmdStep,
      dev: finalCounters.dev,
      ms: ms,
      coin: (coin & COIN_BIT) ? 1 : 0,
      deltaCounts: fbStepCounts,
      expectedCounts: expectedCounts,
      ext: undefined,
      extCum: null,
      extStep: null,
      extErrStep: null,
      extCumErr: null
    };

    run.prevFb = finalCounters.fb;
    run.prevCmd = finalCounters.cmd;

    return rec;
  }

  /* ---------------- 暂停/停止 ---------------- */
  function waitPause() {
    if (!S.run || !S.run.paused) return Promise.resolve();
    return new Promise((resolve) => {
      S.run.pauseResolve = resolve;
    });
  }

  function togglePause() {
    const run = S.run;
    if (!run || !run.active) return;
    if (run.paused) {
      run.paused = false;
      const r = run.pauseResolve;
      run.pauseResolve = null;
      if (r) r();
      log("继续运行", "ok");
    } else {
      run.paused = true;
      log("将在当前步完成后暂停", "warn");
    }
    updateButtons();
    updateRunState();
  }

  async function stopRun() {
    const run = S.run;
    if (run && run.active) {
      run.abort = true;
      run.paused = false;
      if (run.pauseResolve) {
        const r = run.pauseResolve;
        run.pauseResolve = null;
        r();
      }
      try { await releaseTrigger(); } catch (e) { /* ignore */ }
      log("已请求停止：DI25 已释放；正在执行的段可能仍会走完", "warn");
      toast("已停止：DI25 已释放。急停请用硬件/断电。", "warn", 6000);
    } else if (S.connected) {
      try {
        await releaseTrigger();
        log("已释放 DI25（当前未运行）", "warn");
      } catch (e) {
        log("释放 DI25 失败：" + e.message, "err");
      }
    }
    updateButtons();
  }

  /* ---------------- 测试主流程 ---------------- */
  async function startTest() {
    if (S.run && S.run.active) return;
    if (!S.connected) { toast("请先连接串口", "warn"); return; }

    syncCfgFromUI();
    saveSettings();
    await readParams(true);

    const issues = configIssues();
    const inputErrs = validateInputs();
    const all = issues.concat(inputErrs);
    if (all.length) {
      await showModal({
        title: issues.length ? "驱动器配置未通过检查" : "测试参数有误",
        body: "<ul>" + all.map((s) => "<li>" + s + "</li>").join("") + "</ul>",
        okText: "知道了",
        hideCancel: true
      });
      return;
    }

    const cfg = S.cfg;
    const upm = unitsPerMm();
    const stepU = Math.round(cfg.stepMm * upm);
    const actualStep = stepU / upm;
    const total = stepU * cfg.count / upm;
    const stepMsEst = (cfg.stepMm / Math.max(0.0001, (cfg.speedRpm * cfg.lead) / 60)) * 1000;
    const modeText = S.params.p0800 === 3
      ? "通信切换（每步写 P20.11=1 选第 1 段）"
      : "单次运行（段 1）";

    const body = `
      <p><b>${S.slave}</b> 号站 · SV-X3E · 1204 丝杠（导程 ${cfg.lead} mm/转）</p>
      <ul>
        <li>执行方式：<span class="mono">${modeText}</span></li>
        <li>单步 <span class="mono">${cfg.stepMm} mm = ${stepU} 指令单位</span>（实际 ${actualStep.toFixed(6)} mm）</li>
        <li>共 <span class="mono">${cfg.count}</span> 步，累计 <span class="mono">${total.toFixed(4)} mm</span></li>
        <li>方向 <span class="mono">${signText(cfg.dir)}</span>，速度 <span class="mono">${cfg.speedRpm} rpm</span>，预计单步 ${stepMsEst.toFixed(0)} ms</li>
        <li>到位等待 ${cfg.settleMs} ms，单步超时 ${cfg.timeoutMs} ms，行程上限 ${cfg.maxTravel} mm</li>
        <li>外部量具起点 ${cfg.extStart.toFixed(3)} mm，合格阈值 ${cfg.thresholdUm > 0 ? "±" + cfg.thresholdUm + " µm" : "不判定"}</li>
      </ul>
      <p style="margin-top:10px;color:#ffd06a">请确认：行程余量 ≥ ${total.toFixed(2)} mm；伺服已使能；硬件急停可用；COM 口未被 Qt 上位机占用。</p>
    `;
    const ok = await showModal({
      title: "开始连续精度测试",
      body: body,
      okText: "开始",
      requireCheck: true,
      checkText: "我已确认行程、伺服使能、急停和方向"
    });
    if (!ok) return;

    try { localStorage.removeItem(KEY_RUN); } catch (e) { /* ignore */ }
    const run = makeRun({ mode: "test", stepByStep: cfg.stepByStep });
    run.totalNominal = cfg.count * cfg.stepMm;
    S.run = run;
    S.result = run;
    S.run.dir = cfg.dir;
    S.run.count = cfg.count;

    setBusy(true);
    stopIdlePoll();
    hideBanners();
    clearTable();
    clearCharts();
    updateSummary();
    updateProgress(0, run.count);
    setRunState("run", "运行中");

    try {
      await releaseTrigger();
      log(`开始测试：${run.count} × ${cfg.stepMm} mm，${signText(run.dir)}，${cfg.speedRpm} rpm；${modeText}`, "ok");
      await writeParam(REG.P0808, cfg.speedRpm, "P08.08 速度");
      if (cfg.writeAccel) await writeParam(REG.P0809, cfg.accelMs, "P08.09 加减速");

      const c0 = await readCounters();
      run.startFb = c0.fb;
      run.startCmd = c0.cmd;
      run.prevFb = c0.fb;
      run.prevCmd = c0.cmd;
      run.startTime = performance.now();
      S.displayZero = c0.fb;
      S.cmdZero = c0.cmd;
      S.zeroInitialized = true;
      updateLiveFromData({ counters: c0 });

      for (let i = 1; i <= run.count; i++) {
        if (run.abort) throw new Error("已停止");

        if (run.paused) {
          updateRunState();
          await waitPause();
          if (run.abort) throw new Error("已停止");
        }

        const rec = await executeStep(run, i);
        run.rows.push(rec);
        appendRow(S.result, rec);
        recomputeExternal();
        updateSummary();
        updateCharts();
        updateLiveAfterStep(run, rec);
        updateProgress(i, run.count);
        saveRun(false);

        if (run.stepByStep && i < run.count) {
          run.paused = true;
          updateButtons();
          updateRunState();
          log(`第 ${i} 步完成，填写外部读数后点“继续”`, "warn");
          const lastRec = run.rows[run.rows.length - 1];
          const extInput = lastRec && lastRec._cells && lastRec._cells.ext
            ? lastRec._cells.ext.querySelector("input")
            : null;
          if (extInput) { try { extInput.focus(); } catch (e) { /* ignore */ } }
          await waitPause();
          if (run.abort) throw new Error("已停止");
        }
      }

      run.endTime = performance.now();
      run.active = false;
      updateProgress(run.count, run.count);
      setRunState("ok", "完成");
      updateSummary();
      updateCharts();
      saveRun(true);
      log(`测试完成：${run.count} 步，用时 ${fmtElapsed(run.endTime - run.startTime)}`, "ok");
      toast("测试完成。录入外部读数后可导出；复测前请先“反向回退 N 步”回到起点。", "ok", 7000);

      if (S.result && S.result !== run) S.result = run;
      setResultButtons(true);
      $("extEnd").focus();
    } catch (e) {
      run.endTime = performance.now();
      run.active = false;
      setRunState("err", "已停止/错误");
      log("测试中断：" + e.message, "err");
      toast("测试中断：" + e.message, "err", 7000);
      updateSummary();
      updateCharts();
      saveRun(true);
    } finally {
      try { await releaseTrigger(); } catch (e) { /* ignore */ }
      S.busy = false;
      run.active = false;
      startIdlePoll();
      updateButtons();
      updateRunState();
    }
  }

  function validateInputs(opts) {
    opts = opts || {};
    const single = !!opts.single;
    const count = (Number.isFinite(opts.count) && opts.count > 0) ? Math.round(opts.count) : S.cfg.count;
    const errs = [];
    const cfg = S.cfg;
    if (!(cfg.stepMm > 0)) errs.push("单步距离必须 > 0。");
    if (!single && !(count >= 1 && Number.isInteger(count))) errs.push("步数必须是 ≥1 的整数。");
    if (!(cfg.speedRpm >= 1 && cfg.speedRpm <= 9000)) errs.push("速度必须在 1～9000 rpm。");
    if (!(cfg.lead > 0)) errs.push("导程必须 > 0。");
    if (!(cfg.cpr > 0)) errs.push("编码器计数/转必须 > 0。");

    const upm = unitsPerMm();
    if (!(upm > 0)) {
      errs.push("脉冲/mm 无效，请读取 P00.08 或手动填写指令单位/转。");
    } else {
      const stepU = Math.round(cfg.stepMm * upm);
      if (stepU < 1) errs.push("单步小于 1 个指令单位，请增大步长或检查换算。");
      if (Math.abs(stepU) > 1000000000) errs.push("单步位移超出 32 位范围。");
      if (!single) {
        const total = stepU * count / upm;
        if (total > cfg.maxTravel + 1e-9) {
          errs.push(`累计 ${total.toFixed(3)} mm 超过行程上限 ${cfg.maxTravel} mm。`);
        }
      }
      const stepSec = cfg.stepMm / Math.max(0.0001, (cfg.speedRpm * cfg.lead) / 60);
      const hold = (S.params.p0911 === null ? 5 : (S.params.p0911 || 0.5));
      if (stepSec > hold * 0.8) {
        errs.push(`预计单步 ${stepSec.toFixed(2)} s，超过 P09.11 通信保持时间 ${hold} s 的 80%。请提高速度或缩短步长。`);
      }
    }
    return errs;
  }

  async function singleStep(sign) {
    if (S.run && S.run.active) return;
    if (!S.connected) { toast("请先连接串口", "warn"); return; }

    syncCfgFromUI();
    saveSettings();
    await readParams(true);
    const issues = configIssues().concat(validateInputs({ single: true }));
    if (issues.length) {
      await showModal({
        title: "无法单步移动",
        body: "<ul>" + issues.map((s) => "<li>" + s + "</li>").join("") + "</ul>",
        okText: "知道了",
        hideCancel: true
      });
      return;
    }

    const run = makeRun({ mode: "single", count: 1, dir: sign, record: false });
    run.active = true;
    S.run = run;
    setBusy(true);
    stopIdlePoll();
    setRunState("run", "单步");

    try {
      await releaseTrigger();
      await writeParam(REG.P0808, S.cfg.speedRpm, "P08.08 速度");
      if (S.cfg.writeAccel) await writeParam(REG.P0809, S.cfg.accelMs, "P08.09 加减速");
      const c0 = await readCounters();
      run.startFb = c0.fb;
      run.startCmd = c0.cmd;
      run.prevFb = c0.fb;
      run.prevCmd = c0.cmd;
      run.startTime = performance.now();
      S.displayZero = c0.fb;
      S.cmdZero = c0.cmd;
      S.zeroInitialized = true;

      const rec = await executeStep(run, 1, sign);
      run.rows.push(rec);
      run.endTime = performance.now();
      updateLiveAfterStep(run, rec);
      updateProgress(1, 1);
      log(
        `单步 ${sign > 0 ? "+" : "−"}${S.cfg.stepMm} mm：反馈 ${rec.fbStep.toFixed(4)} mm ` +
        `（${rec.deltaCounts} 计数，期望 ${rec.expectedCounts.toFixed(0)}），耗时 ${rec.ms.toFixed(0)} ms`,
        "ok"
      );
      toast(`单步完成：反馈 ${rec.fbStep.toFixed(4)} mm`, "ok", 4500);
      setRunState("ok", "单步完成");
    } catch (e) {
      log("单步失败：" + e.message, "err");
      toast("单步失败：" + e.message, "err", 7000);
      setRunState("err", "单步错误");
    } finally {
      try { await releaseTrigger(); } catch (e) { /* ignore */ }
      run.active = false;
      S.busy = false;
      startIdlePoll();
      updateButtons();
    }
  }

  async function returnSteps() {
    if (S.run && S.run.active) return;
    if (!S.connected) { toast("请先连接串口", "warn"); return; }

    syncCfgFromUI();
    saveSettings();
    await readParams(true);

    /* 回退步数优先用“上次实际完成”的步数，避免中途停止后按计划 N 步回退超程 */
    const actualRows = S.result && S.result.rows ? S.result.rows.length : 0;
    const returnCount = actualRows > 0 ? actualRows : S.cfg.count;

    const issues = configIssues().concat(validateInputs({ count: returnCount }));
    if (issues.length) {
      await showModal({
        title: "无法反向回退",
        body: "<ul>" + issues.map((s) => "<li>" + s + "</li>").join("") + "</ul>",
        okText: "知道了",
        hideCancel: true
      });
      return;
    }

    const dir = -S.cfg.dir;
    const returnTotal = returnCount * S.cfg.stepMm;
    const body = `
      <p>反向执行 <span class="mono">${returnCount}</span> 步 × ${S.cfg.stepMm} mm
      = <span class="mono">${returnTotal.toFixed(3)} mm</span>，
      ${actualRows > 0 ? `按上次实际完成的 ${actualRows} 步` : "按当前设定步数"}。</p>
      <p>方向：<b>${signText(dir)}</b>；速度 ${S.cfg.speedRpm} rpm。</p>
      <p style="margin-top:8px;color:#ffd06a">此操作不写入精度结果表。请确认反向行程余量足够；若上次测试中途停止，回退步数按实际完成步数计算。</p>
    `;
    const ok = await showModal({
      title: "反向回退",
      body: body,
      okText: "开始回退",
      requireCheck: true,
      checkText: "反向行程余量足够，伺服已使能"
    });
    if (!ok) return;

    const run = makeRun({ mode: "return", count: returnCount, dir: dir, record: false });
    run.active = true;
    S.run = run;
    setBusy(true);
    stopIdlePoll();
    setRunState("run", "回退中");

    try {
      await releaseTrigger();
      await writeParam(REG.P0808, S.cfg.speedRpm, "P08.08 速度");
      if (S.cfg.writeAccel) await writeParam(REG.P0809, S.cfg.accelMs, "P08.09 加减速");
      const c0 = await readCounters();
      run.startFb = c0.fb;
      run.startCmd = c0.cmd;
      run.prevFb = c0.fb;
      run.prevCmd = c0.cmd;
      run.startTime = performance.now();
      S.displayZero = c0.fb;
      S.cmdZero = c0.cmd;
      S.zeroInitialized = true;

      for (let i = 1; i <= run.count; i++) {
        if (run.abort) throw new Error("已停止");
        const rec = await executeStep(run, i, dir);
        updateLiveAfterStep(run, rec);
        updateProgress(i, run.count);
        if (i % 10 === 0 || i === run.count) {
          log(`回退 ${i}/${run.count}：本步 ${rec.fbStep.toFixed(4)} mm`, "ok");
        }
      }
      run.endTime = performance.now();
      setRunState("ok", "回退完成");
      log(`反向回退完成：${run.count} 步，用时 ${fmtElapsed(run.endTime - run.startTime)}`, "ok");
      toast("反向回退完成", "ok", 4000);
    } catch (e) {
      run.endTime = performance.now();
      setRunState("err", "回退中断");
      log("回退中断：" + e.message, "err");
      toast("回退中断：" + e.message, "err", 7000);
    } finally {
      try { await releaseTrigger(); } catch (e) { /* ignore */ }
      run.active = false;
      S.busy = false;
      startIdlePoll();
      updateButtons();
      if (S.result && S.result.rows && S.result.rows.length) {
        updateProgress(S.result.rows.length, S.result.count || S.result.rows.length);
      }
    }
  }

  /* ---------------- 实时显示 ---------------- */
  function updateLiveFromData(data) {
    if (data.counters) {
      const c = data.counters;
      S.lastCounters = c;
      if (!S.zeroInitialized) {
        S.displayZero = c.fb;
        S.cmdZero = c.cmd;
        S.zeroInitialized = true;
      }
      const cpm = countsPerMm();
      const pos = (c.fb - S.displayZero) / cpm;
      setText("livePosMm", fmt(pos, 3));
      setText("livePosCount", "计数 " + c.fb);
      setText("liveDev", c.dev + " 单位");

      const run = S.run;
      const lastResultRow = S.result && S.result.rows && S.result.rows.length
        ? S.result.rows[S.result.rows.length - 1]
        : null;
      if (run && run.startTime) {
        setText("liveCmdMm", lastResultRow
          ? fmt(lastResultRow.cmdAbs, 4) + " mm"
          : fmt((c.cmd - run.startCmd) / run.unitsPerMm, 4) + " mm");
        setText("liveFbMm", fmt((c.fb - run.startFb) / run.countsPerMm, 4) + " mm");
      } else {
        setText("liveCmdMm", lastResultRow
          ? fmt(lastResultRow.cmdAbs, 4) + " mm"
          : fmt((c.cmd - S.cmdZero) / unitsPerMm(), 4) + " mm");
        setText("liveFbMm", fmt((c.fb - S.displayZero) / cpm, 4) + " mm");
      }
    }
    if (data.speed !== undefined && data.speed !== null) {
      setText("liveSpeed", data.speed + " rpm");
    }
    if (data.coin !== undefined) {
      const on = (data.coin & COIN_BIT) !== 0;
      const el = $("liveCoin");
      if (el) {
        el.textContent = on ? "1 到位" : "0 未到位";
        el.className = "live-value " + (on ? "good" : "dim");
      }
    }
    if (data.alarm !== undefined && data.alarm !== null) {
      S.params.alarm = data.alarm;
      updateParamUI();
    }
  }

  function updateLiveAfterStep(run, rec) {
    setText("liveCmdMm", rec.cmdAbs.toFixed(4) + " mm");
    setText("liveFbMm", rec.fbAbs.toFixed(4) + " mm");
    setText("liveDev", rec.dev + " 单位");
    const el = $("liveCoin");
    if (el) {
      el.textContent = rec.coin ? "1 到位" : "0 未到位";
      el.className = "live-value " + (rec.coin ? "good" : "dim");
    }
    setText("liveStepMs", rec.ms.toFixed(0) + " ms");
    setText("liveSpeed", run.speedRpm + " rpm（指令）");
    const cpm = run.countsPerMm;
    const pos = rec.fbAbs;
    setText("livePosMm", fmt(pos, 3));
    const lastFb = run.startFb + rec.fbAbs * cpm;
    setText("livePosCount", "计数 " + Math.round(lastFb));
  }

  function updateProgress(i, n) {
    const pct = n > 0 ? clamp((i / n) * 100, 0, 100) : 0;
    const bar = $("progBar");
    if (bar) bar.style.width = pct.toFixed(1) + "%";
    setText("progText", `${i} / ${n}`);
    setText("progPct", pct.toFixed(0) + "%");
  }

  function setRunState(kind, text) {
    const cls = kind === "run" ? "run" : kind === "ok" ? "ok" : (kind === "err" || kind === "bad") ? "bad" : kind === "warn" ? "warn" : "";
    setBadge("runBadge", "runText", cls, text);
    setText("runStateText", text);
  }

  function updateRunState() {
    const run = S.run;
    if (!run || !run.active) return;
    if (run.paused) setRunState("warn", "已暂停");
    else if (run.mode === "return") setRunState("run", "回退中");
    else if (run.mode === "single") setRunState("run", "单步");
    else setRunState("run", "运行中");
  }

  /* ---------------- 表格 ---------------- */
  function clearTable() {
    $("tableBody").innerHTML = "";
    setText("tableCount", "0 行");
  }

  function appendRow(result, rec) {
    const tb = $("tableBody");
    const tr = document.createElement("tr");

    const cells = {};
    const mk = (text, cls) => {
      const td = document.createElement("td");
      if (text !== undefined) td.textContent = text;
      if (cls) td.className = cls;
      tr.appendChild(td);
      return td;
    };

    cells.i = mk(String(rec.i));
    cells.cmdAbs = mk(rec.cmdAbs.toFixed(4));
    cells.fbAbs = mk(rec.fbAbs.toFixed(4));
    cells.fbStep = mk(rec.fbStep.toFixed(4));

    const stepErr = (rec.fbStep - result.stepMm) * 1000;
    cells.fbStepErr = mk(fmtSigned(stepErr, 1), Math.abs(stepErr) > 10 ? "err" : (Math.abs(stepErr) <= 3 ? "okc" : ""));

    const cumErr = (rec.fbAbs - rec.i * result.stepMm) * 1000;
    cells.fbCumErr = mk(fmtSigned(cumErr, 1), Math.abs(cumErr) > 20 ? "err" : "");

    const tdExt = document.createElement("td");
    const inp = document.createElement("input");
    inp.type = "number";
    inp.className = "ext";
    inp.step = "0.0001";
    inp.placeholder = "读数";
    inp.value = Number.isFinite(rec.ext) ? rec.ext.toFixed(4) : "";
    inp.addEventListener("input", () => {
      const v = parseFloat(inp.value);
      rec.ext = Number.isFinite(v) ? v : undefined;
      recomputeExternal();
      updateSummary();
      updateCharts();
      saveRun(false);
    });
    tdExt.appendChild(inp);
    tr.appendChild(tdExt);
    cells.ext = tdExt;

    cells.extStep = mk("—");
    cells.extStepErr = mk("—");
    cells.extCum = mk("—");
    cells.extCumErr = mk("—");

    cells.dev = mk(String(rec.dev));
    cells.ms = mk(rec.ms.toFixed(0));
    cells.coin = mk(rec.coin ? "1" : "0", rec.coin ? "okc" : "err");

    rec._cells = cells;
    rec._tr = tr;

    const prev = tb.lastElementChild;
    if (prev) prev.classList.remove("latest");
    tr.classList.add("latest");
    tb.appendChild(tr);
    $("tableWrap").scrollTop = $("tableWrap").scrollHeight;
    setText("tableCount", tb.children.length + " 行");
  }

  function renderAllRows(result) {
    clearTable();
    if (!result || !result.rows) return;
    for (const rec of result.rows) appendRow(result, rec);
    recomputeExternal();
  }

  function setCell(td, text, cls) {
    if (!td) return;
    td.textContent = text;
    td.className = cls || "";
  }

  function recomputeExternal() {
    const r = S.result;
    if (!r || !r.rows) return;
    const stepMm = r.stepMm;
    const start = r.cfg && Number.isFinite(r.cfg.extStart) ? r.cfg.extStart : 0;
    let prevCum = 0;
    let prevHad = false;

    for (const rec of r.rows) {
      const cells = rec._cells;
      if (!cells) continue;
      if (Number.isFinite(rec.ext)) {
        const cum = rec.ext - start;
        let step = null;
        if (rec.i === 1) step = cum;
        else if (prevHad) step = cum - prevCum;
        const stepErr = step === null ? null : (step - stepMm) * 1000;
        const cumErr = (cum - rec.i * stepMm) * 1000;

        rec.extCum = cum;
        rec.extStep = step;
        rec.extErrStep = stepErr;
        rec.extCumErr = cumErr;

        setCell(cells.extCum, cum.toFixed(4), "");
        setCell(cells.extStep, step === null ? "—" : step.toFixed(4), "");
        setCell(cells.extStepErr, stepErr === null ? "—" : fmtSigned(stepErr, 1),
          stepErr === null ? "" : (Math.abs(stepErr) > 20 ? "err" : (Math.abs(stepErr) <= 5 ? "okc" : "")));
        setCell(cells.extCumErr, fmtSigned(cumErr, 1), Math.abs(cumErr) > 20 ? "err" : "");

        prevCum = cum;
        prevHad = true;
      } else {
        rec.extCum = null;
        rec.extStep = null;
        rec.extErrStep = null;
        rec.extCumErr = null;
        setCell(cells.extCum, "—");
        setCell(cells.extStep, "—");
        setCell(cells.extStepErr, "—");
        setCell(cells.extCumErr, "—");
        prevHad = false;
      }
    }
  }

  function finalExternalTravel(result) {
    if (!result || !result.rows) return null;
    const start = result.cfg && Number.isFinite(result.cfg.extStart) ? result.cfg.extStart : 0;
    for (let k = result.rows.length - 1; k >= 0; k--) {
      if (Number.isFinite(result.rows[k].ext)) {
        return result.rows[k].ext - start;
      }
    }
    if (result.cfg && Number.isFinite(result.cfg.extEnd)) {
      return result.cfg.extEnd - start;
    }
    return null;
  }

  /* ---------------- 结果摘要 ---------------- */
  function resetSummary() {
    setHeroNum("heroErr", "—", "µm");
    $("heroErr").className = "hero-number dim";
    $("heroErrSub").textContent = "录入外部终点读数后计算";
    setHeroNum("heroNominal", "—", "mm");
    setHeroNum("heroExternal", "—", "mm");
    setHeroNum("heroFeedback", "—", "mm");
    setHeroNum("heroCommanded", "—", "mm");
    setStat("statFbError", "—");
    setStat("statMaxStep", "—");
    setStat("statStd", "—");
    setStat("statMaxCum", "—");
    setStat("statTime", "—");
    setStat("statAvgStepMs", "—");
    setStat("statQuant", "—", " u");
    setStat("statVerdict", "—");
    $("statVerdict").className = "stat-value";
    $("statFbErrorSub").textContent = "反馈 − 名义目标";
    $("statMaxStepSub").textContent = "相对步长";
    $("statStdSub").textContent = "驱动反馈单步";
    $("statMaxCum").textContent = "—";
    $("statMaxCum").title = "";
    $("statMaxCumSub").textContent = "全行程 |误差| 最大值";
    $("statVerdictSub").textContent = "阈值 0 = 不判定";
  }

  function updateSummary() {
    const r = S.result;
    if (!r || !r.rows || r.rows.length === 0) {
      resetSummary();
      setResultButtons(false);
      return;
    }

    const rows = r.rows;
    const n = rows.length;
    const stepMm = r.stepMm;
    const nominalTotal = n * stepMm;
    const last = rows[n - 1];
    const fbTotal = last.fbAbs;
    const cmdTotal = last.cmdAbs;
    const extTotal = finalExternalTravel(r);
    const extErr = extTotal === null ? null : (extTotal - nominalTotal) * 1000;
    const fbErr = (fbTotal - nominalTotal) * 1000;

    setHeroNum("heroNominal", nominalTotal.toFixed(3), "mm");
    $("heroNominalSub").textContent = `${n} × ${stepMm} mm`;
    setHeroNum("heroExternal", extTotal === null ? "—" : extTotal.toFixed(3), "mm");
    $("heroExternalSub").textContent = extTotal === null ? "未录入外部读数" : "终点读数 − 起点读数";
    setHeroNum("heroFeedback", fbTotal.toFixed(4), "mm");
    $("heroFeedbackSub").textContent = "编码器 P21.17";
    setHeroNum("heroCommanded", cmdTotal.toFixed(4), "mm");
    $("heroCommandedSub").textContent = "上位机 P08.06 累加";

    const heroErr = $("heroErr");
    if (extErr === null) {
      setHeroNum("heroErr", "—", "µm");
      heroErr.className = "hero-number dim";
      $("heroErrSub").textContent = "录入外部终点读数后计算";
    } else {
      setHeroNum("heroErr", fmtSigned(extErr, 1), "µm");
      let cls = "";
      if (r.cfg.thresholdUm > 0) {
        cls = Math.abs(extErr) <= r.cfg.thresholdUm ? "good" : "bad";
      }
      heroErr.className = "hero-number " + cls;
      $("heroErrSub").textContent = `外部实测 ${extTotal.toFixed(3)} mm − 名义 ${nominalTotal.toFixed(3)} mm`;
    }

    setStat("statFbError", fmtSigned(fbErr, 1), " µm");
    $("statFbErrorSub").textContent = `反馈 ${fbTotal.toFixed(4)} − 名义 ${nominalTotal.toFixed(3)} mm`;

    const extSteps = rows.map((x) => x.extStep).filter(Number.isFinite);
    const useExtSteps = extSteps.length > 0;
    const steps = useExtSteps ? extSteps : rows.map((x) => x.fbStep).filter(Number.isFinite);
    let mean = 0;
    let std = 0;
    let maxStepDev = 0;
    if (steps.length) {
      mean = steps.reduce((a, b) => a + b, 0) / steps.length;
      std = Math.sqrt(steps.reduce((a, b) => a + (b - mean) * (b - mean), 0) / steps.length);
      maxStepDev = Math.max(...steps.map((x) => Math.abs(x - stepMm)));
    }
    setStat("statMaxStep", fmt(maxStepDev * 1000, 1), " µm");
    $("statMaxStepSub").textContent = `相对 ${stepMm.toFixed(4)} mm · ${useExtSteps ? "外部实测" : "驱动反馈"}`;
    setStat("statStd", fmt(std * 1000, 1), " µm");
    $("statStdSub").textContent = (useExtSteps ? "外部实测" : "驱动反馈") + "单步";

    let maxCum = 0;
    let hasExt = false;
    for (const x of rows) {
      if (Number.isFinite(x.extCum)) {
        hasExt = true;
        maxCum = Math.max(maxCum, Math.abs(x.extCum - x.i * stepMm) * 1000);
      }
    }
    if (!hasExt) {
      maxCum = 0;
      for (const x of rows) {
        maxCum = Math.max(maxCum, Math.abs(x.fbAbs - x.i * stepMm) * 1000);
      }
    }
    setStat("statMaxCum", fmt(maxCum, 1), " µm");
    $("statMaxCum").title = hasExt ? "外部实测累计误差最大值" : "驱动反馈累计误差最大值";
    $("statMaxCumSub").textContent = hasExt ? "外部实测累计" : "驱动反馈累计";

    const totalMs = (r.endTime || performance.now()) - (r.startTime || performance.now());
    setStat("statTime", fmtElapsed(totalMs));
    const avgMs = rows.reduce((a, b) => a + b.ms, 0) / rows.length;
    setStat("statAvgStepMs", avgMs.toFixed(0), " ms");

    if (r.cfg.thresholdUm > 0 && extErr !== null) {
      const pass = Math.abs(extErr) <= r.cfg.thresholdUm;
      setStat("statVerdict", pass ? "合格" : "超差");
      $("statVerdict").className = "stat-value " + (pass ? "good" : "bad");
      $("statVerdictSub").textContent = `阈值 ±${r.cfg.thresholdUm} µm`;
    } else {
      setStat("statVerdict", "—");
      $("statVerdict").className = "stat-value";
      $("statVerdictSub").textContent = r.cfg.thresholdUm > 0 ? "未录入外部实测" : "阈值 0 = 不判定";
    }

    setStat("statQuant", String(r.stepUnits), " u");
    $("statQuantSub").textContent = (Number.isFinite(r.unitsPerMm) && r.unitsPerMm > 0)
      ? `${(r.stepUnits / r.unitsPerMm).toFixed(4)} mm/步`
      : "—";

    setResultButtons(true);
    setText("tableCount", rows.length + " 行");
  }

  function setResultButtons(has) {
    const active = !!(S.run && S.run.active);
    const disabled = !has || active;
    $("btnExport").disabled = disabled;
    $("btnCopyReport").disabled = disabled;
    $("btnClear").disabled = disabled;
    $("btnApplyExt").disabled = disabled;
  }

  /* ---------------- 图表 ---------------- */
  function clearCharts() {
    if (S.charts.cum) S.charts.cum.clear();
    if (S.charts.step) S.charts.step.clear();
  }

  function updateCharts() {
    const r = S.result;
    if (!r || !r.rows || r.rows.length === 0) {
      clearCharts();
      return;
    }
    const rows = r.rows;
    const xs = rows.map((x) => x.i);

    const fbCum = rows.map((x) => (x.fbAbs - x.i * r.stepMm) * 1000);
    const fbStep = rows.map((x) => x.fbStep);
    const hasExtCum = rows.some((x) => Number.isFinite(x.extCum));
    const hasExtStep = rows.some((x) => Number.isFinite(x.extStep));

    const cumSeries = [];
    if (hasExtCum) {
      cumSeries.push({
        name: "机械实测",
        color: C_EXT,
        unit: " µm",
        values: rows.map((x) => Number.isFinite(x.extCum) ? (x.extCum - x.i * r.stepMm) * 1000 : null)
      });
    }
    cumSeries.push({
      name: "驱动反馈",
      color: C_FB,
      unit: " µm",
      values: fbCum
    });

    const stepSeries = [];
    if (hasExtStep) {
      stepSeries.push({
        name: "机械实测",
        color: C_EXT,
        unit: " mm",
        values: rows.map((x) => Number.isFinite(x.extStep) ? x.extStep : null)
      });
    }
    stepSeries.push({
      name: "驱动反馈",
      color: C_FB,
      unit: " mm",
      values: fbStep
    });

    const actualStep = r.stepUnits / r.unitsPerMm;
    S.charts.cum.setData({
      xs: xs,
      series: cumSeries,
      refValue: 0,
      refLabel: ""
    });
    S.charts.step.setData({
      xs: xs,
      series: stepSeries,
      refValue: actualStep,
      refLabel: "目标 " + actualStep.toFixed(4) + " mm"
    });
  }

  /* ---------------- 保存/恢复结果 ---------------- */
  function saveRun(force) {
    const r = S.result;
    if (!r || r.demo || !r.rows || r.rows.length === 0) return;
    const now = performance.now();
    if (!force && now - S.lastSave < 800) return;
    S.lastSave = now;
    try {
      const payload = {
        version: 1,
        ts: Date.now(),
        cfg: r.cfg,
        stepUnits: r.stepUnits,
        unitsPerMm: r.unitsPerMm,
        countsPerMm: r.countsPerMm,
        unitsPerRev: r.unitsPerRev,
        cpr: r.cpr,
        startFb: r.startFb,
        startCmd: r.startCmd,
        startTime: r.startTime,
        endTime: r.endTime,
        stepMm: r.stepMm,
        rows: r.rows.map((x) => ({
          i: x.i,
          fbAbs: x.fbAbs,
          cmdAbs: x.cmdAbs,
          fbStep: x.fbStep,
          cmdStep: x.cmdStep,
          dev: x.dev,
          ms: x.ms,
          coin: x.coin,
          ext: Number.isFinite(x.ext) ? x.ext : undefined,
          deltaCounts: x.deltaCounts,
          expectedCounts: x.expectedCounts
        }))
      };
      localStorage.setItem(KEY_RUN, JSON.stringify(payload));
    } catch (e) { /* ignore quota */ }
  }

  function restoreSavedRun() {
    let raw = null;
    try { raw = localStorage.getItem(KEY_RUN); } catch (e) { return; }
    if (!raw) return;
    let data = null;
    try { data = JSON.parse(raw); } catch (e) { return; }
    if (!data || !Array.isArray(data.rows) || data.rows.length === 0) return;
    if (!data.cfg) return;

    data.demo = false;
    data.restored = true;
    data.active = false;
    data.rows.forEach((x) => {
      x.extCum = null;
      x.extStep = null;
      x.extErrStep = null;
      x.extCumErr = null;
    });
    if (!Number.isFinite(data.unitsPerRev)) data.unitsPerRev = unitsPerRevForRun();
    if (!Number.isFinite(data.unitsPerMm)) data.unitsPerMm = data.unitsPerRev / data.cfg.lead;
    if (!Number.isFinite(data.countsPerMm)) data.countsPerMm = data.cfg.cpr / data.cfg.lead;
    if (!Number.isFinite(data.stepUnits)) data.stepUnits = Math.round(data.stepMm * data.unitsPerMm);

    S.result = data;
    $("restoreBanner").classList.add("show");
    $("demoBanner").classList.remove("show");
    $("extEnd").value = Number.isFinite(data.cfg.extEnd) ? data.cfg.extEnd : "";
    renderAllRows(data);
    updateSummary();
    updateCharts();
    updateProgress(data.rows.length, data.cfg.count || data.rows.length);
    const last = data.rows[data.rows.length - 1];
    if (last) {
      setText("livePosMm", Number(last.fbAbs.toFixed(3)).toFixed(3));
      setText("livePosCount", "计数 " + Math.round((data.startFb || 0) + last.fbAbs * data.countsPerMm));
      setText("liveCmdMm", last.cmdAbs.toFixed(4) + " mm");
      setText("liveFbMm", last.fbAbs.toFixed(4) + " mm");
      setText("liveDev", last.dev + " 单位");
      setText("liveStepMs", Number.isFinite(last.ms) ? last.ms.toFixed(0) + " ms" : "—");
      const coinEl = $("liveCoin");
      if (coinEl) {
        coinEl.textContent = last.coin ? "1 到位" : "0 未到位";
        coinEl.className = "live-value " + (last.coin ? "good" : "dim");
      }
    }
    log("已恢复上一次测试结果（" + new Date(data.ts).toLocaleString() + "）", "warn");
  }

  function clearResult() {
    if (S.run && S.run.active) return;
    if (!S.result) return;
    const ok = confirm("清空当前结果？已保存的 CSV 不受影响。");
    if (!ok) return;
    S.result = null;
    try { localStorage.removeItem(KEY_RUN); } catch (e) { /* ignore */ }
    clearTable();
    clearCharts();
    resetSummary();
    updateQuantization();
    hideBanners();
    setResultButtons(false);
    $("extEnd").value = "";
    log("结果已清空", "warn");
  }

  function hideBanners() {
    $("restoreBanner").classList.remove("show");
    $("demoBanner").classList.remove("show");
  }

  /* ---------------- 外部终点读数 ---------------- */
  function applyExtEnd() {
    if (!S.result) return;
    const v = parseFloat($("extEnd").value);
    S.result.cfg.extEnd = Number.isFinite(v) ? v : null;
    S.cfg.extEnd = S.result.cfg.extEnd;
    saveSettings();
    updateSummary();
    updateCharts();
    saveRun(true);
    if (Number.isFinite(v)) {
      const total = finalExternalTravel(S.result);
      const nominal = S.result.rows.length * S.result.stepMm;
      log(`外部终点 ${v.toFixed(3)} mm，实测累计 ${total.toFixed(3)} mm，误差 ${fmtSigned((total - nominal) * 1000, 1)} µm`, "ok");
    }
  }

  /* ---------------- CSV / 报告 ---------------- */
  function buildCSV() {
    const r = S.result;
    if (!r || !r.rows || r.rows.length === 0) return "";
    const c = r.cfg;
    const rows = r.rows;
    const nominalTotal = rows.length * r.stepMm;
    const extTotal = finalExternalTravel(r);
    const extErr = extTotal === null ? "" : ((extTotal - nominalTotal) * 1000).toFixed(1);
    const fbTotal = rows[rows.length - 1].fbAbs;
    const fbErr = ((fbTotal - nominalTotal) * 1000).toFixed(1);

    const lines = [];
    lines.push("# SV-X3E 伺服精度测试报告");
    lines.push("# 时间," + new Date().toLocaleString());
    lines.push("# 站号," + c.slave);
    lines.push("# 丝杠导程(mm/转)," + c.lead);
    lines.push("# 指令单位/转," + r.unitsPerRev);
    lines.push("# 脉冲/mm," + r.unitsPerMm.toFixed(4));
    lines.push("# 编码器计数/转," + c.cpr);
    lines.push("# 计数/mm," + r.countsPerMm.toFixed(4));
    lines.push("# 单步目标(mm)," + r.stepMm);
    lines.push("# 步数," + rows.length);
    lines.push("# 单步指令单位," + r.stepUnits);
    lines.push("# 方向," + signText(c.dir));
    lines.push("# 速度(rpm)," + c.speedRpm);
    lines.push("# 外部起点(mm)," + c.extStart);
    lines.push("# 外部终点(mm)," + (Number.isFinite(c.extEnd) ? c.extEnd : ""));
    lines.push("# 名义总位移(mm)," + nominalTotal.toFixed(6));
    lines.push("# 外部实测总位移(mm)," + (extTotal === null ? "" : extTotal.toFixed(6)));
    lines.push("# 机械累计误差(um)," + extErr);
    lines.push("# 驱动反馈总位移(mm)," + fbTotal.toFixed(6));
    lines.push("# 驱动侧累计误差(um)," + fbErr);
    lines.push("");
    lines.push([
      "序号", "指令累计(mm)", "反馈累计(mm)", "反馈单步(mm)", "反馈单步误差(um)", "反馈累计误差(um)",
      "外部读数(mm)", "外部单步(mm)", "外部单步误差(um)", "外部累计(mm)", "外部累计误差(um)",
      "偏差(指令单位)", "耗时(ms)", "COIN"
    ].join(","));

    for (const x of rows) {
      const fbStepErr = ((x.fbStep - r.stepMm) * 1000).toFixed(1);
      const fbCumErr = ((x.fbAbs - x.i * r.stepMm) * 1000).toFixed(1);
      lines.push([
        x.i,
        x.cmdAbs.toFixed(6),
        x.fbAbs.toFixed(6),
        x.fbStep.toFixed(6),
        fbStepErr,
        fbCumErr,
        Number.isFinite(x.ext) ? x.ext.toFixed(4) : "",
        Number.isFinite(x.extStep) ? x.extStep.toFixed(6) : "",
        Number.isFinite(x.extErrStep) ? x.extErrStep.toFixed(1) : "",
        Number.isFinite(x.extCum) ? x.extCum.toFixed(6) : "",
        Number.isFinite(x.extCumErr) ? x.extCumErr.toFixed(1) : "",
        x.dev,
        x.ms.toFixed(0),
        x.coin
      ].join(","));
    }
    return "﻿" + lines.join("\r\n");
  }

  function exportCSV() {
    const r = S.result;
    if (!r || !r.rows || r.rows.length === 0) return;
    const text = buildCSV();
    download("SV-X3E_精度测试_" + stamp() + ".csv", text, "text/csv;charset=utf-8");
    log("已导出 CSV", "ok");
  }

  function buildReportText() {
    const r = S.result;
    if (!r || !r.rows || r.rows.length === 0) return "";
    const rows = r.rows;
    const nominalTotal = rows.length * r.stepMm;
    const extTotal = finalExternalTravel(r);
    const extErr = extTotal === null ? null : (extTotal - nominalTotal) * 1000;
    const last = rows[rows.length - 1];
    const fbErr = (last.fbAbs - nominalTotal) * 1000;
    const extSteps = rows.map((x) => x.extStep).filter(Number.isFinite);
    const useExtSteps = extSteps.length > 0;
    const steps = useExtSteps ? extSteps : rows.map((x) => x.fbStep);
    const stepBasis = useExtSteps ? "外部实测" : "驱动反馈";
    const mean = steps.reduce((a, b) => a + b, 0) / steps.length;
    const std = Math.sqrt(steps.reduce((a, b) => a + (b - mean) * (b - mean), 0) / steps.length);
    const maxStepDev = Math.max(...steps.map((x) => Math.abs(x - r.stepMm))) * 1000;
    let maxCum = 0;
    let maxCumIsExt = false;
    for (const x of rows) {
      if (Number.isFinite(x.extCum)) {
        maxCumIsExt = true;
        maxCum = Math.max(maxCum, Math.abs(x.extCum - x.i * r.stepMm) * 1000);
      }
    }
    if (!maxCumIsExt) {
      for (const x of rows) {
        maxCum = Math.max(maxCum, Math.abs(x.fbAbs - x.i * r.stepMm) * 1000);
      }
    }
    const totalMs = (r.endTime || 0) - (r.startTime || 0);
    const lines = [
      "SV-X3E 伺服精度测试报告",
      "时间：" + new Date().toLocaleString(),
      "站号：" + r.cfg.slave,
      "丝杠：1204，导程 " + r.cfg.lead + " mm/转",
      "换算：" + r.unitsPerRev + " 单位/转，" + r.unitsPerMm.toFixed(2) + " 脉冲/mm；编码器 " + r.cfg.cpr + " 计数/转，" + r.countsPerMm.toFixed(2) + " 计数/mm",
      "",
      "测试：" + rows.length + " 步 × " + r.stepMm + " mm，" + signText(r.cfg.dir) + "，速度 " + r.cfg.speedRpm + " rpm",
      "名义总位移：" + nominalTotal.toFixed(4) + " mm",
      "外部实测总位移：" + (extTotal === null ? "未录入" : extTotal.toFixed(4) + " mm"),
      "机械累计误差：" + (extErr === null ? "未录入" : fmtSigned(extErr, 1) + " µm"),
      "驱动反馈总位移：" + last.fbAbs.toFixed(4) + " mm",
      "驱动侧累计误差：" + fmtSigned(fbErr, 1) + " µm",
      "单步最大偏差（" + stepBasis + "）：" + maxStepDev.toFixed(1) + " µm",
      "单步标准差（" + stepBasis + "）：" + (std * 1000).toFixed(1) + " µm",
      "最大累计误差（" + (maxCumIsExt ? "外部实测" : "驱动反馈") + "）：" + maxCum.toFixed(1) + " µm",
      "总耗时：" + fmtElapsed(totalMs),
      "判定：" + (r.cfg.thresholdUm > 0 && extErr !== null
        ? (Math.abs(extErr) <= r.cfg.thresholdUm ? "合格" : "超差") + "（阈值 ±" + r.cfg.thresholdUm + " µm）"
        : "未设置阈值")
    ];
    return lines.join("\n");
  }

  async function copyReport() {
    const text = buildReportText();
    if (!text) return;
    const ok = await copyText(text);
    if (ok) {
      toast("报告已复制到剪贴板", "ok");
      log("报告已复制", "ok");
    } else {
      toast("复制失败，请手动选择日志/表格", "err");
    }
  }

  /* ---------------- 演示数据 ---------------- */
  function loadDemo() {
    if (S.run && S.run.active) return;
    if (S.result && S.result.rows && S.result.rows.length) {
      const ok = confirm("载入演示数据会覆盖当前结果（可重新测试）。继续？");
      if (!ok) return;
    }
    S.cfg.stepMm = 0.3;
    S.cfg.count = 100;
    S.cfg.dir = 1;
    S.cfg.speedRpm = 100;
    S.cfg.extStart = 0;
    S.cfg.extEnd = null;
    syncUIFromCfg();
    updateQuantization();

    const upm = 90;
    const cpm = 32768;
    const stepMm = 0.3;
    const startFb = 1000000;
    const startCmd = 500;
    let fb = startFb;
    let cmd = startCmd;
    let ext = S.cfg.extStart;
    let seed = 20261127;
    const rnd = () => {
      seed = (seed * 1664525 + 1013904223) >>> 0;
      return seed / 4294967296;
    };
    const rows = [];
    for (let i = 1; i <= 100; i++) {
      const noise = (rnd() - 0.5) * 0.0008;
      const fbStep = stepMm + noise + 0.0000005 * i;
      fb += fbStep * cpm;
      cmd += stepMm * upm;
      const extStep = fbStep + 0.00006 + i * 0.0000004 + (rnd() - 0.5) * 0.0003;
      ext += extStep;
      rows.push({
        i: i,
        fbAbs: (fb - startFb) / cpm,
        cmdAbs: (cmd - startCmd) / upm,
        fbStep: fbStep,
        cmdStep: stepMm,
        dev: Math.round((rnd() - 0.5) * 30),
        ms: 150 + Math.round(rnd() * 40),
        coin: 1,
        deltaCounts: fbStep * cpm,
        expectedCounts: stepMm * cpm,
        ext: ext,
        extCum: null,
        extStep: null,
        extErrStep: null,
        extCumErr: null
      });
    }

    const result = {
      active: false,
      demo: true,
      restored: false,
      stepMm: stepMm,
      count: 100,
      dir: 1,
      stepUnits: 27,
      unitsPerMm: upm,
      countsPerMm: cpm,
      unitsPerRev: 360,
      cpr: 131072,
      startFb: startFb,
      startCmd: startCmd,
      startTime: performance.now() - 18000,
      endTime: performance.now(),
      rows: rows,
      cfg: Object.assign(snapshotCfg(), {
        stepMm: stepMm,
        count: 100,
        dir: 1,
        speedRpm: 100,
        extStart: S.cfg.extStart,
        extEnd: null,
        thresholdUm: 0
      })
    };

    S.result = result;
    S.run = null;
    hideBanners();
    $("demoBanner").classList.add("show");
    clearTable();
    renderAllRows(result);
    recomputeExternal();
    updateSummary();
    updateCharts();
    updateButtons();
    const last = rows[rows.length - 1];
    setText("livePosMm", last.fbAbs.toFixed(3));
    setText("livePosCount", "计数 " + Math.round(startFb + last.fbAbs * cpm));
    setText("liveCmdMm", last.cmdAbs.toFixed(4) + " mm");
    setText("liveFbMm", last.fbAbs.toFixed(4) + " mm");
    setText("liveDev", last.dev + " 单位");
    setText("liveStepMs", last.ms.toFixed(0) + " ms");
    setText("liveSpeed", "100 rpm（演示）");
    const coinEl = $("liveCoin");
    if (coinEl) { coinEl.textContent = "1 到位"; coinEl.className = "live-value good"; }
    updateProgress(100, 100);
    setRunState("", "演示");
    log("已载入演示数据（非实测）", "warn");
    toast("演示数据已载入，仅用于预览报表", "warn", 5000);
  }

  /* ---------------- 模态框 ---------------- */
  function showModal(opts) {
    return new Promise((resolve) => {
      S.modalResolve = resolve;
      S.modalRequireCheck = !!opts.requireCheck;
      $("modalTitle").textContent = opts.title || "确认";
      $("modalBody").innerHTML = opts.body || "";
      $("modalOk").textContent = opts.okText || "确认";
      $("modalCancel").textContent = opts.cancelText || "取消";
      $("modalCancel").style.display = opts.hideCancel ? "none" : "";
      $("modalConfirmWrap").style.display = opts.requireCheck ? "block" : "none";
      $("modalConfirm").checked = false;
      $("modalConfirmText").textContent = opts.checkText || "我已确认";
      $("modalOk").disabled = !!opts.requireCheck;
      $("modal").classList.add("show");
    });
  }

  function closeModal(result) {
    $("modal").classList.remove("show");
    const r = S.modalResolve;
    S.modalResolve = null;
    S.modalRequireCheck = false;
    if (r) r(result);
  }

  /* ---------------- 空闲轮询 ---------------- */
  function startIdlePoll() {
    stopIdlePoll();
    S.idleTimer = setInterval(idleTick, 800);
    idleTick();
  }

  function stopIdlePoll() {
    if (S.idleTimer) clearInterval(S.idleTimer);
    S.idleTimer = null;
  }

  async function idleTick() {
    if (!S.connected || S.busy || (S.run && S.run.active)) return;
    if (S.idleBusy) return;
    S.idleBusy = true;
    try {
      const coin = await readCoin();
      const st = await readCounters();
      let speed = null;
      let alarm = null;
      try {
        const rs = await S.master.readHolding(S.slave, REG.P1500, 3, 600);
        speed = X.s32lo(rs[1], rs[2]);
        const ra = await S.master.readHolding(S.slave, REG.P1529, 1, 600);
        alarm = ra[0];
      } catch (e) { /* ignore */ }
      updateLiveFromData({ counters: st, coin: coin, speed: speed, alarm: alarm });
      S.params.alarm = alarm;
      S.params.speed = speed;
      if (S.params.alarm !== null) updateParamUI();
    } catch (e) {
      /* 空闲轮询失败只记录一次由调用方看到的状态，不刷屏 */
    } finally {
      S.idleBusy = false;
    }
  }

  /* ---------------- 按钮状态 ---------------- */
  function setBusy(b) {
    S.busy = !!b;
    updateButtons();
  }

  function updateButtons() {
    const active = !!(S.run && S.run.active);
    const conn = S.connected;
    const busy = S.busy;
    const hasResult = !!(S.result && S.result.rows && S.result.rows.length);

    $("btnConnect").disabled = conn;
    $("btnDisconnect").disabled = !conn;
    $("btnReadParams").disabled = !conn || busy || active;
    $("btnCfgSingle").disabled = !conn || busy || active;
    $("btnCfgComm").disabled = !conn || busy || active;
    $("btnStart").disabled = !conn || busy || active;
    $("btnPause").disabled = !active;
    $("btnStop").disabled = !conn;
    $("btnStepUp").disabled = !conn || busy || active;
    $("btnStepDown").disabled = !conn || busy || active;
    $("btnReturn").disabled = !conn || busy || active;
    $("btnZero").disabled = !conn || busy;
    $("btnApplyExt").disabled = !hasResult || active;
    $("btnExport").disabled = !hasResult || active;
    $("btnCopyReport").disabled = !hasResult || active;
    $("btnClear").disabled = !hasResult || active;
    $("btnDemo").disabled = active;

    if (S.run && S.run.active) {
      $("btnPause").textContent = S.run.paused ? "继续" : "暂停";
    } else {
      $("btnPause").textContent = "暂停";
    }
  }

  /* ---------------- 事件绑定 ---------------- */
  function bindUI() {
    $("btnConnect").addEventListener("click", connect);
    $("btnDisconnect").addEventListener("click", disconnect);
    $("btnReadParams").addEventListener("click", () => readParams(false));
    $("btnCfgSingle").addEventListener("click", applySingleConfig);
    $("btnCfgComm").addEventListener("click", applyCommConfig);
    $("btnStart").addEventListener("click", startTest);
    $("btnPause").addEventListener("click", togglePause);
    $("btnStop").addEventListener("click", stopRun);
    $("btnStepUp").addEventListener("click", () => singleStep(1));
    $("btnStepDown").addEventListener("click", () => singleStep(-1));
    $("btnReturn").addEventListener("click", returnSteps);
    $("btnZero").addEventListener("click", () => {
      if (S.lastCounters) {
        S.displayZero = S.lastCounters.fb;
        S.cmdZero = S.lastCounters.cmd;
        setText("livePosMm", "0.000");
        log("当前位置已设零", "ok");
      }
    });
    $("btnApplyExt").addEventListener("click", applyExtEnd);
    $("btnDemo").addEventListener("click", loadDemo);
    $("btnExport").addEventListener("click", exportCSV);
    $("btnCopyReport").addEventListener("click", copyReport);
    $("btnClear").addEventListener("click", clearResult);
    $("btnClearLog").addEventListener("click", () => { $("log").innerHTML = ""; });

    $("preset10").addEventListener("click", () => { $("stepCount").value = 10; onCfgChange(); });
    $("preset100").addEventListener("click", () => { $("stepCount").value = 100; onCfgChange(); });
    $("preset30").addEventListener("click", () => { $("stepCount").value = 30; onCfgChange(); });

    const cfgInputs = [
      "slaveId", "stepMm", "stepCount", "dirSel", "speedRpm", "accelMs", "chkWriteAccel",
      "settleMs", "timeoutMs", "maxTravel", "leadMm", "cprVal", "unitsOverride",
      "chkUnitsOverride", "extStart", "thresholdUm", "chkStepByStep", "chkLogFrames"
    ];
    for (const id of cfgInputs) {
      const el = $(id);
      if (!el) continue;
      el.addEventListener("input", onCfgChange);
      el.addEventListener("change", onCfgChange);
    }

    /* 结果区的“起点/阈值”是报告参数，改了要立即重算当前结果 */
    $("extStart").addEventListener("input", syncResultDisplayCfg);
    $("thresholdUm").addEventListener("input", syncResultDisplayCfg);

    $("extEnd").addEventListener("input", () => {
      if (!S.result) return;
      const v = parseFloat($("extEnd").value);
      S.result.cfg.extEnd = Number.isFinite(v) ? v : null;
      S.cfg.extEnd = S.result.cfg.extEnd;
      saveSettings();
      updateSummary();
      updateCharts();
      saveRun(false);
    });

    $("chkLogFrames").addEventListener("change", () => {
      if (S.master) S.master.opts.logFrames = $("chkLogFrames").checked;
    });

    $("modalCancel").addEventListener("click", () => closeModal(false));
    $("modalOk").addEventListener("click", () => {
      if (S.modalRequireCheck && !$("modalConfirm").checked) return;
      closeModal(true);
    });
    $("modalConfirm").addEventListener("change", () => {
      if (S.modalRequireCheck) $("modalOk").disabled = !$("modalConfirm").checked;
    });
    $("modal").addEventListener("click", (e) => {
      if (e.target === $("modal")) closeModal(false);
    });
    document.addEventListener("keydown", (e) => {
      if (e.key === "Escape" && $("modal").classList.contains("show")) closeModal(false);
    });
    window.addEventListener("beforeunload", (e) => {
      if (S.run && S.run.active) {
        e.preventDefault();
        e.returnValue = "";
      }
    });
  }

  function onCfgChange() {
    syncCfgFromUI();
    saveSettings();
    updateQuantization();
    if (S.master) S.master.opts.logFrames = S.cfg.logFrames;
    updateButtons();
    updateChips();
  }

  function syncResultDisplayCfg() {
    if (!S.result || (S.run && S.run.active)) return;
    S.result.cfg.extStart = S.cfg.extStart;
    S.result.cfg.thresholdUm = S.cfg.thresholdUm;
    recomputeExternal();
    updateSummary();
    updateCharts();
    saveRun(false);
  }

  function updateChips() {
    const n = S.cfg.count;
    $("preset10").classList.toggle("active", n === 10);
    $("preset30").classList.toggle("active", n === 30);
    $("preset100").classList.toggle("active", n === 100);
  }

  /* ---------------- 时钟 ---------------- */
  function tickClock() {
    const run = S.run;
    let ms = 0;
    if (run && run.active && run.startTime) {
      ms = performance.now() - run.startTime;
    } else if (S.result && S.result.startTime) {
      ms = (S.result.endTime || S.result.startTime) - S.result.startTime;
    }
    setText("elapsed", fmtElapsed(ms));
  }

  /* ---------------- 初始化 ---------------- */
  function init() {
    loadSettings();
    syncUIFromCfg();

    S.charts.cum = new X.LineChart($("chartCum"), {
      digitsY: 1,
      includeZero: true,
      emptyText: "尚无累计误差数据",
      pad: { l: 62, r: 118, t: 38, b: 36 }
    });
    S.charts.step = new X.LineChart($("chartStep"), {
      digitsY: 4,
      includeZero: false,
      emptyText: "尚无单步数据",
      pad: { l: 62, r: 118, t: 38, b: 36 }
    });

    bindUI();
    resetSummary();
    updateQuantization();
    updateChips();
    setResultButtons(false);
    updateButtons();
    setRunState("", "待机");
    setBadge("connBadge", "connText", "", "未连接");

    if (!("serial" in navigator)) {
      $("btnConnect").disabled = true;
      log("当前浏览器不支持 Web Serial。请用 Chrome 或 Edge 打开本页。", "err");
      toast("请用 Chrome/Edge：当前浏览器不支持 Web Serial", "err", 8000);
    } else if (!window.isSecureContext) {
      log("当前页面不是安全上下文（file:// 可能可用，推荐用“启动.bat”走 localhost）。", "warn");
    } else {
      log("页面已就绪。请选择 USB-RS485 串口，站号默认 3。", "ok");
    }

    restoreSavedRun();
    setInterval(tickClock, 200);
  }

  document.addEventListener("DOMContentLoaded", init);
})();
