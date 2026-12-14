"use strict";
/* ============================================================
   chart.js — 无依赖 Canvas 折线图
   深色仪表盘 · 双系列 · 十字线悬停 · 端点直标
   ============================================================ */
window.X3E = window.X3E || {};

(function () {
  const X = window.X3E;

  function niceStep(raw) {
    const v = Math.max(Math.abs(raw), 1e-9);
    const exp = Math.floor(Math.log10(v));
    const f = v / Math.pow(10, exp);
    let nf;
    if (f <= 1) nf = 1;
    else if (f <= 2) nf = 2;
    else if (f <= 2.5) nf = 2.5;
    else if (f <= 5) nf = 5;
    else nf = 10;
    return nf * Math.pow(10, exp);
  }

  function fmtNum(v, digits) {
    if (!Number.isFinite(v)) return "—";
    let x = v;
    const eps = Math.pow(10, -digits) / 2;
    if (Math.abs(x) < eps) x = 0;
    return x.toFixed(digits);
  }

  class LineChart {
    constructor(canvas, opts) {
      this.canvas = canvas;
      this.ctx = canvas.getContext("2d");
      this.opts = Object.assign({
        surface: "#141a24",
        grid: "#253143",
        axis: "#38465b",
        ink: "#c7d3e3",
        muted: "#7f90a8",
        refColor: "#4d5d76",
        pad: { l: 62, r: 118, t: 38, b: 36 },
        digitsY: 2,
        includeZero: false,
        emptyText: "等待测试数据",
        minWidthForEndLabels: 560
      }, opts || {});
      this.data = null;
      this.hover = -1;
      this._plot = null;
      this._tip = null;
      this._bind();
      this._resize();
    }

    _bind() {
      this.canvas.addEventListener("pointermove", (e) => this._onMove(e));
      this.canvas.addEventListener("pointerleave", () => {
        this.hover = -1;
        this.draw();
        this._hideTip();
      });
      window.addEventListener("resize", () => this._resize());
      if (window.ResizeObserver) {
        this._ro = new ResizeObserver(() => this._resize());
        this._ro.observe(this.canvas.parentElement);
      }
    }

    _resize() {
      const rect = this.canvas.getBoundingClientRect();
      const w = Math.max(0, Math.floor(rect.width));
      const h = Math.max(0, Math.floor(rect.height));
      const dpr = window.devicePixelRatio || 1;
      if (this.canvas.width !== Math.round(w * dpr) || this.canvas.height !== Math.round(h * dpr)) {
        this.canvas.width = Math.round(w * dpr);
        this.canvas.height = Math.round(h * dpr);
      }
      this._w = w;
      this._h = h;
      this.ctx.setTransform(dpr, 0, 0, dpr, 0, 0);
      this.draw();
    }

    setData(data) {
      this.data = data;
      this.hover = -1;
      this.draw();
    }

    clear() {
      this.data = null;
      this.hover = -1;
      this.draw();
      this._hideTip();
    }

    _hideTip() {
      if (this._tip) this._tip.style.display = "none";
    }

    _ensureTip() {
      if (this._tip) return this._tip;
      const el = document.createElement("div");
      el.className = "chart-tip";
      el.style.display = "none";
      document.body.appendChild(el);
      this._tip = el;
      return el;
    }

    _onMove(e) {
      if (!this.data || !this._plot) return;
      const rect = this.canvas.getBoundingClientRect();
      const x = e.clientX - rect.left;
      const y = e.clientY - rect.top;
      const p = this._plot;
      if (x < p.l || x > p.l + p.w || y < p.t || y > p.t + p.h) {
        if (this.hover !== -1) {
          this.hover = -1;
          this.draw();
          this._hideTip();
        }
        return;
      }
      const xs = this.data.xs;
      const n = xs.length;
      if (n === 0) return;
      const minX = xs[0];
      const maxX = xs[n - 1];
      const t = maxX === minX ? 0.5 : (x - p.l) / p.w;
      const xv = minX + t * (maxX - minX);
      let best = 0;
      let bestD = Infinity;
      for (let i = 0; i < n; i++) {
        const d = Math.abs(xs[i] - xv);
        if (d < bestD) { bestD = d; best = i; }
      }
      if (this.hover !== best) {
        this.hover = best;
        this.draw();
      }
      this._showTip(best, e.clientX, e.clientY);
    }

    _showTip(i, clientX, clientY) {
      const el = this._ensureTip();
      const d = this.data;
      const lines = ["第 " + d.xs[i] + " 步"];
      for (const s of d.series) {
        const v = s.values[i];
        if (v === null || v === undefined || !Number.isFinite(v)) {
          lines.push(s.name + "：—");
        } else {
          lines.push(s.name + "：" + fmtNum(v, this.opts.digitsY) + (s.unit || ""));
        }
      }
      el.textContent = lines.join("\n");
      el.style.whiteSpace = "pre";
      el.style.display = "block";
      const w = el.offsetWidth;
      const h = el.offsetHeight;
      let left = clientX + 14;
      let top = clientY + 14;
      if (left + w > window.innerWidth - 8) left = clientX - w - 14;
      if (top + h > window.innerHeight - 8) top = clientY - h - 14;
      el.style.left = left + "px";
      el.style.top = top + "px";
    }

    draw() {
      const ctx = this.ctx;
      const W = this._w || 0;
      const H = this._h || 0;
      if (!ctx || W <= 0 || H <= 0) return;

      const o = this.opts;
      ctx.clearRect(0, 0, W, H);
      ctx.fillStyle = o.surface;
      ctx.fillRect(0, 0, W, H);

      const pad = o.pad;
      const plot = {
        l: pad.l,
        t: pad.t,
        w: Math.max(10, W - pad.l - pad.r),
        h: Math.max(10, H - pad.t - pad.b)
      };
      this._plot = plot;

      const d = this.data;
      const hasData = d && d.series && d.series.some((s) => s.values.some((v) => Number.isFinite(v)));

      if (!hasData) {
        ctx.fillStyle = o.muted;
        ctx.font = '13px "Microsoft YaHei UI","Microsoft YaHei",system-ui,sans-serif';
        ctx.textAlign = "center";
        ctx.textBaseline = "middle";
        ctx.fillText(o.emptyText, W / 2, H / 2);
        return;
      }

      /* ---- y 范围 ---- */
      let min = Infinity;
      let max = -Infinity;
      for (const s of d.series) {
        for (const v of s.values) {
          if (Number.isFinite(v)) {
            if (v < min) min = v;
            if (v > max) max = v;
          }
        }
      }
      if (d.refValue !== null && d.refValue !== undefined && Number.isFinite(d.refValue)) {
        if (d.refValue < min) min = d.refValue;
        if (d.refValue > max) max = d.refValue;
      }
      if (o.includeZero) {
        if (min > 0) min = 0;
        if (max < 0) max = 0;
      }
      if (!Number.isFinite(min) || !Number.isFinite(max)) { min = 0; max = 1; }
      if (min === max) {
        const dv = Math.abs(min) > 1e-9 ? Math.abs(min) * 0.1 : 1;
        min -= dv;
        max += dv;
      }
      const span = max - min;
      min -= span * 0.12;
      max += span * 0.12;

      const yStep0 = niceStep((max - min) / 5);
      let y0 = Math.floor(min / yStep0) * yStep0;
      let y1 = Math.ceil(max / yStep0) * yStep0;
      let yTicks = [];
      for (let v = y0; v <= y1 + yStep0 * 1e-6; v += yStep0) yTicks.push(v);
      if (yTicks.length > 12) {
        const st = niceStep((y1 - y0) / 5);
        yTicks = [];
        for (let v = Math.floor(y0 / st) * st; v <= y1 + st * 1e-6; v += st) yTicks.push(v);
        y0 = yTicks[0];
        y1 = yTicks[yTicks.length - 1];
      }

      const xs = d.xs;
      const n = xs.length;
      const minX = n ? xs[0] : 0;
      const maxX = n ? xs[n - 1] : 1;

      const yMap = (v) => plot.t + plot.h - ((v - y0) / (y1 - y0)) * plot.h;
      const xMap = (v) => {
        if (n <= 1) return plot.l + plot.w / 2;
        return plot.l + ((v - minX) / (maxX - minX || 1)) * plot.w;
      };

      /* ---- 网格 ---- */
      ctx.lineWidth = 1;
      ctx.strokeStyle = o.grid;
      ctx.beginPath();
      for (const v of yTicks) {
        const y = Math.round(yMap(v)) + 0.5;
        ctx.moveTo(plot.l, y);
        ctx.lineTo(plot.l + plot.w, y);
      }
      ctx.stroke();

      /* ---- 轴文字 ---- */
      ctx.font = '11px "Cascadia Mono","Consolas",monospace';
      ctx.fillStyle = o.muted;
      ctx.textAlign = "right";
      ctx.textBaseline = "middle";
      for (const v of yTicks) {
        ctx.fillText(fmtNum(v, o.digitsY), plot.l - 9, yMap(v));
      }

      const xTickCount = Math.min(7, Math.max(2, Math.floor(plot.w / 90)));
      const seen = new Set();
      ctx.textAlign = "center";
      ctx.textBaseline = "top";
      for (let k = 0; k <= xTickCount; k++) {
        const v = Math.round(minX + ((maxX - minX) * k) / xTickCount);
        if (seen.has(v)) continue;
        seen.add(v);
        const x = xMap(v);
        ctx.fillText(String(v), x, plot.t + plot.h + 9);
      }

      /* ---- 基线与参考线 ---- */
      ctx.strokeStyle = o.axis;
      ctx.beginPath();
      ctx.moveTo(plot.l, plot.t + plot.h + 0.5);
      ctx.lineTo(plot.l + plot.w, plot.t + plot.h + 0.5);
      ctx.stroke();

      if (d.refValue !== null && d.refValue !== undefined && Number.isFinite(d.refValue) &&
          d.refValue >= y0 && d.refValue <= y1) {
        const y = Math.round(yMap(d.refValue)) + 0.5;
        ctx.strokeStyle = o.refColor;
        ctx.beginPath();
        ctx.moveTo(plot.l, y);
        ctx.lineTo(plot.l + plot.w, y);
        ctx.stroke();
      }
      if (d.refLabel) {
        ctx.font = '10px "Cascadia Mono","Consolas",monospace';
        ctx.fillStyle = o.muted;
        ctx.textAlign = "right";
        ctx.textBaseline = "middle";
        ctx.fillText(d.refLabel, plot.l + plot.w, 16);
      }

      /* ---- 系列 ---- */
      const endLabels = [];
      for (const s of d.series) {
        const color = s.color;
        ctx.strokeStyle = color;
        ctx.lineWidth = 2;
        ctx.lineJoin = "round";
        ctx.lineCap = "round";
        ctx.beginPath();
        let started = false;
        let lastIdx = -1;
        for (let i = 0; i < n; i++) {
          const v = s.values[i];
          if (!Number.isFinite(v)) { started = false; continue; }
          const x = xMap(xs[i]);
          const y = yMap(v);
          if (!started) { ctx.moveTo(x, y); started = true; } else { ctx.lineTo(x, y); }
          lastIdx = i;
        }
        ctx.stroke();

        if (n <= 40) {
          for (let i = 0; i < n; i++) {
            const v = s.values[i];
            if (!Number.isFinite(v)) continue;
            const x = xMap(xs[i]);
            const y = yMap(v);
            ctx.beginPath();
            ctx.fillStyle = o.surface;
            ctx.arc(x, y, 5.5, 0, Math.PI * 2);
            ctx.fill();
            ctx.beginPath();
            ctx.fillStyle = color;
            ctx.arc(x, y, 3.5, 0, Math.PI * 2);
            ctx.fill();
          }
        }

        if (lastIdx >= 0) {
          const x = xMap(xs[lastIdx]);
          const y = yMap(s.values[lastIdx]);
          ctx.beginPath();
          ctx.fillStyle = o.surface;
          ctx.arc(x, y, 6.5, 0, Math.PI * 2);
          ctx.fill();
          ctx.beginPath();
          ctx.fillStyle = color;
          ctx.arc(x, y, 4.5, 0, Math.PI * 2);
          ctx.fill();
          endLabels.push({
            y,
            color,
            text: s.name + " " + fmtNum(s.values[lastIdx], o.digitsY) + (s.unit || "")
          });
        }
      }

      /* ---- 端点直标（右侧留白内） ---- */
      if (W >= o.minWidthForEndLabels && endLabels.length) {
        endLabels.sort((a, b) => a.y - b.y);
        const gap = 15;
        for (let i = 1; i < endLabels.length; i++) {
          if (endLabels[i].y - endLabels[i - 1].y < gap) {
            endLabels[i].y = endLabels[i - 1].y + gap;
          }
        }
        ctx.font = '11px "Cascadia Mono","Consolas",monospace';
        ctx.textAlign = "left";
        ctx.textBaseline = "middle";
        for (const lab of endLabels) {
          const lx = plot.l + plot.w + 8;
          const ly = Math.max(plot.t + 8, Math.min(plot.t + plot.h - 4, lab.y));
          ctx.strokeStyle = lab.color;
          ctx.lineWidth = 2;
          ctx.beginPath();
          ctx.moveTo(lx, ly);
          ctx.lineTo(lx + 10, ly);
          ctx.stroke();
          ctx.fillStyle = o.ink;
          ctx.fillText(lab.text, lx + 15, ly);
        }
      }

      /* ---- 图例 ---- */
      if (d.series.length >= 2) {
        ctx.font = '11px "Microsoft YaHei UI","Microsoft YaHei",system-ui,sans-serif';
        ctx.textBaseline = "middle";
        let lx = plot.l;
        const ly = 16;
        for (const s of d.series) {
          ctx.strokeStyle = s.color;
          ctx.lineWidth = 2;
          ctx.beginPath();
          ctx.moveTo(lx, ly);
          ctx.lineTo(lx + 14, ly);
          ctx.stroke();
          ctx.fillStyle = o.ink;
          ctx.textAlign = "left";
          ctx.fillText(s.name, lx + 19, ly);
          lx += 19 + ctx.measureText(s.name).width + 18;
        }
      }

      /* ---- 悬停十字线 ---- */
      if (this.hover >= 0 && this.hover < n) {
        const hx = xMap(xs[this.hover]);
        ctx.strokeStyle = "#667a95";
        ctx.lineWidth = 1;
        ctx.beginPath();
        ctx.moveTo(Math.round(hx) + 0.5, plot.t);
        ctx.lineTo(Math.round(hx) + 0.5, plot.t + plot.h);
        ctx.stroke();

        for (const s of d.series) {
          const v = s.values[this.hover];
          if (!Number.isFinite(v)) continue;
          const x = xMap(xs[this.hover]);
          const y = yMap(v);
          ctx.beginPath();
          ctx.fillStyle = o.surface;
          ctx.arc(x, y, 7.5, 0, Math.PI * 2);
          ctx.fill();
          ctx.beginPath();
          ctx.fillStyle = s.color;
          ctx.arc(x, y, 5, 0, Math.PI * 2);
          ctx.fill();
        }
      }
    }
  }

  X.LineChart = LineChart;
  X.chartFmt = fmtNum;
})();
