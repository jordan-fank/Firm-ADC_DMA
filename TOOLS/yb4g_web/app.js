(() => {
  "use strict";

  const $ = id => document.getElementById(id);
  const KIND_LABELS = { location: "定位上报", telemetry: "仪器状态", other: "其他记录" };
  const state = {
    devices: [], history: [], summary: {}, loaded: false, refreshing: false,
    lastSuccess: 0, threshold: 600, selectedId: null, detail: null,
    detailHistory: [], historyKind: "all", detailRequest: 0, historyRequest: 0,
    map: null, marker: null, mapLocationKey: "",
  };

  function node(tag, className, text) {
    const element = document.createElement(tag);
    if (className) element.className = className;
    if (text !== undefined && text !== null) element.textContent = String(text);
    return element;
  }

  function hasValue(value) {
    return value !== null && value !== undefined && value !== "";
  }

  function display(value) {
    return hasValue(value) ? String(value) : "—";
  }

  function setText(id, value) {
    $(id).textContent = display(value);
  }

  function finiteNumber(value) {
    if (!hasValue(value)) return null;
    const number = Number(value);
    return Number.isFinite(number) ? number : null;
  }

  function formatNumber(value, digits, unit) {
    const number = finiteNumber(value);
    return number === null ? "—" : number.toFixed(digits) + (unit || "");
  }

  function pad(number) {
    return String(number).padStart(2, "0");
  }

  function formatUnix(unix) {
    const value = finiteNumber(unix);
    if (value === null || value <= 0) return "—";
    const date = new Date(value * 1000);
    return `${date.getFullYear()}-${pad(date.getMonth() + 1)}-${pad(date.getDate())} ${pad(date.getHours())}:${pad(date.getMinutes())}:${pad(date.getSeconds())}`;
  }

  function formatTime(value) {
    if (!hasValue(value)) return "—";
    const text = String(value).replace("T", " ");
    return text.replace(/(Z|[+-]\d{2}:?\d{2})$/, "").slice(0, 19);
  }

  function relativeAge(value) {
    const age = finiteNumber(value);
    if (age === null) return "—";
    const seconds = Math.max(0, Math.floor(age));
    if (seconds < 10) return "刚刚";
    if (seconds < 60) return `${seconds} 秒前`;
    if (seconds < 3600) return `${Math.floor(seconds / 60)} 分钟前`;
    if (seconds < 86400) return `${Math.floor(seconds / 3600)} 小时前`;
    return `${Math.floor(seconds / 86400)} 天前`;
  }

  function kindOf(record) {
    if (record && record.telemetry && typeof record.telemetry === "object") return "telemetry";
    if (record && Object.prototype.hasOwnProperty.call(record, "payload_text")) return "other";
    return "location";
  }

  function identityOf(record) {
    if (!record) return "";
    const telemetry = record.telemetry && typeof record.telemetry === "object" ? record.telemetry : {};
    return String(record.device_id || record.imei || telemetry.imei || "").trim();
  }

  function deviceById(id) {
    return state.devices.find(device => device.device_id === id) || null;
  }

  function setPill(element, activity, text) {
    element.className = "status-pill" + (activity ? ` is-${activity.replace(/_/g, "-")}` : "");
    element.textContent = text;
  }

  function activityPill(device) {
    const active = device.activity === "active";
    return node("span", `status-pill ${active ? "is-active" : "is-timed-out"}`, active ? "近期活跃" : "超时未上报");
  }

  function telemetryText(telemetry) {
    if (!telemetry) return { main: "暂无仪器状态", sub: "尚未收到状态 JSON" };
    const details = [];
    const rpm = formatNumber(telemetry.rpm, 1, " rpm");
    const z = formatNumber(telemetry.z_mm, 2, " mm");
    if (rpm !== "—") details.push(rpm);
    if (z !== "—") details.push("Z " + z);
    return { main: display(telemetry.state), sub: details.join(" · ") || "已收到仪器状态" };
  }

  function coordinateText(location) {
    if (!location) return "—";
    const lon = finiteNumber(location.lon);
    const lat = finiteNumber(location.lat);
    if (lon === null || lat === null) return "—";
    return `${display(location.lon)}° ${display(location.ew)} / ${display(location.lat)}° ${display(location.ns)}`;
  }

  function locationText(location) {
    if (!location) return { main: "暂无有效定位", sub: "不以上报时间冒充定位时间" };
    return { main: `${display(location.source)} · ${coordinateText(location)}`, sub: `定位接收 ${formatTime(location.received_at)}` };
  }

  function recordSummary(record) {
    const kind = kindOf(record);
    if (kind === "other") return "收到非 JSON 或其他类型数据";
    if (kind === "telemetry") {
      const telemetry = record.telemetry || {};
      const summary = telemetryText(telemetry);
      return `${summary.main} · ${summary.sub}`;
    }
    const loc = record.loc && typeof record.loc === "object" ? record.loc : {};
    const valid = loc.valid !== undefined ? loc.valid : record.valid;
    if (!valid || valid === "0") return "定位查询完成 · 无有效坐标";
    const source = loc.source || record.source || "定位";
    const normalized = {
      lon: hasValue(loc.lon) ? loc.lon : record.lon,
      lat: hasValue(loc.lat) ? loc.lat : record.lat,
      ew: hasValue(loc.ew) ? loc.ew : record.ew,
      ns: hasValue(loc.ns) ? loc.ns : record.ns,
    };
    return `${source} · ${coordinateText(normalized)}`;
  }

  function devicePrimary(device) {
    const wrapper = node("div", "device-primary");
    const dev = device.dev || "设备";
    wrapper.appendChild(node("div", "device-mark", dev.slice(0, 2).toUpperCase()));
    const text = node("div");
    text.appendChild(node("strong", "device-name", device.dev || "未命名设备"));
    text.appendChild(node("span", "device-id", device.device_id));
    wrapper.appendChild(text);
    return wrapper;
  }

  function textCell(main, sub, muted) {
    const wrapper = node("div");
    wrapper.appendChild(node("span", `cell-main${muted ? " muted" : ""}`, main));
    if (sub) wrapper.appendChild(node("span", "cell-sub", sub));
    return wrapper;
  }

  function detailButton(id) {
    const button = node("button", "detail-button");
    button.type = "button";
    button.appendChild(document.createTextNode("详情"));
    button.appendChild(node("span", "", "→"));
    button.setAttribute("aria-label", `查看设备 ${id} 的详情`);
    button.addEventListener("click", () => openDevice(id));
    return button;
  }

  function filteredDevices() {
    const query = $("deviceSearch").value.trim().toLowerCase();
    const activity = $("activityFilter").value;
    return state.devices.filter(device => {
      const haystack = [device.dev, device.device_id, device.header_device_id, device.imei]
        .filter(hasValue).join(" ").toLowerCase();
      return (!query || haystack.includes(query)) && (activity === "all" || device.activity === activity);
    });
  }

  function renderSummary() {
    setText("metricTotal", state.summary.total ?? 0);
    setText("metricActive", state.summary.active ?? 0);
    setText("metricTimedOut", state.summary.timed_out ?? 0);
    setText("metricLocated", state.summary.with_location ?? 0);
    setText("navDeviceCount", state.summary.total ?? 0);
    const minutes = Math.round(state.threshold / 60);
    $("activeThresholdText").textContent = `近 ${minutes} 分钟有数据上报；不等于 TCP 在线`;
  }

  function renderDevices() {
    const devices = filteredDevices();
    const rows = $("deviceRows");
    const cards = $("deviceCards");
    rows.replaceChildren();
    cards.replaceChildren();

    devices.forEach(device => {
      const row = node("tr");
      const primaryCell = node("td");
      primaryCell.appendChild(devicePrimary(device));
      row.appendChild(primaryCell);
      const statusCell = node("td");
      statusCell.appendChild(activityPill(device));
      row.appendChild(statusCell);
      const timeCell = node("td");
      timeCell.appendChild(textCell(relativeAge(device.last_seen_age_s), formatTime(device.last_seen_at)));
      row.appendChild(timeCell);
      const telemetry = telemetryText(device.telemetry);
      const telemetryCell = node("td");
      telemetryCell.appendChild(textCell(telemetry.main, telemetry.sub, !device.telemetry));
      row.appendChild(telemetryCell);
      const location = locationText(device.location);
      const locationCell = node("td");
      locationCell.appendChild(textCell(location.main, location.sub, !device.location));
      row.appendChild(locationCell);
      const messageCell = node("td");
      messageCell.appendChild(textCell(`#${display(device.last_msg_id)}`, KIND_LABELS[device.last_kind] || "—"));
      row.appendChild(messageCell);
      const actionCell = node("td");
      actionCell.appendChild(detailButton(device.device_id));
      row.appendChild(actionCell);
      rows.appendChild(row);

      const card = node("article", "device-card");
      const top = node("div", "device-card__top");
      top.appendChild(devicePrimary(device));
      top.appendChild(activityPill(device));
      card.appendChild(top);
      const body = node("div", "device-card__body");
      const fields = [
        ["最近上报", `${relativeAge(device.last_seen_age_s)} · ${formatTime(device.last_seen_at)}`],
        ["仪器状态", `${telemetry.main} · ${telemetry.sub}`],
        ["最近有效定位", `${location.main} · ${location.sub}`],
        ["最后消息", `#${display(device.last_msg_id)} · ${KIND_LABELS[device.last_kind] || "—"}`],
      ];
      fields.forEach(([label, value]) => {
        const field = node("div", "device-card__field");
        field.appendChild(node("span", "", label));
        field.appendChild(node("strong", "", value));
        body.appendChild(field);
      });
      card.appendChild(body);
      const footer = node("div", "device-card__footer");
      footer.appendChild(node("span", "cell-sub", `IMEI ${display(device.imei)}`));
      footer.appendChild(detailButton(device.device_id));
      card.appendChild(footer);
      cards.appendChild(card);
    });

    const empty = devices.length === 0;
    document.querySelector(".device-table-wrap").hidden = empty;
    cards.hidden = empty;
    $("deviceEmpty").hidden = !empty;
    if (empty) {
      const filtered = state.devices.length > 0;
      $("deviceEmptyTitle").textContent = filtered ? "没有匹配的设备" : (state.loaded ? "暂无设备数据" : "正在读取设备数据");
      $("deviceEmptyText").textContent = filtered
        ? "请调整搜索内容或状态筛选，然后重试。"
        : (state.history.length
          ? "历史中可能有记录缺少设备标识，未纳入设备总览；请检查 YB4G 设备 ID。"
          : "收到包含设备标识的有效上报后，设备会自动出现在这里。");
    }
    $("deviceResultCount").textContent = `显示 ${devices.length} / ${state.devices.length} 台设备`;
    $("clearFilters").hidden = !$("deviceSearch").value && $("activityFilter").value === "all";
  }

  function renderActivity() {
    const list = $("activityList");
    list.replaceChildren();
    const records = state.history.slice().reverse();
    records.forEach(record => {
      const kind = kindOf(record);
      const id = identityOf(record);
      const device = id ? deviceById(id) : null;
      const item = node("li", "activity-item");
      item.dataset.kind = kind;
      const content = node(device ? "button" : "div", "activity-button");
      if (device) {
        content.type = "button";
        content.addEventListener("click", () => openDevice(device.device_id));
      }
      const top = node("div", "activity-top");
      top.appendChild(node("span", "activity-kind", KIND_LABELS[kind]));
      top.appendChild(node("time", "activity-time", formatTime(record.received_at).slice(5)));
      content.appendChild(top);
      content.appendChild(node("div", "activity-device", device ? (device.dev || device.device_id) : (id || "未识别设备")));
      content.appendChild(node("p", "activity-summary", recordSummary(record)));
      content.appendChild(node("div", "activity-msg", `MSG_ID ${display(record.msg_id)}`));
      item.appendChild(content);
      list.appendChild(item);
    });
    $("activityEmpty").hidden = records.length > 0;
    if (!records.length) $("activityEmpty").textContent = state.loaded ? "暂无上报动态" : "正在读取上报动态…";
  }

  function renderAll() {
    renderSummary();
    renderDevices();
    renderActivity();
  }

  async function fetchJson(url, timeout = 5500) {
    const controller = new AbortController();
    const timer = setTimeout(() => controller.abort(), timeout);
    try {
      const response = await fetch(url, { cache: "no-store", signal: controller.signal });
      if (response.status === 401) {
        window.location.replace("/login");
        throw new Error("unauthorized");
      }
      if (!response.ok) throw new Error(`HTTP ${response.status}`);
      const doc = await response.json();
      if (!doc || doc.ok !== true) throw new Error("接口返回异常");
      return doc;
    } finally {
      clearTimeout(timer);
    }
  }

  function showRefreshError(error) {
    $("connectionDot").className = "status-dot is-error";
    $("dataStatus").textContent = "数据刷新失败";
    const suffix = state.lastSuccess ? `当前显示 ${formatUnix(state.lastSuccess / 1000)} 的最后成功数据。` : "暂未获得有效数据。";
    $("globalErrorText").textContent = `刷新失败：${error.message || "网络异常"}。${suffix}`;
    $("globalError").hidden = false;
  }

  async function refreshData() {
    if (state.refreshing) return;
    state.refreshing = true;
    $("refreshButton").disabled = true;
    $("refreshButton").classList.add("is-spinning");
    $("connectionDot").className = "status-dot is-loading";
    $("dataStatus").textContent = "正在同步数据";
    try {
      const [devicesDoc, historyDoc] = await Promise.all([
        fetchJson("/api/devices"),
        fetchJson("/api/history?limit=30"),
      ]);
      if (!Array.isArray(devicesDoc.devices) || !Array.isArray(historyDoc.history)) {
        throw new Error("接口数据格式不完整");
      }
      state.devices = devicesDoc.devices;
      state.history = historyDoc.history;
      state.summary = devicesDoc.summary || {};
      state.threshold = finiteNumber(devicesDoc.active_threshold_sec) || 600;
      state.loaded = true;
      state.lastSuccess = Date.now();
      renderAll();
      $("globalError").hidden = true;
      $("connectionDot").className = "status-dot is-ok";
      $("dataStatus").textContent = "数据已同步";
      $("lastRefresh").textContent = `更新于 ${formatUnix(state.lastSuccess / 1000)} · 每 5 秒刷新`;
      if (state.selectedId && $("deviceDialog").open) {
        loadDetail(state.selectedId, true);
        loadHistory(state.selectedId, state.historyKind, true);
      }
    } catch (error) {
      showRefreshError(error);
    } finally {
      state.refreshing = false;
      $("refreshButton").disabled = false;
      $("refreshButton").classList.remove("is-spinning");
    }
  }

  function clearMap() {
    state.mapLocationKey = "";
    if (state.marker) {
      state.marker.remove();
      state.marker = null;
    }
    if (state.map) {
      state.map.remove();
      state.map = null;
    }
  }

  function resetDetail(id) {
    setText("detailName", "设备详情");
    setText("detailIdentity", id ? `设备 ID ${id}` : "正在读取设备信息…");
    setPill($("detailActivity"), "", "读取中");
    [
      "detailLastSeen", "detailState", "detailRpm", "detailZ", "detailDeviceTime",
      "detailTelemetryReceived", "detailTelemetryTime", "detailLon", "detailLat",
      "detailLocationTime", "detailCsq", "detailSsta", "detailNetstatus", "detailUpload",
      "detailMsgId", "detailFirmware", "detailNetworkTime",
    ].forEach(field => setText(field, "—"));
    $("detailLocationMeta").textContent = "暂无有效定位";
    $("detailError").hidden = true;
    $("detailHistory").replaceChildren(node("li", "history-item__summary", "正在读取历史记录…"));
    clearMap();
    $("detailMap").hidden = true;
    $("mapFallback").textContent = "定位加载中；坐标信息不受影响。";
  }

  function renderMap(location) {
    const locationKey = [location.received_unix, location.lon, location.lat, location.ew, location.ns].join("|");
    if (state.map && state.mapLocationKey === locationKey) {
      state.map.invalidateSize();
      return;
    }
    clearMap();
    state.mapLocationKey = locationKey;
    const lon = finiteNumber(location.lon);
    const lat = finiteNumber(location.lat);
    if (lon === null || lat === null) {
      $("detailMap").hidden = true;
      $("mapFallback").textContent = "定位坐标无效，无法绘制地图。";
      return;
    }
    if (typeof window.L === "undefined") {
      $("detailMap").hidden = true;
      $("mapFallback").textContent = "地图组件未加载；上方 WGS-84 坐标仍可正常使用。";
      return;
    }
    $("detailMap").hidden = false;
    const signedLon = lon * (location.ew === "W" ? -1 : 1);
    const signedLat = lat * (location.ns === "S" ? -1 : 1);
    state.map = window.L.map("detailMap", { scrollWheelZoom: false, zoomControl: true });
    window.L.tileLayer("https://webrd0{s}.is.autonavi.com/appmaptile?lang=zh_cn&size=1&scale=1&style=8&x={x}&y={y}&z={z}", {
      subdomains: ["1", "2", "3", "4"], maxZoom: 18, attribution: "&copy; 高德地图",
    }).addTo(state.map);
    state.marker = window.L.marker([signedLat, signedLon]).addTo(state.map);
    state.map.setView([signedLat, signedLon], 14);
    requestAnimationFrame(() => {
      if (state.map) state.map.invalidateSize();
    });
    $("mapFallback").textContent = "WGS-84 坐标 · 高德底图存在纠偏偏差，仅供现场参考。";
  }

  function uploadText(record) {
    const up = record && record.up && typeof record.up === "object" ? record.up : {};
    const uploadState = hasValue(record && record.upload_state) ? record.upload_state : up.state;
    const status = hasValue(record && record.upload_status) ? record.upload_status : up.status;
    const labels = { 0: "空闲", 1: "等待服务器 ACK", 2: "服务器已确认", 3: "失败 / 超时" };
    const label = labels[uploadState] || (hasValue(uploadState) ? `状态 ${uploadState}` : "—");
    return hasValue(status) ? `${label} · STATUS ${status}` : label;
  }

  function renderDetail(doc) {
    const device = doc.device;
    const records = doc.records || {};
    setText("detailName", device.dev || "未命名设备");
    setText("detailIdentity", `ID ${device.device_id} · IMEI ${display(device.imei)}`);
    setPill($("detailActivity"), device.activity, device.activity === "active" ? "近期活跃" : "超时未上报");
    setText("detailLastSeen", `${relativeAge(device.last_seen_age_s)} · ${formatTime(device.last_seen_at)}`);

    const telemetry = device.telemetry;
    if (telemetry) {
      setText("detailState", telemetry.state || "已上报");
      setText("detailRpm", formatNumber(telemetry.rpm, 1, " rpm"));
      setText("detailZ", formatNumber(telemetry.z_mm, 2, " mm"));
      setText("detailDeviceTime", formatTime(telemetry.ts_src));
      setText("detailTelemetryReceived", formatTime(telemetry.received_at));
      setText("detailTelemetryTime", formatTime(telemetry.received_at));
    } else {
      ["detailState", "detailRpm", "detailZ", "detailDeviceTime", "detailTelemetryReceived", "detailTelemetryTime"].forEach(id => setText(id, "—"));
    }

    const location = device.location;
    if (location) {
      setText("detailLon", `${display(location.lon)}° ${display(location.ew)}`);
      setText("detailLat", `${display(location.lat)}° ${display(location.ns)}`);
      $("detailLocationMeta").textContent = `${display(location.source)} · 定位年龄 ${display(location.age_s)} 秒 · query_ok ${display(location.query_ok)}`;
      setText("detailLocationTime", formatTime(location.received_at));
      renderMap(location);
    } else {
      setText("detailLon", "—");
      setText("detailLat", "—");
      setText("detailLocationTime", "—");
      $("detailLocationMeta").textContent = "暂无有效定位；不会使用其他设备或无坐标记录填充。";
      clearMap();
      $("detailMap").hidden = true;
      $("mapFallback").textContent = "收到有效定位后可在此查看地图。";
    }

    const candidates = [records.last, records.latest_location, records.latest_telemetry].filter(Boolean);
    const netRecord = candidates.find(record => {
      const net = record.net && typeof record.net === "object" ? record.net : {};
      return Object.keys(net).length > 0 || hasValue(record.ssta) || hasValue(record.csq);
    }) || {};
    const net = netRecord.net && typeof netRecord.net === "object" ? netRecord.net : {};
    setText("detailCsq", hasValue(net.csq) ? net.csq : netRecord.csq);
    setText("detailSsta", hasValue(net.ssta) ? net.ssta : netRecord.ssta);
    setText("detailNetstatus", hasValue(net.netstatus) ? net.netstatus : netRecord.netstatus);
    setText("detailFirmware", netRecord.fw);
    setText("detailNetworkTime", netRecord.received_at ? `来源 ${formatTime(netRecord.received_at)}` : "—");
    setText("detailUpload", uploadText(records.last));
    setText("detailMsgId", records.last ? records.last.msg_id : device.last_msg_id);
  }

  async function loadDetail(id, silent) {
    const request = ++state.detailRequest;
    try {
      const doc = await fetchJson(`/api/devices/${encodeURIComponent(id)}`);
      if (request !== state.detailRequest || state.selectedId !== id) return;
      state.detail = doc;
      renderDetail(doc);
      $("detailError").hidden = true;
    } catch (error) {
      if (request !== state.detailRequest || state.selectedId !== id || silent) return;
      $("detailError").textContent = `设备详情加载失败：${error.message || "网络异常"}`;
      $("detailError").hidden = false;
    }
  }

  function renderDetailHistory() {
    const list = $("detailHistory");
    list.replaceChildren();
    const records = state.detailHistory.slice().reverse();
    if (!records.length) {
      list.appendChild(node("li", "history-item__summary", "当前分类下暂无历史记录。"));
      return;
    }
    records.forEach(record => {
      const kind = kindOf(record);
      const item = node("li", "history-item");
      const top = node("div", "history-item__top");
      top.appendChild(node("span", "history-item__kind", KIND_LABELS[kind]));
      top.appendChild(node("time", "history-item__time", formatTime(record.received_at)));
      item.appendChild(top);
      item.appendChild(node("p", "history-item__summary", recordSummary(record)));
      item.appendChild(node("div", "history-item__msg", `MSG_ID ${display(record.msg_id)}`));
      list.appendChild(item);
    });
  }

  async function loadHistory(id, kind, silent) {
    const request = ++state.historyRequest;
    if (!silent) $("detailHistory").replaceChildren(node("li", "history-item__summary", "正在读取历史记录…"));
    const params = new URLSearchParams({ limit: "100", device_id: id, kind });
    try {
      const doc = await fetchJson(`/api/history?${params.toString()}`);
      if (request !== state.historyRequest || state.selectedId !== id || kind !== state.historyKind) return;
      state.detailHistory = doc.history;
      renderDetailHistory();
    } catch (error) {
      if (request !== state.historyRequest || state.selectedId !== id || silent) return;
      $("detailHistory").replaceChildren(node("li", "history-item__summary", `历史加载失败：${error.message || "网络异常"}`));
    }
  }

  function openDevice(id) {
    if (!id) return;
    state.selectedId = id;
    state.detail = null;
    state.detailHistory = [];
    state.historyKind = "all";
    state.detailRequest += 1;
    state.historyRequest += 1;
    document.querySelectorAll(".history-tabs button").forEach(button => {
      button.classList.toggle("is-active", button.dataset.kind === "all");
    });
    resetDetail(id);
    if (!$("deviceDialog").open) $("deviceDialog").showModal();
    document.body.classList.add("dialog-open");
    loadDetail(id, false);
    loadHistory(id, "all", false);
  }

  function bindEvents() {
    $("refreshButton").addEventListener("click", refreshData);
    $("deviceSearch").addEventListener("input", renderDevices);
    $("activityFilter").addEventListener("change", renderDevices);
    $("clearFilters").addEventListener("click", () => {
      $("deviceSearch").value = "";
      $("activityFilter").value = "all";
      renderDevices();
      $("deviceSearch").focus();
    });
    $("closeDialog").addEventListener("click", () => $("deviceDialog").close());
    $("deviceDialog").addEventListener("click", event => {
      if (event.target === $("deviceDialog")) $("deviceDialog").close();
    });
    $("deviceDialog").addEventListener("close", () => {
      document.body.classList.remove("dialog-open");
      state.selectedId = null;
      state.detail = null;
      state.detailHistory = [];
      state.detailRequest += 1;
      state.historyRequest += 1;
      clearMap();
    });
    document.querySelectorAll(".history-tabs button").forEach(button => {
      button.addEventListener("click", () => {
        if (!state.selectedId || button.dataset.kind === state.historyKind) return;
        state.historyKind = button.dataset.kind;
        document.querySelectorAll(".history-tabs button").forEach(item => {
          item.classList.toggle("is-active", item === button);
        });
        loadHistory(state.selectedId, state.historyKind, false);
      });
    });
    document.querySelectorAll(".nav-link").forEach(link => {
      link.addEventListener("click", () => {
        document.querySelectorAll(".nav-link").forEach(item => item.classList.toggle("is-active", item === link));
      });
    });
    document.addEventListener("visibilitychange", () => {
      if (document.visibilityState === "visible") refreshData();
    });
  }

  bindEvents();
  renderSummary();
  renderDevices();
  refreshData();
  setInterval(() => {
    if (document.visibilityState === "visible") refreshData();
  }, 5000);
})();
