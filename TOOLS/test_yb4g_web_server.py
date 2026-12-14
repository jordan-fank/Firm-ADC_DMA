#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""YB4G 云服务的协议、存储和 HTTP API 回归测试。"""

import http.client
import importlib.util
import json
import struct
import tempfile
import threading
import time
import unittest
import urllib.error
import urllib.parse
import urllib.request
import zlib
from http.server import ThreadingHTTPServer
from pathlib import Path


MODULE_PATH = Path(__file__).with_name("yb4g_web_server.py")
SPEC = importlib.util.spec_from_file_location("yb4g_web_server", MODULE_PATH)
server = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(server)


class FakeConnection:
    """按预设分片向 handle_client 提供数据，并记录 YBAK。"""

    def __init__(self, chunks):
        self.chunks = list(chunks)
        self.sent = bytearray()

    def settimeout(self, _value):
        pass

    def recv(self, _size):
        return self.chunks.pop(0) if self.chunks else b""

    def sendall(self, data):
        self.sent.extend(data)

    def close(self):
        pass


def make_frame(msg_id=1, device_id="863434081335009", doc=None, payload=None):
    if payload is None:
        payload = json.dumps(doc or {
            "v": 1,
            "type": "telemetry",
            "dev": "YB2511-1",
            "imei": device_id,
            "loc": {
                "valid": 1,
                "source": "LBS",
                "lon": "119.2233740",
                "lat": "34.6048400",
                "ew": "E",
                "ns": "N",
                "age_s": 2,
            },
        }, ensure_ascii=False).encode("utf-8")
    header = bytearray(46)
    header[:4] = b"YB4G"
    header[4] = 1
    header[5] = 1
    struct.pack_into("<H", header, 8, 46)
    struct.pack_into("<I", header, 10, len(payload))
    struct.pack_into("<I", header, 14, zlib.crc32(payload) & 0xFFFFFFFF)
    struct.pack_into("<I", header, 18, msg_id)
    struct.pack_into("<Q", header, 22, 123456)
    header[30:30 + len(device_id)] = device_id.encode("ascii")
    return bytes(header) + payload


def location_doc(device_id, query_ok=1, valid=1):
    return {
        "v": 1,
        "type": "telemetry",
        "dev": "YB2511-1",
        "imei": device_id,
        "loc": {
            "valid": valid,
            "source": "LBS",
            "lon": "119.2233740",
            "lat": "34.6048400",
            "ew": "E",
            "ns": "N",
            "age_s": 2,
            "query_ok": query_ok,
        },
    }


def status_doc(device_id, state="2d_done", with_location=False):
    loc = {"valid": 0}
    if with_location:
        loc = location_doc(device_id)["loc"]
    return {
        "v": 1,
        "type": "status",
        "dev": "YB2511-1",
        "imei": device_id,
        "ts": "2026-12-09T16:00:00",
        "state": state,
        "rpm": 1800.0,
        "z_mm": 12.5,
        "loc": loc,
    }


class ServerTestCase(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory()
        root = Path(self.temp.name)
        self.old_files = (server.LATEST_FILE, server.HISTORY_FILE, server.DEVICES_FILE)
        server.LATEST_FILE = str(root / "yb4g_latest.json")
        server.HISTORY_FILE = str(root / "yb4g_history.jsonl")
        server.DEVICES_FILE = str(root / "yb4g_devices.json")
        self.old_web_dir = server.WEB_DIR
        web_dir = root / "yb4g_web"
        (web_dir / "assets").mkdir(parents=True)
        (web_dir / "index.html").write_text("<h1>test</h1>", encoding="utf-8")
        (web_dir / "login.html").write_text(
            '<form method="post" action="/login"><input name="username"><input name="password"></form>',
            encoding="utf-8")
        (web_dir / "app.css").write_text("body{}", encoding="utf-8")
        (web_dir / "app.js").write_text("void 0;", encoding="utf-8")
        (web_dir / "assets" / "origtech-logo.png").write_bytes(b"test-png")
        server.WEB_DIR = str(web_dir)
        self.old_log_line = server.log_line
        server.log_line = lambda _message: None
        self.old_auth = (
            server.WEB_USER, server.WEB_PASSWORD, server.LOGIN_DELAY_SEC)
        server.WEB_USER = "tester"
        server.WEB_PASSWORD = "test-pass"
        server.LOGIN_DELAY_SEC = 0.0
        with server.SESSIONS_LOCK:
            server.SESSIONS.clear()
        server.LATEST = {}
        server.HISTORY = []
        server.DEVICES = {}
        self.httpd = None
        self.http_thread = None

    def tearDown(self):
        if self.httpd is not None:
            self.httpd.shutdown()
            self.httpd.server_close()
            self.http_thread.join(timeout=2)
        server.LATEST_FILE, server.HISTORY_FILE, server.DEVICES_FILE = self.old_files
        server.WEB_DIR = self.old_web_dir
        server.log_line = self.old_log_line
        server.WEB_USER, server.WEB_PASSWORD, server.LOGIN_DELAY_SEC = self.old_auth
        with server.SESSIONS_LOCK:
            server.SESSIONS.clear()
        self.temp.cleanup()

    def start_http(self):
        self.httpd = ThreadingHTTPServer(("127.0.0.1", 0), server.Handler)
        self.http_thread = threading.Thread(
            target=self.httpd.serve_forever, daemon=True)
        self.http_thread.start()
        return "http://127.0.0.1:{}".format(self.httpd.server_port)

    def request_raw(self, method, path, body=None, headers=None):
        conn = http.client.HTTPConnection(
            "127.0.0.1", self.httpd.server_port, timeout=2)
        try:
            conn.request(method, path, body=body, headers=headers or {})
            response = conn.getresponse()
            payload = response.read()
            out_headers = {
                name.lower(): value for name, value in response.getheaders()}
            return response.status, out_headers, payload
        finally:
            conn.close()

    def login(self, username="tester", password="test-pass"):
        body = urllib.parse.urlencode(
            {"username": username, "password": password}).encode("utf-8")
        status, headers, _ = self.request_raw(
            "POST", "/login", body,
            {"Content-Type": "application/x-www-form-urlencoded"})
        self.assertEqual(status, 303)
        cookie = headers.get("set-cookie", "")
        self.assertIn("yb4g_session=", cookie)
        return cookie.split(";", 1)[0]

    @staticmethod
    def get_json(url, headers=None):
        request = urllib.request.Request(url, headers=headers or {})
        with urllib.request.urlopen(request, timeout=2) as response:
            return response.status, json.loads(response.read().decode("utf-8"))

    def store_frames(self, frames):
        for frame in frames:
            conn = FakeConnection([frame])
            server.handle_client(conn, ("127.0.0.1", 12345))
            self.assertEqual(conn.sent[5], 0)

    def test_fragmented_frame_and_ybak(self):
        frame = make_frame(msg_id=7)
        conn = FakeConnection([b"noise", frame[:5], frame[5:31], frame[31:]])
        server.handle_client(conn, ("127.0.0.1", 12345))

        self.assertEqual(len(server.HISTORY), 1)
        self.assertEqual(server.HISTORY[0]["msg_id"], 7)
        self.assertEqual(len(conn.sent), 12)
        self.assertEqual(conn.sent[:4], b"YBAK")
        self.assertEqual(conn.sent[5], 0)
        self.assertEqual(struct.unpack_from("<I", conn.sent, 6)[0], 7)
        expected_crc = server.crc16_ccitt(conn.sent[4:10])
        self.assertEqual(struct.unpack_from("<H", conn.sent, 10)[0], expected_crc)

    def test_bad_frame_then_retry_resynchronizes(self):
        bad = bytearray(make_frame(msg_id=11))
        bad[14] ^= 0x01
        good = make_frame(msg_id=11)
        conn = FakeConnection([bytes(bad) + good])
        server.handle_client(conn, ("127.0.0.1", 12345))

        self.assertEqual(len(conn.sent), 24)
        self.assertEqual(conn.sent[5], 1)
        self.assertEqual(conn.sent[17], 0)
        self.assertEqual(len(server.HISTORY), 1)
        self.assertEqual(server.HISTORY[0]["msg_id"], 11)

    def test_legacy_api_and_health(self):
        self.store_frames([make_frame(msg_id=i) for i in range(1, 36)])
        base = self.start_http()
        cookie = {"Cookie": self.login()}

        status, latest = self.get_json(base + "/api/latest", cookie)
        self.assertEqual(status, 200)
        self.assertEqual(latest["latest"]["msg_id"], 35)
        self.assertEqual(len(latest["history"]), 30)
        self.assertEqual(latest["history"][0]["msg_id"], 6)

        status, history = self.get_json(base + "/api/history?limit=5", cookie)
        self.assertEqual(status, 200)
        self.assertEqual([row["msg_id"] for row in history["history"]], [31, 32, 33, 34, 35])

        with urllib.request.urlopen(base + "/health", timeout=2) as response:
            self.assertEqual(response.read(), b"ok")

    def test_two_devices_projection_and_device_apis(self):
        self.store_frames([
            make_frame(msg_id=1, device_id="DEVICE-A", doc=location_doc("DEVICE-A")),
            make_frame(msg_id=2, device_id="DEVICE-B", doc=status_doc("DEVICE-B")),
            make_frame(msg_id=3, device_id="DEVICE-A", doc=status_doc("DEVICE-A")),
            make_frame(msg_id=4, device_id="DEVICE-B", doc=location_doc("DEVICE-B")),
        ])

        self.assertEqual(set(server.DEVICES), {"DEVICE-A", "DEVICE-B"})
        self.assertEqual(server.DEVICES["DEVICE-A"]["latest_telemetry"]["msg_id"], 3)
        self.assertEqual(server.DEVICES["DEVICE-B"]["latest_telemetry"]["msg_id"], 2)
        self.assertEqual(server.DEVICES["DEVICE-A"]["latest_location"]["msg_id"], 1)
        self.assertEqual(server.LATEST["msg_id"], 4)
        response = server.build_devices_response()
        self.assertEqual(response["summary"], {
            "total": 2, "active": 2, "timed_out": 0, "with_location": 2,
        })
        self.assertEqual({row["dev"] for row in response["devices"]}, {"YB2511-1"})

        base = self.start_http()
        cookie = {"Cookie": self.login()}
        status, devices = self.get_json(base + "/api/devices", cookie)
        self.assertEqual(status, 200)
        self.assertEqual(devices["summary"]["total"], 2)
        status, detail = self.get_json(base + "/api/devices/DEVICE-A", cookie)
        self.assertEqual(status, 200)
        self.assertEqual(detail["records"]["latest_telemetry"]["msg_id"], 3)
        with self.assertRaises(urllib.error.HTTPError) as caught:
            urllib.request.urlopen(urllib.request.Request(
                base + "/api/devices/UNKNOWN", headers=cookie), timeout=2)
        self.assertEqual(caught.exception.code, 404)

    def test_identity_priority_fallback_and_unidentified(self):
        self.store_frames([
            make_frame(msg_id=1, device_id="HEADER-ID", doc=status_doc("PAYLOAD-OTHER")),
            make_frame(msg_id=2, device_id="", doc=status_doc("PAYLOAD-ID")),
            make_frame(msg_id=3, device_id="", doc=status_doc("")),
        ])
        self.assertEqual(set(server.DEVICES), {"HEADER-ID", "PAYLOAD-ID"})
        self.assertEqual(server.DEVICES["HEADER-ID"]["identity_source"], "header")
        self.assertEqual(server.DEVICES["PAYLOAD-ID"]["identity_source"], "payload")
        self.assertEqual(len(server.HISTORY), 3)

    def test_latest_valid_location_is_not_overwritten(self):
        self.store_frames([
            make_frame(msg_id=1, device_id="DEVICE-A", doc=location_doc("DEVICE-A")),
            make_frame(msg_id=2, device_id="DEVICE-A", doc=status_doc("DEVICE-A")),
            make_frame(msg_id=3, device_id="DEVICE-A", doc=location_doc("DEVICE-A", query_ok=0)),
            make_frame(msg_id=4, device_id="DEVICE-A", doc=location_doc("DEVICE-A", valid=0)),
        ])
        self.assertEqual(server.DEVICES["DEVICE-A"]["latest_location"]["msg_id"], 1)
        self.assertEqual(server.DEVICES["DEVICE-A"]["last_record"]["msg_id"], 4)

    def test_devices_persistence_and_legacy_migration(self):
        self.store_frames([
            make_frame(msg_id=1, device_id="DEVICE-A", doc=status_doc("DEVICE-A")),
            make_frame(msg_id=2, device_id="DEVICE-B", doc=location_doc("DEVICE-B")),
        ])
        self.assertTrue(Path(server.DEVICES_FILE).exists())

        server.LATEST = {}
        server.HISTORY = []
        server.DEVICES = {}
        server.load_state()
        self.assertEqual(set(server.DEVICES), {"DEVICE-A", "DEVICE-B"})
        self.assertEqual(server.DEVICES["DEVICE-A"]["latest_telemetry"]["msg_id"], 1)

        Path(server.DEVICES_FILE).unlink()
        server.LATEST = {}
        server.HISTORY = []
        server.DEVICES = {}
        server.load_state()
        self.assertEqual(set(server.DEVICES), {"DEVICE-A", "DEVICE-B"})
        self.assertTrue(Path(server.DEVICES_FILE).exists())

    def test_activity_threshold(self):
        self.store_frames([make_frame(msg_id=1, device_id="DEVICE-A")])
        received = server.HISTORY[0]["received_unix"]
        active = server.build_devices_response(now=received + 600)
        timed_out = server.build_devices_response(now=received + 601)
        self.assertEqual(active["devices"][0]["activity"], "active")
        self.assertEqual(timed_out["devices"][0]["activity"], "timed_out")
        self.assertEqual(timed_out["summary"]["timed_out"], 1)

    def test_history_filters_before_limit(self):
        self.store_frames([
            make_frame(msg_id=1, device_id="DEVICE-A", doc=location_doc("DEVICE-A")),
            make_frame(msg_id=2, device_id="DEVICE-B", doc=status_doc("DEVICE-B")),
            make_frame(msg_id=3, device_id="DEVICE-A", doc=status_doc("DEVICE-A")),
            make_frame(msg_id=4, device_id="DEVICE-B", doc=location_doc("DEVICE-B")),
            make_frame(msg_id=5, device_id="DEVICE-A", doc=location_doc("DEVICE-A")),
            make_frame(msg_id=6, device_id="DEVICE-A", payload=b"not-json"),
        ])
        base = self.start_http()
        cookie = {"Cookie": self.login()}
        _, result = self.get_json(
            base + "/api/history?device_id=DEVICE-A&kind=telemetry&limit=1", cookie)
        self.assertEqual([row["msg_id"] for row in result["history"]], [3])
        _, result = self.get_json(
            base + "/api/history?device_id=DEVICE-A&kind=other", cookie)
        self.assertEqual([row["msg_id"] for row in result["history"]], [6])
        with self.assertRaises(urllib.error.HTTPError) as caught:
            urllib.request.urlopen(urllib.request.Request(
                base + "/api/history?kind=invalid", headers=cookie), timeout=2)
        self.assertEqual(caught.exception.code, 400)

    def test_static_whitelist_and_private_files(self):
        base = self.start_http()
        cookie = {"Cookie": self.login()}
        with urllib.request.urlopen(urllib.request.Request(
                base + "/", headers=cookie), timeout=2) as response:
            self.assertEqual(response.status, 200)
            self.assertIn("text/html", response.headers["Content-Type"])
        with urllib.request.urlopen(base + "/assets/origtech-logo.png", timeout=2) as response:
            self.assertEqual(response.headers["Content-Type"], "image/png")
            self.assertEqual(response.read(), b"test-png")

        for path in (
            "/yb4g_web_server.py", "/yb4g_latest.json", "/yb4g_history.jsonl",
            "/yb4g_devices.json", "/%2e%2e/yb4g_web_server.py", "/assets/",
        ):
            with self.subTest(path=path):
                with self.assertRaises(urllib.error.HTTPError) as caught:
                    urllib.request.urlopen(urllib.request.Request(
                        base + path, headers=cookie), timeout=2)
                self.assertEqual(caught.exception.code, 404)

    def test_login_gate_public_paths_and_login_page(self):
        self.start_http()

        status, headers, _ = self.request_raw("GET", "/")
        self.assertEqual(status, 302)
        self.assertEqual(headers["location"], "/login")

        status, headers, _ = self.request_raw("GET", "/app.js")
        self.assertEqual(status, 302)
        self.assertEqual(headers["location"], "/login")

        status, _, body = self.request_raw("GET", "/api/devices")
        self.assertEqual(status, 401)
        self.assertEqual(json.loads(body.decode("utf-8")), {
            "ok": False, "error": "unauthorized",
        })

        status, _, body = self.request_raw("GET", "/login")
        self.assertEqual(status, 200)
        self.assertIn(b'action="/login"', body)

        status, _, body = self.request_raw("GET", "/health")
        self.assertEqual(status, 200)
        self.assertEqual(body, b"ok")

    def test_login_cookie_attributes_and_logout(self):
        base = self.start_http()
        form_headers = {"Content-Type": "application/x-www-form-urlencoded"}

        wrong = urllib.parse.urlencode(
            {"username": "tester", "password": "wrong"}).encode("utf-8")
        status, headers, _ = self.request_raw(
            "POST", "/login", wrong, form_headers)
        self.assertEqual(status, 303)
        self.assertEqual(headers["location"], "/login?error=1")
        self.assertNotIn("set-cookie", headers)

        good = urllib.parse.urlencode(
            {"username": "tester", "password": "test-pass"}).encode("utf-8")
        status, headers, _ = self.request_raw(
            "POST", "/login", good, form_headers)
        self.assertEqual(status, 303)
        self.assertEqual(headers["location"], "/")
        set_cookie = headers["set-cookie"]
        self.assertIn("HttpOnly", set_cookie)
        self.assertIn("SameSite=Lax", set_cookie)
        self.assertIn("Max-Age={}".format(server.SESSION_TTL_SEC), set_cookie)

        cookie = {"Cookie": set_cookie.split(";", 1)[0]}
        status, _, _ = self.request_raw("GET", "/", headers=cookie)
        self.assertEqual(status, 200)
        status, headers, _ = self.request_raw("GET", "/login", headers=cookie)
        self.assertEqual(status, 303)
        self.assertEqual(headers["location"], "/")
        status, doc = self.get_json(base + "/api/devices", cookie)
        self.assertEqual(status, 200)

        status, headers, _ = self.request_raw("POST", "/logout", b"", cookie)
        self.assertEqual(status, 303)
        self.assertEqual(headers["location"], "/login?logged_out=1")
        self.assertIn("Max-Age=0", headers["set-cookie"])

        with self.assertRaises(urllib.error.HTTPError) as caught:
            urllib.request.urlopen(urllib.request.Request(
                base + "/api/devices", headers=cookie), timeout=2)
        self.assertEqual(caught.exception.code, 401)

    def test_session_expiry(self):
        self.start_http()
        cookie = self.login()
        token = cookie.split("=", 1)[1]
        with server.SESSIONS_LOCK:
            server.SESSIONS[token] = time.time() - 1

        status, _, _ = self.request_raw(
            "GET", "/api/devices", headers={"Cookie": cookie})
        self.assertEqual(status, 401)

    def test_auth_not_configured_keeps_tcp(self):
        server.WEB_USER = ""
        server.WEB_PASSWORD = ""
        self.start_http()

        status, _, body = self.request_raw("GET", "/")
        self.assertEqual(status, 503)
        self.assertIn("YB4G_WEB_USER", body.decode("utf-8"))

        status, _, body = self.request_raw("GET", "/api/devices")
        self.assertEqual(status, 503)
        self.assertEqual(
            json.loads(body.decode("utf-8"))["error"], "auth not configured")

        status, _, body = self.request_raw("GET", "/health")
        self.assertEqual(status, 200)
        self.assertEqual(body, b"ok")

        self.store_frames([make_frame(msg_id=77)])
        self.assertEqual(server.LATEST["msg_id"], 77)
        self.assertEqual(server.HISTORY[0]["msg_id"], 77)


if __name__ == "__main__":
    unittest.main(verbosity=2)
