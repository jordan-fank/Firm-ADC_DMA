#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
YB2511-1 / M100MG-C1 4G 定位接收 + 网页查看

一个文件、只用 Python 标准库，Ubuntu 22.04 自带 Python 3.10 可直接运行：
  - TCP 0.0.0.0:9000 接收 DTU 透传的 YB4G 容器，校验 CRC32，回 YBAK；
  - HTTP 0.0.0.0:8080 提供网页和 /api/latest；
  - 最新记录写入 yb4g_latest.json，历史追加到 yb4g_history.jsonl。

运行：
  python3 yb4g_web_server.py

可选环境变量（本地调试时避免占用 9000/8080）：
  YB4G_TCP_PORT=19000 YB4G_HTTP_PORT=18080 python3 yb4g_web_server.py

登录账号（必须设置；未设置时 HTTP 返回 503，TCP 9000 仍照常收帧）：
  YB4G_WEB_USER=admin YB4G_WEB_PASSWORD=*** python3 yb4g_web_server.py

网页：
  http://<服务器公网 IP>:8080/
"""

import hmac
import json
import math
import os
import secrets
import socket
import struct
import sys
import threading
import time
import traceback
import zlib
from datetime import datetime, timedelta, timezone
from http.cookies import SimpleCookie
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from urllib.parse import parse_qs, unquote, urlparse

TCP_HOST = "0.0.0.0"
TCP_PORT = int(os.environ.get("YB4G_TCP_PORT", "9000"))
HTTP_HOST = "0.0.0.0"
HTTP_PORT = int(os.environ.get("YB4G_HTTP_PORT", "8080"))

BASE_DIR = os.path.dirname(os.path.abspath(__file__))
LATEST_FILE = os.path.join(BASE_DIR, "yb4g_latest.json")
HISTORY_FILE = os.path.join(BASE_DIR, "yb4g_history.jsonl")
DEVICES_FILE = os.path.join(BASE_DIR, "yb4g_devices.json")
WEB_DIR = os.path.join(BASE_DIR, "yb4g_web")
MAX_HISTORY = 500
MAX_PAYLOAD = 2 * 1024 * 1024
ACTIVE_THRESHOLD_SEC = 600
MAX_DEVICE_ID_LEN = 64

# 单账号登录：只保护 HTTP 页面和 API，TCP 9000 收帧逻辑不受影响。
WEB_USER = os.environ.get("YB4G_WEB_USER", "")
WEB_PASSWORD = os.environ.get("YB4G_WEB_PASSWORD", "")
SESSION_COOKIE = "yb4g_session"
SESSION_TTL_SEC = 12 * 3600
LOGIN_DELAY_SEC = 1.0
MAX_LOGIN_BODY = 4096

try:
    # nohup 重定向到日志文件时也保持实时输出，方便看 YB4G/ACK。
    sys.stdout.reconfigure(line_buffering=True)
    sys.stderr.reconfigure(line_buffering=True)
except Exception:
    pass

CST = timezone(timedelta(hours=8))
DATA_LOCK = threading.Lock()
LATEST = {}
HISTORY = []
DEVICES = {}
SESSIONS = {}
SESSIONS_LOCK = threading.Lock()

# 只暴露页面明确需要的资源，避免把脚本或运行数据当成静态文件公开。
STATIC_FILES = {
    "/": ("index.html", "text/html; charset=utf-8"),
    "/login": ("login.html", "text/html; charset=utf-8"),
    "/app.css": ("app.css", "text/css; charset=utf-8"),
    "/app.js": ("app.js", "application/javascript; charset=utf-8"),
    "/assets/origtech-logo.png": ("assets/origtech-logo.png", "image/png"),
}


def now_iso():
    return datetime.now(CST).isoformat(timespec="seconds")


def log_line(message):
    """带时间的运行日志，便于和现场上位机日志按时间对齐。"""
    print("{} {}".format(now_iso(), message))


def auth_configured():
    return bool(WEB_USER) and bool(WEB_PASSWORD)


def _cookie_token(handler):
    """从 Cookie 头取会话 token；格式异常按未登录处理。"""
    raw = handler.headers.get("Cookie", "")
    if not raw:
        return ""
    try:
        jar = SimpleCookie(raw)
    except Exception:
        return ""
    morsel = jar.get(SESSION_COOKIE)
    return morsel.value if morsel else ""


def _session_valid(token):
    if not token:
        return False
    now = time.time()
    with SESSIONS_LOCK:
        expires = SESSIONS.get(token)
        if expires is None:
            return False
        if expires <= now:
            del SESSIONS[token]
            return False
        return True


def _create_session():
    token = secrets.token_urlsafe(32)
    now = time.time()
    with SESSIONS_LOCK:
        for key in [key for key, expires in SESSIONS.items() if expires <= now]:
            del SESSIONS[key]
        SESSIONS[token] = now + SESSION_TTL_SEC
    return token


def _drop_session(token):
    if token:
        with SESSIONS_LOCK:
            SESSIONS.pop(token, None)


def _session_cookie(token, max_age=SESSION_TTL_SEC):
    return "{}={}; Path=/; Max-Age={}; HttpOnly; SameSite=Lax".format(
        SESSION_COOKIE, token, max_age)


def _clean_device_id(value):
    """返回可稳定使用的设备标识；异常标识不进入设备投影。"""
    if value is None or isinstance(value, (dict, list)):
        return ""
    text = str(value).strip()
    if not text or len(text) > MAX_DEVICE_ID_LEN:
        return ""
    if any(ord(char) < 32 or ord(char) == 127 for char in text):
        return ""
    return text


def record_identity(record):
    """设备主键以容器头为准，payload IMEI 仅作兼容回退。"""
    if not isinstance(record, dict):
        return "", ""
    header_id = _clean_device_id(record.get("device_id"))
    if header_id:
        return header_id, "header"
    telemetry = record.get("telemetry")
    payload_imei = record.get("imei")
    if not payload_imei and isinstance(telemetry, dict):
        payload_imei = telemetry.get("imei")
    payload_id = _clean_device_id(payload_imei)
    return (payload_id, "payload") if payload_id else ("", "")


def record_kind(record):
    if isinstance(record.get("telemetry"), dict):
        return "telemetry"
    if "payload_text" in record:
        return "other"
    return "location"


def _record_unix(record):
    try:
        return max(0, int(record.get("received_unix", 0)))
    except (TypeError, ValueError, AttributeError):
        return 0


def _location_dict(record):
    telemetry = record.get("telemetry")
    if isinstance(telemetry, dict) and isinstance(telemetry.get("loc"), dict):
        return telemetry["loc"]
    loc = record.get("loc")
    return loc if isinstance(loc, dict) else {}


def _coordinate_valid(value, minimum, maximum):
    if value is None or value == "":
        return False
    try:
        number = float(value)
    except (TypeError, ValueError):
        return False
    return math.isfinite(number) and minimum <= number <= maximum


def location_summary(record):
    """提取最近一次真实有效定位，坐标文本不做浮点回写。"""
    if not isinstance(record, dict):
        return None
    loc = _location_dict(record)
    valid = loc.get("valid", record.get("valid"))
    if not valid or valid == "0":
        return None
    query_ok = loc.get("query_ok", record.get("query_ok", 1))
    if query_ok in (0, "0", False):
        return None
    lon = loc.get("lon", record.get("lon"))
    lat = loc.get("lat", record.get("lat"))
    if not _coordinate_valid(lon, -180.0, 180.0):
        return None
    if not _coordinate_valid(lat, -90.0, 90.0):
        return None
    return {
        "received_at": record.get("received_at", ""),
        "received_unix": _record_unix(record),
        "valid": True,
        "source": loc.get("source") or record.get("source") or "",
        "lon": lon,
        "lat": lat,
        "ew": loc.get("ew", record.get("ew", "")),
        "ns": loc.get("ns", record.get("ns", "")),
        "age_s": loc.get("age_s", record.get("age_s")),
        "query_ok": query_ok,
    }


def merge_device_record(record):
    """把一条有效记录合并进设备投影，不让定位与仪器状态互相覆盖。"""
    device_id, identity_source = record_identity(record)
    if not device_id:
        return
    received = _record_unix(record)
    entry = DEVICES.get(device_id)
    if entry is None:
        entry = {
            "first_seen": received,
            "last_seen": 0,
            "identity_source": identity_source,
            "last_record": None,
            "latest_location": None,
            "latest_telemetry": None,
        }
        DEVICES[device_id] = entry

    if received and (not entry.get("first_seen") or received < entry["first_seen"]):
        entry["first_seen"] = received
    if received >= entry.get("last_seen", 0):
        entry["last_seen"] = received
        entry["identity_source"] = identity_source
        entry["last_record"] = record

    if record_kind(record) == "telemetry":
        previous = entry.get("latest_telemetry")
        if not previous or received >= _record_unix(previous):
            entry["latest_telemetry"] = record
    if location_summary(record) is not None:
        previous = entry.get("latest_location")
        if not previous or received >= _record_unix(previous):
            entry["latest_location"] = record


def save_devices():
    """设备投影独立原子写盘，调用方捕获异常，不影响旧历史和 YBAK。"""
    tmp = DEVICES_FILE + ".tmp"
    with open(tmp, "w", encoding="utf-8") as f:
        json.dump({"version": 1, "devices": DEVICES}, f, ensure_ascii=False)
    os.replace(tmp, DEVICES_FILE)


def _device_summary(device_id, entry, now):
    last = entry.get("last_record") if isinstance(entry.get("last_record"), dict) else {}
    telemetry_record = entry.get("latest_telemetry")
    telemetry_record = telemetry_record if isinstance(telemetry_record, dict) else {}
    telemetry = telemetry_record.get("telemetry")
    telemetry = telemetry if isinstance(telemetry, dict) else {}
    location_record = entry.get("latest_location")
    location = location_summary(location_record) if isinstance(location_record, dict) else None
    last_seen = max(0, int(entry.get("last_seen", 0) or 0))
    age = max(0, now - last_seen) if last_seen else None
    active = age is not None and age <= ACTIVE_THRESHOLD_SEC
    dev = telemetry.get("dev") or last.get("dev") or ""
    if not dev and location_record:
        dev = location_record.get("dev", "")
    tm_summary = None
    if telemetry_record and telemetry:
        tm_summary = {
            "received_at": telemetry_record.get("received_at", ""),
            "received_unix": _record_unix(telemetry_record),
            "dev": telemetry.get("dev", ""),
            "imei": telemetry.get("imei", ""),
            "ts_src": telemetry.get("ts_src", ""),
            "state": telemetry.get("state", ""),
            "rpm": telemetry.get("rpm"),
            "z_mm": telemetry.get("z_mm"),
            "loc": telemetry.get("loc") if isinstance(telemetry.get("loc"), dict) else {},
        }
    return {
        "device_id": device_id,
        "header_device_id": last.get("device_id") or device_id,
        "identity_source": entry.get("identity_source", "header"),
        "imei": last.get("imei") or telemetry.get("imei") or device_id,
        "dev": dev,
        "first_seen": int(entry.get("first_seen", 0) or 0),
        "last_seen": last_seen,
        "last_seen_at": datetime.fromtimestamp(last_seen, CST).isoformat(timespec="seconds") if last_seen else "",
        "last_seen_age_s": age,
        "activity": "active" if active else "timed_out",
        "last_kind": record_kind(last) if last else None,
        "last_msg_id": last.get("msg_id"),
        "has_location": location is not None,
        "location": location,
        "telemetry": tm_summary,
    }


def build_devices_response(now=None):
    now = int(time.time()) if now is None else int(now)
    with DATA_LOCK:
        devices = [(device_id, _device_summary(device_id, entry, now))
                   for device_id, entry in DEVICES.items()]
    devices.sort(key=lambda item: (-item[1]["last_seen"], item[0]))
    rows = [item[1] for item in devices]
    return {
        "ok": True,
        "server_time": now,
        "active_threshold_sec": ACTIVE_THRESHOLD_SEC,
        "summary": {
            "total": len(rows),
            "active": sum(row["activity"] == "active" for row in rows),
            "timed_out": sum(row["activity"] == "timed_out" for row in rows),
            "with_location": sum(row["has_location"] for row in rows),
        },
        "devices": rows,
    }


def build_device_detail(device_id, now=None):
    now = int(time.time()) if now is None else int(now)
    with DATA_LOCK:
        entry = DEVICES.get(device_id)
        if entry is None:
            return None
        return {
            "ok": True,
            "server_time": now,
            "active_threshold_sec": ACTIVE_THRESHOLD_SEC,
            "device": _device_summary(device_id, entry, now),
            "records": {
                "last": entry.get("last_record"),
                "latest_location": entry.get("latest_location"),
                "latest_telemetry": entry.get("latest_telemetry"),
            },
        }


def crc16_ccitt(data):
    """CRC16-CCITT，初值 0xFFFF，多项式 0x1021；与固件 YBAK 校验一致。"""
    crc = 0xFFFF
    for byte in data:
        crc ^= byte << 8
        for _ in range(8):
            if crc & 0x8000:
                crc = ((crc << 1) ^ 0x1021) & 0xFFFF
            else:
                crc = (crc << 1) & 0xFFFF
    return crc


def load_state():
    global LATEST, HISTORY, DEVICES
    try:
        if os.path.exists(LATEST_FILE):
            with open(LATEST_FILE, "r", encoding="utf-8") as f:
                LATEST = json.load(f)
    except Exception as exc:
        print("[STATE] 读取最新记录失败:", exc)

    try:
        if os.path.exists(HISTORY_FILE):
            rows = []
            with open(HISTORY_FILE, "r", encoding="utf-8") as f:
                for line in f:
                    line = line.strip()
                    if not line:
                        continue
                    try:
                        rows.append(json.loads(line))
                    except Exception:
                        pass
            HISTORY = rows[-MAX_HISTORY:]
    except Exception as exc:
        print("[STATE] 读取历史失败:", exc)

    # 设备投影独立保存，旧历史只用于首次迁移和补齐，不截断已有设备。
    DEVICES = {}
    try:
        if os.path.exists(DEVICES_FILE):
            with open(DEVICES_FILE, "r", encoding="utf-8") as f:
                saved = json.load(f)
            candidates = saved.get("devices", {}) if saved.get("version", 1) == 1 else {}
            for key, value in candidates.items():
                device_id = _clean_device_id(key)
                if not device_id or not isinstance(value, dict):
                    continue
                try:
                    first_seen = max(0, int(value.get("first_seen", 0) or 0))
                    last_seen = max(0, int(value.get("last_seen", 0) or 0))
                except (TypeError, ValueError):
                    continue
                DEVICES[device_id] = {
                    "first_seen": first_seen or last_seen,
                    "last_seen": last_seen,
                    "identity_source": value.get("identity_source", "header"),
                    "last_record": value.get("last_record") if isinstance(value.get("last_record"), dict) else None,
                    "latest_location": value.get("latest_location") if isinstance(value.get("latest_location"), dict) else None,
                    "latest_telemetry": value.get("latest_telemetry") if isinstance(value.get("latest_telemetry"), dict) else None,
                }
    except Exception as exc:
        log_line("[STATE] 读取设备投影失败: {}".format(exc))

    for record in HISTORY:
        if isinstance(record, dict):
            merge_device_record(record)
    if isinstance(LATEST, dict) and LATEST:
        merge_device_record(LATEST)
    if DEVICES:
        try:
            save_devices()
        except Exception as exc:
            log_line("[STATE] 迁移设备投影失败: {}".format(exc))


def store_record(record):
    global LATEST, HISTORY
    with DATA_LOCK:
        LATEST = record
        HISTORY.append(record)
        if len(HISTORY) > MAX_HISTORY:
            del HISTORY[:-MAX_HISTORY]
        merge_device_record(record)

        try:
            tmp = LATEST_FILE + ".tmp"
            with open(tmp, "w", encoding="utf-8") as f:
                json.dump(record, f, ensure_ascii=False, indent=2)
            os.replace(tmp, LATEST_FILE)

            with open(HISTORY_FILE, "a", encoding="utf-8") as f:
                f.write(json.dumps(record, ensure_ascii=False) + "\n")
        except Exception as exc:
            print("[STATE] 写入记录失败:", exc)

        try:
            save_devices()
        except Exception as exc:
            log_line("[STATE] 写入设备投影失败: {}".format(exc))


def extract_record(header, payload):
    """把 YB4G 头和 JSON payload 变成网页友好的扁平记录。

    固件 YB4G 头的 TYPE 恒为 1（遥测容器），定位和仪器状态都走这个容器，
    所以按 JSON 内容区分：
      - doc["type"] == "status"：PC 提交的仪器状态（rpm/z_mm/state/dev）
      - 其余 dict：LBS/GNSS 定位查询结果（原有逻辑）
    非 JSON 类型：保留少量文本，不解析。
    """
    ver = header[4]
    msg_type = header[5]
    flags = header[6]
    header_len = struct.unpack_from("<H", header, 8)[0]
    payload_len = struct.unpack_from("<I", header, 10)[0]
    crc32 = struct.unpack_from("<I", header, 14)[0]
    msg_id = struct.unpack_from("<I", header, 18)[0]
    ts_ms = struct.unpack_from("<Q", header, 22)[0]
    device_id = header[30:46].split(b"\0", 1)[0].decode("ascii", "ignore")

    text = payload.decode("utf-8", "replace")
    doc = None
    if len(payload) <= 200 * 1024:
        try:
            doc = json.loads(text)
        except Exception:
            doc = None

    record = {
        "received_at": now_iso(),
        "received_unix": int(time.time()),
        "ver": ver,
        "type": msg_type,
        "flags": flags,
        "header_len": header_len,
        "payload_len": payload_len,
        "crc32": crc32,
        "msg_id": msg_id,
        "ts_ms": ts_ms,
        "device_id": device_id,
        "dev": "",
        "source": "",
        "valid": False,
        "lon": "",
        "lat": "",
        "ew": "",
        "ns": "",
        "age_s": None,
        "imei": device_id,
        "net": {},
        "up": {},
        "loc": {},
        # TELEMETRY 专属字段（非遥测帧为 None）
        "telemetry": None,
    }

    if isinstance(doc, dict) and doc.get("type") == "status":
        # --- TELEMETRY 仪器状态帧（固件 YB4G TYPE 恒为 1，按内容识别） ---
        loc = doc.get("loc")
        loc = loc if isinstance(loc, dict) else {"valid": 0}
        tm = {
            "dev": doc.get("dev", ""),
            "imei": doc.get("imei", device_id),
            "ts_src": doc.get("ts", ""),
            "state": doc.get("state", ""),
            "rpm": doc.get("rpm"),
            "z_mm": doc.get("z_mm"),
            "loc": loc,
        }
        record.update({
            "imei": tm["imei"],
            "dev": tm["dev"],
            "source": "TELEMETRY",
            "valid": bool(loc.get("valid")),
            "lon": loc.get("lon", ""),
            "lat": loc.get("lat", ""),
            "upload_state": 2,
            "upload_status": 0,
            "telemetry": tm,
        })
    elif isinstance(doc, dict):
        # --- LBS/GNSS 定位帧（原有逻辑）---
        loc = doc.get("loc")
        net = doc.get("net")
        up = doc.get("up")
        loc = loc if isinstance(loc, dict) else {}
        net = net if isinstance(net, dict) else {}
        up = up if isinstance(up, dict) else {}

        record.update({
            "imei": doc.get("imei") or device_id,
            "dev": doc.get("dev", ""),
            "fw": doc.get("fw"),
            "ts_src": doc.get("ts_src"),
            "loc": loc,
            "net": net,
            "up": up,
            "source": loc.get("source", ""),
            "valid": bool(loc.get("valid")),
            "lon": loc.get("lon", ""),
            "lat": loc.get("lat", ""),
            "ew": loc.get("ew", ""),
            "ns": loc.get("ns", ""),
            "age_s": loc.get("age_s"),
            "query_ok": loc.get("query_ok"),
            "ssta": net.get("ssta"),
            "netstatus": net.get("netstatus"),
            "csq": net.get("csq"),
            "upload_state": up.get("state"),
            "upload_status": up.get("status"),
        })

        # 服务器收到并通过 CRC，补成"服务器已确认"。
        if record.get("upload_state") is None:
            record["upload_state"] = 2
            record["upload_status"] = 0
    else:
        # 阶段 2 图片帧等二进制内容；保留少量文本，不塞进网页。
        record["payload_text"] = text[:2000]

    return record


def handle_client(conn, addr):
    log_line("[TCP] connect {}".format(addr))
    buf = bytearray()
    conn.settimeout(None)

    try:
        while True:
            chunk = conn.recv(8192)
            if not chunk:
                break
            buf.extend(chunk)

            while True:
                idx = buf.find(b"YB4G")
                if idx < 0:
                    # 保留末尾 3 字节，防止 "YB4G" 被拆到两次 recv。
                    if len(buf) > 3:
                        del buf[:-3]
                    if len(buf) > 1024 * 1024:
                        buf.clear()
                    break

                if idx > 0:
                    del buf[:idx]

                if len(buf) < 46:
                    break

                header_len = struct.unpack_from("<H", buf, 8)[0]
                payload_len = struct.unpack_from("<I", buf, 10)[0]
                if header_len != 46 or payload_len > MAX_PAYLOAD:
                    # 假头：丢一个字节重新找 YB4G。
                    del buf[0]
                    continue

                total = header_len + payload_len
                if len(buf) < total:
                    break

                header = bytes(buf[:46])
                payload = bytes(buf[46:total])
                crc_expected = struct.unpack_from("<I", header, 14)[0]
                crc_actual = zlib.crc32(payload) & 0xFFFFFFFF
                msg_id = struct.unpack_from("<I", header, 18)[0]

                if header[4] == 1 and crc_expected == crc_actual:
                    status = 0
                    record = extract_record(header, payload)
                    store_record(record)
                    if record.get("telemetry"):
                        tm = record["telemetry"]
                        log_line("[YB4G] TELEMETRY msg={} from={} dev={} state={} rpm={} z_mm={}".format(
                            msg_id, addr[0],
                            tm.get("dev"), tm.get("state"),
                            tm.get("rpm"), tm.get("z_mm")))
                    else:
                        log_line("[YB4G] msg={} from={} source={} lon={} lat={} valid={}".format(
                            msg_id, addr[0], record.get("source"),
                            record.get("lon"), record.get("lat"), record.get("valid")))
                else:
                    status = 1
                    log_line("[YB4G] CRC/VER error msg={} from={} ver={} plen={} expect={:08X} actual={:08X}".format(
                        msg_id, addr[0], header[4], payload_len,
                        crc_expected, crc_actual))
                    log_line("[YB4G]   payload head={} tail={}".format(
                        payload[:32].hex(), payload[-16:].hex()))

                ack = b"YBAK" + bytes((header[4] if header[4] == 1 else 1,
                                       status)) + struct.pack("<I", msg_id)
                ack += struct.pack("<H", crc16_ccitt(ack[4:10]))
                conn.sendall(ack)
                if status == 0:
                    del buf[:total]
                else:
                    # 坏帧只丢 1 字节重新找 YB4G：若这是被截断的帧，紧跟在
                    # 后面的 MCU 重试帧仍能被正确解析，而不是被整帧误删。
                    del buf[0]

    except ConnectionResetError:
        pass
    except Exception:
        log_line("[TCP] error from {}".format(addr))
        traceback.print_exc()
    finally:
        try:
            conn.close()
        except Exception:
            pass
        log_line("[TCP] disconnect {}".format(addr))


def tcp_server():
    with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as sock:
        sock.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        sock.bind((TCP_HOST, TCP_PORT))
        sock.listen(8)
        log_line("[TCP] listening 0.0.0.0:{}".format(TCP_PORT))
        while True:
            conn, addr = sock.accept()
            threading.Thread(target=handle_client, args=(conn, addr),
                             daemon=True).start()


class Handler(BaseHTTPRequestHandler):
    def _send(self, code, body, content_type, headers=None):
        self.send_response(code)
        self.send_header("Content-Type", content_type)
        self.send_header("Content-Length", str(len(body)))
        self.send_header("Cache-Control", "no-store")
        self.send_header("X-Content-Type-Options", "nosniff")
        for name, value in (headers or ()):
            self.send_header(name, value)
        self.end_headers()
        if body:
            self.wfile.write(body)

    def _send_json(self, code, doc):
        body = json.dumps(doc, ensure_ascii=False).encode("utf-8")
        self._send(code, body, "application/json; charset=utf-8")

    def _redirect(self, code, location, headers=None):
        extra = [("Location", location)]
        extra.extend(headers or ())
        self._send(code, b"", "text/plain; charset=utf-8", extra)

    def _send_auth_unconfigured(self, path):
        message = "未配置登录账号：请设置 YB4G_WEB_USER / YB4G_WEB_PASSWORD 后重启服务。"
        if path.startswith("/api/"):
            self._send_json(503, {"ok": False, "error": "auth not configured"})
        else:
            self._send(503, message.encode("utf-8"), "text/plain; charset=utf-8")

    def _read_form(self):
        try:
            length = int(self.headers.get("Content-Length", "0"))
        except ValueError:
            return None
        if length <= 0 or length > MAX_LOGIN_BODY:
            return None
        return parse_qs(self.rfile.read(length).decode("utf-8", "replace"))

    def _handle_login(self):
        form = self._read_form()
        username = (form.get("username") or [""])[0] if form else ""
        password = (form.get("password") or [""])[0] if form else ""
        user_ok = hmac.compare_digest(
            username.encode("utf-8"), WEB_USER.encode("utf-8"))
        pass_ok = hmac.compare_digest(
            password.encode("utf-8"), WEB_PASSWORD.encode("utf-8"))
        if form is not None and user_ok and pass_ok:
            token = _create_session()
            log_line("[AUTH] login ok from={}".format(self.address_string()))
            self._redirect(303, "/", [("Set-Cookie", _session_cookie(token))])
            return
        log_line("[AUTH] login failed from={}".format(self.address_string()))
        if LOGIN_DELAY_SEC > 0:
            time.sleep(LOGIN_DELAY_SEC)
        self._redirect(303, "/login?error=1")

    def _handle_logout(self):
        _drop_session(_cookie_token(self))
        self._redirect(303, "/login?logged_out=1",
                       [("Set-Cookie", _session_cookie("", max_age=0))])

    def _serve_static(self, path):
        relative, content_type = STATIC_FILES[path]
        file_path = os.path.join(WEB_DIR, *relative.split("/"))
        try:
            with open(file_path, "rb") as f:
                body = f.read()
        except OSError:
            self._send(404, b"not found", "text/plain; charset=utf-8")
            return
        self._send(200, body, content_type)

    def do_GET(self):
        parsed = urlparse(self.path)
        path = parsed.path

        if path == "/health":
            self._send(200, b"ok", "text/plain; charset=utf-8")
            return

        if not auth_configured():
            self._send_auth_unconfigured(path)
            return

        if path == "/login":
            if _session_valid(_cookie_token(self)):
                self._redirect(303, "/")
            else:
                self._serve_static(path)
            return

        if path == "/assets/origtech-logo.png":
            self._serve_static(path)
            return

        if not _session_valid(_cookie_token(self)):
            if path.startswith("/api/"):
                self._send_json(401, {"ok": False, "error": "unauthorized"})
            else:
                self._redirect(302, "/login")
            return

        if path in STATIC_FILES:
            self._serve_static(path)
            return

        if path == "/api/devices":
            self._send_json(200, build_devices_response())
            return

        if path.startswith("/api/devices/"):
            raw_id = path[len("/api/devices/"):]
            device_id = unquote(raw_id) if raw_id and "/" not in raw_id else ""
            detail = build_device_detail(device_id) if device_id else None
            if detail is None:
                self._send_json(404, {"ok": False, "error": "device not found"})
            else:
                self._send_json(200, detail)
            return

        if path == "/api/latest":
            with DATA_LOCK:
                latest = LATEST
                history = HISTORY[-30:]
            self._send_json(200, {"ok": True, "latest": latest, "history": history})
            return

        if path == "/api/history":
            query = parse_qs(parsed.query)
            try:
                limit = int(query.get("limit", ["100"])[0])
            except ValueError:
                limit = 100
            limit = max(1, min(MAX_HISTORY, limit))
            kind = query.get("kind", ["all"])[0] or "all"
            if kind not in ("all", "location", "telemetry", "other"):
                self._send_json(400, {"ok": False, "error": "invalid kind"})
                return
            device_id = query.get("device_id", [""])[0]
            with DATA_LOCK:
                rows = HISTORY
                if device_id:
                    rows = [row for row in rows if record_identity(row)[0] == device_id]
                if kind != "all":
                    rows = [row for row in rows if record_kind(row) == kind]
                rows = rows[-limit:]
            self._send_json(200, {"ok": True, "history": rows})
            return

        self._send(404, b"not found", "text/plain; charset=utf-8")

    def do_POST(self):
        path = urlparse(self.path).path
        if not auth_configured():
            self._send_auth_unconfigured(path)
            return
        if path == "/login":
            self._handle_login()
            return
        if path == "/logout":
            self._handle_logout()
            return
        self._send(405, b"method not allowed", "text/plain; charset=utf-8")

    def log_message(self, fmt, *args):
        # 自动刷新不打印 API 日志，避免设备页每 5 秒刷屏。
        if "/api/" not in self.requestline:
            print("[HTTP] {} - {}".format(self.address_string(), fmt % args))


def main():
    load_state()
    if auth_configured():
        log_line("[AUTH] 登录已启用")
    else:
        log_line("[AUTH] 未配置 YB4G_WEB_USER / YB4G_WEB_PASSWORD：HTTP 页面返回 503，TCP 正常接收")
    threading.Thread(target=tcp_server, daemon=True).start()
    httpd = ThreadingHTTPServer((HTTP_HOST, HTTP_PORT), Handler)
    print("[WEB] http://<公网IP>:{}".format(HTTP_PORT))
    print("[INFO] TCP {} / HTTP {}，Ctrl+C 停止".format(TCP_PORT, HTTP_PORT))
    try:
        httpd.serve_forever()
    except KeyboardInterrupt:
        print("\n[INFO] stopping")
    finally:
        httpd.server_close()


if __name__ == "__main__":
    main()
