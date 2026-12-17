"""Automated tests for TKADD V2.3 Cloud readiness: config, Turso HTTP v2, PIN sessions, HTTP server."""

from __future__ import annotations

import base64
import http.client
import json
import math
import os
import socket
import sqlite3
import sys
import tempfile
import threading
import time
import unittest
from http import HTTPStatus
from http.server import BaseHTTPRequestHandler, HTTPServer
from pathlib import Path
from types import SimpleNamespace
from typing import Any, Dict, List, Optional
from unittest import mock

SERVER_DIR = Path(__file__).resolve().parent.parent
if str(SERVER_DIR) not in sys.path:
    sys.path.insert(0, str(SERVER_DIR))

from config import DEFAULT_EMQX_CA_PATH, ServerConfig, parse_config
from dashboard import DashboardHTTPServer, PinSessionManager
from storage import (
    TKADDStorage,
    _turso_decode_cell,
    _turso_encode_arg,
    normalize_turso_pipeline_url,
)
from subscriber import TKADDSubscriber


def _mock_hrana_encode_value(val: Any) -> Dict[str, Any]:
    if val is None:
        return {"type": "null"}
    if isinstance(val, int) and not isinstance(val, bool):
        return {"type": "integer", "value": str(val)}
    if isinstance(val, float):
        return {"type": "float", "value": val}
    if isinstance(val, (bytes, bytearray)):
        return {"type": "blob", "base64": base64.b64encode(bytes(val)).decode("ascii")}
    return {"type": "text", "value": str(val)}


def _mock_hrana_decode_arg(arg: Dict[str, Any]) -> Any:
    """Strictly validate Hrana v2 wire format so encoder bugs fail immediately in tests."""
    if not isinstance(arg, dict) or "type" not in arg:
        raise ValueError(f"Malformed Hrana arg: {arg!r}")
    t = arg["type"]
    if t == "null":
        if "value" in arg and arg["value"] is not None:
            raise ValueError(f"Null arg must not have non-null value: {arg!r}")
        return None
    if t == "integer":
        if not isinstance(arg.get("value"), str):
            raise ValueError(f"Hrana v2 integer value must be a JSON string: {arg!r}")
        return int(arg["value"])
    if t == "float":
        if not isinstance(arg.get("value"), (int, float)) or isinstance(arg.get("value"), bool):
            raise ValueError(f"Hrana v2 float value must be a JSON number: {arg!r}")
        return float(arg["value"])
    if t == "text":
        if not isinstance(arg.get("value"), str):
            raise ValueError(f"Hrana v2 text value must be a JSON string: {arg!r}")
        return arg["value"]
    if t == "blob":
        if not isinstance(arg.get("base64"), str):
            raise ValueError(f"Hrana v2 blob must carry base64 string: {arg!r}")
        return base64.b64decode(arg["base64"])
    raise ValueError(f"Unknown Hrana arg type: {t!r}")


class MockTursoServer:
    """Local HTTP server implementing Turso/libSQL Hrana v2 /v2/pipeline over in-memory SQLite."""

    def __init__(self, expected_token: str = "secret-turso-jwt-token") -> None:
        self.expected_token = expected_token
        # isolation_level=None puts sqlite3 in autocommit mode so explicit BEGIN/COMMIT/ROLLBACK work natively
        self.conn = sqlite3.connect(":memory:", check_same_thread=False, isolation_level=None)
        self.lock = threading.Lock()
        self.request_count = 0
        self.fail_next_http_code: Optional[int] = None
        self.return_malformed_json_once = False

        parent = self

        def _eval_batch_cond(
            cond: Optional[Dict[str, Any]],
            step_results: List[Optional[Dict[str, Any]]],
            step_errors: List[Optional[Dict[str, Any]]],
        ) -> bool:
            if cond is None:
                return True
            ctype = cond.get("type")
            if ctype == "ok":
                s = int(cond["step"])
                return s < len(step_results) and step_results[s] is not None
            if ctype == "error":
                s = int(cond["step"])
                return s < len(step_errors) and step_errors[s] is not None
            if ctype == "not":
                return not _eval_batch_cond(cond.get("cond"), step_results, step_errors)
            if ctype == "and":
                return all(_eval_batch_cond(c, step_results, step_errors) for c in cond.get("conds", []))
            if ctype == "or":
                return any(_eval_batch_cond(c, step_results, step_errors) for c in cond.get("conds", []))
            if ctype == "is_autocommit":
                return not parent.conn.in_transaction
            raise ValueError(f"Unsupported BatchCond type: {ctype!r}")

        def _exec_stmt(cur: sqlite3.Cursor, stmt: Dict[str, Any]) -> Dict[str, Any]:
            args = [_mock_hrana_decode_arg(a) for a in stmt.get("args", [])]
            cur.execute(stmt["sql"], args)
            want_rows = stmt.get("want_rows", True)
            if cur.description is not None and want_rows:
                cols = [{"name": d[0], "decltype": None} for d in cur.description]
                rows = [
                    [_mock_hrana_encode_value(cell) for cell in r]
                    for r in cur.fetchall()
                ]
            else:
                cols = []
                rows = []
            return {
                "cols": cols,
                "rows": rows,
                "affected_row_count": max(0, cur.rowcount),
            }

        class Handler(BaseHTTPRequestHandler):
            def log_message(self, format: str, *args: Any) -> None:
                return

            def do_POST(self) -> None:
                parent.request_count += 1
                if self.path != "/v2/pipeline":
                    self.send_response(404)
                    self.end_headers()
                    return

                auth = self.headers.get("Authorization", "")
                if auth != f"Bearer {parent.expected_token}":
                    raw = b'{"error":"Unauthorized"}'
                    self.send_response(401)
                    self.send_header("Content-Type", "application/json")
                    self.send_header("Content-Length", str(len(raw)))
                    self.end_headers()
                    self.wfile.write(raw)
                    return

                if parent.fail_next_http_code is not None:
                    code = parent.fail_next_http_code
                    parent.fail_next_http_code = None
                    raw = b'{"error":"Transient backend failure"}'
                    self.send_response(code)
                    self.send_header("Content-Type", "application/json")
                    self.send_header("Content-Length", str(len(raw)))
                    self.end_headers()
                    self.wfile.write(raw)
                    return

                if parent.return_malformed_json_once:
                    parent.return_malformed_json_once = False
                    raw = b"<html>502 truncated proxy body"
                    self.send_response(200)
                    self.send_header("Content-Type", "text/html")
                    self.send_header("Content-Length", str(len(raw)))
                    self.end_headers()
                    self.wfile.write(raw)
                    return

                length = int(self.headers.get("Content-Length", "0"))
                body = json.loads(self.rfile.read(length).decode("utf-8"))
                if "baton" not in body:
                    raw = b'{"error":"Expected explicit baton field in Hrana v2 pipeline"}'
                    self.send_response(400)
                    self.send_header("Content-Type", "application/json")
                    self.send_header("Content-Length", str(len(raw)))
                    self.end_headers()
                    self.wfile.write(raw)
                    return
                reqs = body.get("requests", [])
                if not reqs or reqs[-1].get("type") != "close":
                    raw = b'{"error":"Expected close request at end of pipeline"}'
                    self.send_response(400)
                    self.send_header("Content-Type", "application/json")
                    self.send_header("Content-Length", str(len(raw)))
                    self.end_headers()
                    self.wfile.write(raw)
                    return

                results: List[Dict[str, Any]] = []
                with parent.lock:
                    cur = parent.conn.cursor()
                    for req in reqs:
                        rtype = req.get("type")
                        if rtype == "close":
                            if parent.conn.in_transaction:
                                cur.execute("ROLLBACK")
                            results.append({"type": "ok", "response": {"type": "close"}})
                            continue
                        if rtype == "execute":
                            try:
                                res_obj = _exec_stmt(cur, req["stmt"])
                                results.append(
                                    {
                                        "type": "ok",
                                        "response": {
                                            "type": "execute",
                                            "result": res_obj,
                                        },
                                    }
                                )
                            except ValueError as exc:
                                raw = json.dumps({"error": str(exc)}).encode("utf-8")
                                self.send_response(400)
                                self.send_header("Content-Type", "application/json")
                                self.send_header("Content-Length", str(len(raw)))
                                self.end_headers()
                                self.wfile.write(raw)
                                return
                            except sqlite3.Error as exc:
                                results.append(
                                    {"type": "error", "error": {"message": str(exc), "code": "SQLITE"}}
                                )
                            continue
                        if rtype == "batch":
                            steps = req.get("batch", {}).get("steps", [])
                            step_results: List[Optional[Dict[str, Any]]] = []
                            step_errors: List[Optional[Dict[str, Any]]] = []
                            for step in steps:
                                cond = step.get("condition")
                                if not _eval_batch_cond(cond, step_results, step_errors):
                                    step_results.append(None)
                                    step_errors.append(None)
                                    continue
                                try:
                                    res_obj = _exec_stmt(cur, step["stmt"])
                                    step_results.append(res_obj)
                                    step_errors.append(None)
                                except ValueError as exc:
                                    raw = json.dumps({"error": str(exc)}).encode("utf-8")
                                    self.send_response(400)
                                    self.send_header("Content-Type", "application/json")
                                    self.send_header("Content-Length", str(len(raw)))
                                    self.end_headers()
                                    self.wfile.write(raw)
                                    return
                                except sqlite3.Error as exc:
                                    step_results.append(None)
                                    step_errors.append({"message": str(exc), "code": "SQLITE"})
                            results.append(
                                {
                                    "type": "ok",
                                    "response": {
                                        "type": "batch",
                                        "result": {
                                            "step_results": step_results,
                                            "step_errors": step_errors,
                                        },
                                    },
                                }
                            )
                            continue
                        results.append(
                            {"type": "error", "error": {"message": f"Unsupported req {rtype}"}}
                        )

                raw = json.dumps({"baton": None, "base_url": None, "results": results}).encode("utf-8")
                self.send_response(200)
                self.send_header("Content-Type", "application/json")
                self.send_header("Content-Length", str(len(raw)))
                self.end_headers()
                self.wfile.write(raw)

        self.httpd = HTTPServer(("127.0.0.1", 0), Handler)
        self.port = self.httpd.server_address[1]
        self.url = f"http://127.0.0.1:{self.port}"
        self.thread = threading.Thread(target=self.httpd.serve_forever, daemon=True)
        self.thread.start()

    def close(self) -> None:
        self.httpd.shutdown()
        self.httpd.server_close()
        self.conn.close()


class DummySubscriber:
    def __init__(self, connected: bool = True) -> None:
        self.connected = connected
        self.last_error: Optional[str] = None
        self.sent_commands: List[Dict[str, Any]] = []

    def send_command(
        self, device_id: str, cmd_fields: Dict[str, Any], wait_ack_s: float = 5.0
    ) -> Dict[str, Any]:
        self.sent_commands.append({"device_id": device_id, "fields": cmd_fields})
        return {
            "ok": True,
            "acked": True,
            "cmd_id": "test-cmd-1",
            "sent": cmd_fields,
            "ack": {"ok": True, "msg": "Applied", "crop": cmd_fields.get("crop", "melon"), "interval_ms": 2000},
            "rtt_ms": 42.5,
        }


class TestConfig(unittest.TestCase):
    def test_render_port_precedence_and_cli_override(self) -> None:
        env = {"PORT": "10000", "TKADD_HTTP_PORT": "8080"}
        with mock.patch.dict(os.environ, env, clear=True):
            cfg = parse_config([])
            self.assertEqual(cfg.http_port, 10000)

            cfg_cli = parse_config(["--http-port", "9091"])
            self.assertEqual(cfg_cli.http_port, 9091)

    def test_empty_port_falls_back_to_tkadd_http_port(self) -> None:
        env = {"PORT": "", "TKADD_HTTP_PORT": "8088"}
        with mock.patch.dict(os.environ, env, clear=True):
            cfg = parse_config([])
            self.assertEqual(cfg.http_port, 8088)

    def test_cloud_mode_works_on_render_without_env_file(self) -> None:
        env = {
            "PORT": "10000",
            "TKADD_MQTT_HOST": "example.emqxsl.com",
            "TKADD_MQTT_USERNAME": "tkadd-dashboard",
            "TKADD_MQTT_PASSWORD": "dummy-password",
            "TURSO_DATABASE_URL": "libsql://example.turso.io",
            "TURSO_AUTH_TOKEN": "dummy-jwt",
            "TKADD_DASHBOARD_PIN": "246810",
            "TKADD_SESSION_TTL_MIN": "0",
        }
        with mock.patch.dict(os.environ, env, clear=True), mock.patch(
            "config.DEFAULT_CLOUD_ENV_PATH", Path("/nonexistent/.env.cloud")
        ):
            cfg = parse_config(["--cloud"])
            self.assertEqual(cfg.mqtt_host, "example.emqxsl.com")
            self.assertEqual(cfg.mqtt_port, 8883)
            self.assertTrue(cfg.mqtt_tls)
            self.assertEqual(cfg.mqtt_ca_cert, str(DEFAULT_EMQX_CA_PATH))
            self.assertEqual(cfg.http_port, 10000)
            self.assertEqual(cfg.turso_url, "libsql://example.turso.io")
            self.assertEqual(cfg.turso_auth_token, "dummy-jwt")
            self.assertEqual(cfg.dashboard_pin, "246810")
            self.assertEqual(cfg.session_ttl_min, 1)  # clamped >= 1

    def test_cloud_mode_raises_helpful_error_when_neither_file_nor_env(self) -> None:
        with mock.patch.dict(os.environ, {}, clear=True), mock.patch(
            "config.DEFAULT_CLOUD_ENV_PATH", Path("/nonexistent/.env.cloud")
        ):
            with self.assertRaises(FileNotFoundError):
                parse_config(["--cloud"])


class TestTursoWireAndStorage(unittest.TestCase):
    def test_normalize_turso_urls(self) -> None:
        self.assertEqual(
            normalize_turso_pipeline_url("libsql://my-db.aws-ap-southeast-1.turso.io"),
            (
                "https://my-db.aws-ap-southeast-1.turso.io/v2/pipeline",
                "libsql://my-db.aws-ap-southeast-1.turso.io",
            ),
        )
        self.assertEqual(
            normalize_turso_pipeline_url("https://my-db.turso.io/"),
            ("https://my-db.turso.io/v2/pipeline", "libsql://my-db.turso.io"),
        )
        self.assertEqual(
            normalize_turso_pipeline_url("https://my-db.turso.io/v2/pipeline"),
            ("https://my-db.turso.io/v2/pipeline", "libsql://my-db.turso.io"),
        )
        self.assertEqual(
            normalize_turso_pipeline_url("ws://127.0.0.1:8081"),
            ("http://127.0.0.1:8081/v2/pipeline", "libsql://127.0.0.1:8081"),
        )
        with self.assertRaises(ValueError):
            normalize_turso_pipeline_url("")
        with self.assertRaises(ValueError):
            normalize_turso_pipeline_url("ftp://bad-scheme.example.com")

    def test_hrana_v2_arg_encoding_and_decoding(self) -> None:
        self.assertEqual(_turso_encode_arg(None), {"type": "null"})
        self.assertEqual(_turso_encode_arg(True), {"type": "integer", "value": "1"})
        self.assertEqual(_turso_encode_arg(False), {"type": "integer", "value": "0"})
        self.assertEqual(_turso_encode_arg(42), {"type": "integer", "value": "42"})
        # Critical Hrana v2 detail: floats MUST be JSON numbers, not strings
        enc_f = _turso_encode_arg(27.5)
        self.assertEqual(enc_f["type"], "float")
        self.assertIsInstance(enc_f["value"], float)
        self.assertEqual(enc_f["value"], 27.5)
        # NaN/Inf sanitized to null
        self.assertEqual(_turso_encode_arg(math.nan), {"type": "null"})
        self.assertEqual(_turso_encode_arg(math.inf), {"type": "null"})
        # Blob uses base64 key
        enc_b = _turso_encode_arg(b"abc")
        self.assertEqual(enc_b, {"type": "blob", "base64": "YWJj"})
        self.assertEqual(_turso_decode_cell(enc_b), b"abc")
        self.assertEqual(_turso_decode_cell({"type": "integer", "value": "99"}), 99)
        self.assertEqual(_turso_decode_cell({"type": "float", "value": 3.14}), 3.14)
        self.assertIsNone(_turso_decode_cell({"type": "null"}))

    def _run_storage_contract(self, storage: TKADDStorage, expected_backend: str) -> None:
        self.assertEqual(storage.backend_name, expected_backend)
        now = time.time()

        # First telemetry sample -> delta_s is None
        m1 = storage.insert_telemetry(
            "tkadd-node1",
            {
                "mode": "DEMO",
                "seq": 1,
                "t_s": 10,
                "t": 28.5,
                "rh": 72.0,
                "p": 1011.2,
                "dew": 23.0,
                "ah": 20.1,
                "alt": 12.4,
                "trend": "STEADY",
                "rssi": -58,
                "vbat_mv": 4120,
                "soc": 95,
                "bat_valid": 1,
                "crop": "melon",
                "interval_ms": 2000,
            },
            received_ts=now - 10.0,
        )
        self.assertIsNone(m1["delta_s"])
        self.assertIsNotNone(m1["vpd_kpa"])

        # Second telemetry sample -> delta_s == 2.5
        m2 = storage.insert_telemetry(
            "tkadd-node1",
            {
                "mode": "DEMO",
                "seq": 2,
                "t_s": 12,
                "t": 28.7,
                "rh": 71.5,
                "p": 1011.3,
                "dew": 23.1,
                "ah": 20.0,
                "alt": 12.1,
                "trend": "STEADY",
                "rssi": -59,
                "crop": "melon",
                "interval_ms": 2000,
            },
            received_ts=now - 7.5,
        )
        self.assertEqual(m2["delta_s"], 2.5)

        # Online status then LWT offline (preserves crop/interval/ip)
        storage.upsert_status(
            "tkadd-node1",
            {
                "online": True,
                "mode": "DEMO",
                "crop": "strawberry",
                "interval_ms": 5000,
                "ip": "192.168.1.50",
                "rssi": -61,
            },
            updated_ts=now - 5.0,
        )
        storage.upsert_status("tkadd-node1", {"online": False}, updated_ts=now - 4.0)

        # Command sent + ACK + authoritative crop sync + timeout
        storage.record_cmd_sent("cmd-1", "tkadd-node1", {"crop": "vanilla"}, sent_ts=now - 3.0)
        rtt = storage.record_cmd_ack(
            "tkadd-node1",
            {"cmd_id": "cmd-1", "ok": True, "msg": "OK", "crop": "vanilla", "interval_ms": 10000},
            ack_ts=now - 2.85,
        )
        self.assertAlmostEqual(rtt or 0.0, 150.0, delta=1.0)

        storage.record_cmd_sent("cmd-2", "tkadd-node1", {"ping": True}, sent_ts=now - 2.0)
        storage.mark_cmd_timeout("cmd-2")

        # Overview
        ov = storage.get_overview("tkadd-node1", "tkadd-node1")
        self.assertEqual(ov["db_backend"], expected_backend)
        self.assertEqual(ov["total_samples"], 2)
        self.assertEqual(ov["samples_last_1h"], 2)
        self.assertEqual(ov["avg_delta_s"], 2.5)
        self.assertEqual(ov["status"]["crop"], "vanilla")
        self.assertEqual(ov["status"]["interval_ms"], 10000)
        self.assertEqual(ov["status"]["ip"], "192.168.1.50")
        self.assertEqual(ov["latest"]["seq"], 2)
        if expected_backend == "sqlite":
            self.assertGreater(ov["db_size_bytes"], 0)
        else:
            self.assertIsNone(ov["db_size_bytes"])

        # History & Commands & CSV
        pts = storage.get_history("tkadd-node1", minutes=15, limit=100)
        self.assertEqual(len(pts), 2)
        self.assertEqual([p["seq"] for p in pts], [1, 2])

        cmds = storage.get_commands("tkadd-node1", limit=10)
        self.assertEqual(len(cmds), 2)
        statuses = {c["cmd_id"]: c["status"] for c in cmds}
        self.assertEqual(statuses["cmd-1"], "ACK_OK")
        self.assertEqual(statuses["cmd-2"], "TIMEOUT")

        csv_text = storage.export_csv_text("tkadd-node1", minutes=60)
        lines = [ln for ln in csv_text.strip().splitlines() if ln]
        self.assertEqual(len(lines), 3)  # header + 2 rows
        self.assertIn("received_at,device_id", lines[0])

    def test_local_sqlite_backend(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            storage = TKADDStorage(Path(td) / "test.db")
            try:
                self._run_storage_contract(storage, "sqlite")
            finally:
                storage.close()

    def test_turso_http_backend_full_contract_and_pipelining(self) -> None:
        mock_turso = MockTursoServer(expected_token="top-secret-token-xyz")
        with tempfile.TemporaryDirectory() as td:
            try:
                storage = TKADDStorage(
                    Path(td) / "unused.db",
                    turso_url=mock_turso.url,
                    turso_auth_token="top-secret-token-xyz",
                )
                # Schema init should take 1 pipelined HTTP request
                self.assertEqual(mock_turso.request_count, 1)

                self._run_storage_contract(storage, "turso")

                # Verify single-round-trip pipelining for get_overview and insert_telemetry
                before = mock_turso.request_count
                storage.get_overview("tkadd-node1", "tkadd-node1")
                self.assertEqual(mock_turso.request_count - before, 1)

                before = mock_turso.request_count
                storage.insert_telemetry("tkadd-node1", {"seq": 3, "t": 29.0, "rh": 70.0})
                self.assertEqual(mock_turso.request_count - before, 1)

                # Verify transient HTTP 503 retry on read succeeds transparently
                mock_turso.fail_next_http_code = 503
                ov = storage.get_overview("tkadd-node1", "tkadd-node1")
                self.assertEqual(ov["total_samples"], 3)

                # Verify Hrana SQL error entry raises RuntimeError cleanly
                with self.assertRaises(RuntimeError) as sql_ctx:
                    storage._backend.execute_batch([("SELECT * FROM no_such_table", ())], write=False)
                self.assertIn("Turso SQL error", str(sql_ctx.exception))

                # Verify get_history downsampling & minutes=0 mode over Turso
                base_ts = time.time()
                for idx in range(15):
                    storage.insert_telemetry(
                        "tkadd-node2",
                        {"seq": idx + 1, "t": 25.0 + idx * 0.1, "rh": 65.0},
                        received_ts=base_ts - (15 - idx),
                    )
                downsampled = storage.get_history("tkadd-node2", minutes=15, limit=10)
                self.assertEqual(len(downsampled), 10)
                self.assertEqual(downsampled[0]["seq"], 1)
                self.assertEqual(downsampled[-1]["seq"], 15)

                all_pts = storage.get_history("tkadd-node2", minutes=0, limit=10)
                self.assertEqual(len(all_pts), 10)
                self.assertEqual(all_pts[-1]["seq"], 15)

                storage.close()
            finally:
                mock_turso.close()

    def test_turso_missing_token_falls_back_to_local_sqlite(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            storage = TKADDStorage(
                Path(td) / "fallback.db",
                turso_url="libsql://example.turso.io",
                turso_auth_token="",
            )
            try:
                self.assertEqual(storage.backend_name, "sqlite")
            finally:
                storage.close()

    def test_turso_bad_token_raises_without_leaking_secret(self) -> None:
        mock_turso = MockTursoServer(expected_token="correct-token")
        with tempfile.TemporaryDirectory() as td:
            try:
                with self.assertRaises(RuntimeError) as ctx:
                    TKADDStorage(
                        Path(td) / "unused.db",
                        turso_url=mock_turso.url,
                        turso_auth_token="super-secret-wrong-token",
                    )
                err_text = str(ctx.exception)
                self.assertIn("401", err_text)
                self.assertNotIn("super-secret-wrong-token", err_text)
            finally:
                mock_turso.close()

    def test_sqlite_and_turso_atomic_rollback_on_batch_error(self) -> None:
        # 1. Local SQLite rollback
        with tempfile.TemporaryDirectory() as td:
            st = TKADDStorage(Path(td) / "atomic.db")
            try:
                with self.assertRaises(sqlite3.Error):
                    st._backend.execute_batch(
                        [
                            (
                                "INSERT INTO cmd_log (cmd_id, device_id, sent_at, sent_ts, payload_json, status) "
                                "VALUES (?, ?, ?, ?, ?, ?)",
                                ("partial-sqlite", "n1", "now", 1.0, "{}", "PENDING"),
                            ),
                            ("INSERT INTO nonexistent_table VALUES (1)", ()),
                        ],
                        write=True,
                    )
                self.assertFalse(st._backend._conn.in_transaction)  # type: ignore[union-attr]
                rows = st._backend.execute_batch(
                    [("SELECT cmd_id FROM cmd_log WHERE cmd_id = ?", ("partial-sqlite",))],
                    write=False,
                )[0]
                self.assertEqual(rows, [])
            finally:
                st.close()

        # 2. Turso Hrana v2 conditional batch rollback
        mock_turso = MockTursoServer(expected_token="atomic-tok")
        with tempfile.TemporaryDirectory() as td:
            try:
                st = TKADDStorage(
                    Path(td) / "unused.db",
                    turso_url=mock_turso.url,
                    turso_auth_token="atomic-tok",
                )
                with self.assertRaises(RuntimeError) as ctx:
                    st._backend.execute_batch(
                        [
                            (
                                "INSERT INTO cmd_log (cmd_id, device_id, sent_at, sent_ts, payload_json, status) "
                                "VALUES (?, ?, ?, ?, ?, ?)",
                                ("partial-turso", "n1", "now", 1.0, "{}", "PENDING"),
                            ),
                            ("INSERT INTO nonexistent_table VALUES (1)", ()),
                        ],
                        write=True,
                    )
                self.assertIn("Turso SQL error", str(ctx.exception))
                self.assertFalse(mock_turso.conn.in_transaction)
                rows = st._backend.execute_batch(
                    [("SELECT cmd_id FROM cmd_log WHERE cmd_id = ?", ("partial-turso",))],
                    write=False,
                )[0]
                self.assertEqual(rows, [])
                st.close()
            finally:
                mock_turso.close()

    def test_turso_malformed_json_response_retries_read_and_fails_cleanly(self) -> None:
        mock_turso = MockTursoServer(expected_token="json-tok")
        with tempfile.TemporaryDirectory() as td:
            try:
                st = TKADDStorage(
                    Path(td) / "unused.db",
                    turso_url=mock_turso.url,
                    turso_auth_token="json-tok",
                )
                st.insert_telemetry("tkadd-node1", {"seq": 1, "t": 26.0, "rh": 70.0})
                mock_turso.return_malformed_json_once = True
                ov = st.get_overview("tkadd-node1", "tkadd-node1")
                self.assertEqual(ov["total_samples"], 1)

                mock_turso.return_malformed_json_once = True
                with self.assertRaises(RuntimeError):
                    st.insert_telemetry("tkadd-node1", {"seq": 2, "t": 26.1, "rh": 70.0})
                st.close()
            finally:
                mock_turso.close()

    def test_query_plans_avoid_full_scans_and_temp_btrees(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            db_path = Path(td) / "plan.db"
            st = TKADDStorage(db_path)
            try:
                for i in range(50):
                    st.insert_telemetry(
                        "tkadd-node1",
                        {"seq": i + 1, "t": 27.0, "rh": 70.0},
                        received_ts=1700000000.0 + i * 2.0,
                    )
                conn = sqlite3.connect(db_path)
                try:
                    no_temp_btree_queries = [
                        (
                            "SELECT MAX(0.0, ROUND(? - received_ts, 2)) FROM telemetry WHERE device_id = ? ORDER BY id DESC LIMIT 1",
                            (1700000200.0, "tkadd-node1"),
                        ),
                        (
                            "SELECT * FROM telemetry WHERE device_id = ? ORDER BY id DESC LIMIT 1",
                            ("tkadd-node1",),
                        ),
                        (
                            "SELECT total_samples AS c FROM device_stats WHERE device_id = ?",
                            ("tkadd-node1",),
                        ),
                        (
                            "SELECT delta_s FROM telemetry WHERE device_id = ? AND delta_s IS NOT NULL ORDER BY id DESC LIMIT 5",
                            ("tkadd-node1",),
                        ),
                        (
                            "SELECT received_at FROM telemetry WHERE device_id = ? AND received_ts >= ? ORDER BY received_ts ASC",
                            ("tkadd-node1", 1700000000.0),
                        ),
                        (
                            "SELECT id, received_at FROM telemetry WHERE device_id = ? ORDER BY id DESC LIMIT ?",
                            ("tkadd-node1", 20),
                        ),
                    ]
                    for sql, params in no_temp_btree_queries:
                        plan_text = " | ".join(
                            str(r[3]) for r in conn.execute("EXPLAIN QUERY PLAN " + sql, params)
                        )
                        self.assertNotIn("TEMP B-TREE", plan_text, f"Unexpected TEMP B-TREE for: {sql} -> {plan_text}")
                        self.assertNotIn("SCAN telemetry", plan_text, f"Unexpected full table scan for: {sql} -> {plan_text}")

                    # Loose index scan for distinct devices must use SEARCH telemetry, never full SCAN telemetry
                    dev_plan = " | ".join(
                        str(r[3]) for r in conn.execute("EXPLAIN QUERY PLAN " + st._DISTINCT_DEVICES_SQL)
                    )
                    self.assertNotIn("SCAN telemetry", dev_plan, f"Unexpected full scan: {dev_plan}")
                finally:
                    conn.close()
            finally:
                st.close()

    def test_existing_v22_db_backfills_device_stats_on_upgrade(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            db_path = Path(td) / "legacy_v22.db"
            conn = sqlite3.connect(db_path)
            conn.executescript(
                """
                CREATE TABLE telemetry (
                    id INTEGER PRIMARY KEY AUTOINCREMENT,
                    received_at TEXT NOT NULL,
                    received_ts REAL NOT NULL,
                    device_id TEXT NOT NULL,
                    mode TEXT, seq INTEGER, t_s INTEGER, delta_s REAL,
                    temp_c REAL, rh REAL, press_hpa REAL, dew_c REAL, ah_gm3 REAL,
                    alt_m REAL, vpd_kpa REAL, trend TEXT, ev INTEGER DEFAULT 0,
                    err INTEGER DEFAULT 0, rssi INTEGER, vbat_mv INTEGER, soc INTEGER,
                    bat_valid INTEGER DEFAULT 0, crop TEXT, interval_ms INTEGER
                );
                INSERT INTO telemetry (received_at, received_ts, device_id, seq, temp_c, rh)
                VALUES ('2026-01-01T00:00:00Z', 1700000000.0, 'legacy-node', 1, 25.0, 60.0),
                       ('2026-01-01T00:00:02Z', 1700000002.0, 'legacy-node', 2, 25.1, 60.2);
                """
            )
            conn.commit()
            conn.close()

            st = TKADDStorage(db_path)
            try:
                ov = st.get_overview("legacy-node", "tkadd-node1")
                self.assertEqual(ov["total_samples"], 2)
                self.assertIn("legacy-node", ov["devices"])
                st.insert_telemetry("legacy-node", {"seq": 3, "t": 25.2, "rh": 60.5}, received_ts=1700000004.0)
                ov2 = st.get_overview("legacy-node", "tkadd-node1")
                self.assertEqual(ov2["total_samples"], 3)
            finally:
                st.close()

    def test_null_telemetry_backward_clock_and_bad_cmd_interval(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            db_path = Path(td) / "nulls.db"
            st = TKADDStorage(db_path)
            sub = TKADDSubscriber(ServerConfig(db_path=db_path), st)
            sub.connected = True
            try:
                # Null fields must not crash storage or subscriber _on_message
                m1 = st.insert_telemetry(
                    "tkadd-node1",
                    {"seq": 1, "t": None, "rh": None, "p": None, "ev": None, "err": None, "bat_valid": None},
                    received_ts=1000.0,
                )
                self.assertIsNone(m1["delta_s"])
                self.assertIsNone(m1["vpd_kpa"])

                # Backward clock jump clamps delta_s to 0.0 instead of negative
                m2 = st.insert_telemetry(
                    "tkadd-node1",
                    {"seq": 2, "t": 26.0, "rh": 65.0},
                    received_ts=995.0,
                )
                self.assertEqual(m2["delta_s"], 0.0)

                # Subscriber _on_message with null t/rh/p must not raise
                msg = SimpleNamespace(
                    topic="tkadd/tkadd-node1/telemetry",
                    payload=b'{"seq":3,"t":null,"rh":null,"p":null,"ev":null}',
                )
                sub._on_message(None, None, msg)  # type: ignore[arg-type]

                # send_command with non-integer / bool interval_ms returns clean error dict
                res_str = sub.send_command("tkadd-node1", {"interval_ms": "abc"})
                self.assertFalse(res_str["ok"])
                res_bool = sub.send_command("tkadd-node1", {"interval_ms": True})
                self.assertFalse(res_bool["ok"])
            finally:
                st.close()


class TestDashboardAuthAndHTTP(unittest.TestCase):
    def _http_req(
        self,
        port: int,
        method: str,
        path: str,
        headers: Optional[Dict[str, str]] = None,
        body: Optional[bytes] = None,
        host: str = "127.0.0.1",
    ) -> tuple[int, Dict[str, str], bytes]:
        conn = http.client.HTTPConnection(host, port, timeout=5)
        try:
            conn.request(method, path, body=body, headers=headers or {})
            resp = conn.getresponse()
            data = resp.read()
            hdrs = {k.lower(): v for k, v in resp.getheaders()}
            return resp.status, hdrs, data
        finally:
            conn.close()

    def _start_server(
        self, db_path: Path, pin: str = "", host: str = "127.0.0.1"
    ) -> tuple[DashboardHTTPServer, TKADDStorage, DummySubscriber, threading.Thread]:
        storage = TKADDStorage(db_path)
        storage.insert_telemetry(
            "tkadd-node1",
            {"seq": 1, "t": 26.5, "rh": 68.0, "p": 1012.0, "crop": "melon", "interval_ms": 2000},
        )
        cfg = ServerConfig(
            mqtt_host="private-broker.emqxsl.com",
            mqtt_port=8883,
            mqtt_tls=True,
            db_path=db_path,
            http_host=host,
            http_port=0,
            dashboard_pin=pin,
            session_ttl_min=60,
        )
        sub = DummySubscriber(connected=True)
        httpd = DashboardHTTPServer((host, 0), cfg, storage, sub)
        th = threading.Thread(target=httpd.serve_forever, daemon=True)
        th.start()
        return httpd, storage, sub, th

    def test_open_mode_no_pin(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            httpd, storage, _, _ = self._start_server(Path(td) / "open.db", pin="")
            port = httpd.server_address[1]
            try:
                # HEAD probes (Render / cron-job.org)
                st, hdrs, body = self._http_req(port, "HEAD", "/api/health")
                self.assertEqual(st, 200)
                self.assertEqual(body, b"")
                self.assertEqual(hdrs.get("x-content-type-options"), "nosniff")
                self.assertEqual(hdrs.get("x-frame-options"), "DENY")

                st, _, body = self._http_req(port, "HEAD", "/")
                self.assertEqual(st, 200)
                self.assertEqual(body, b"")

                # Auth status -> open
                st, _, body = self._http_req(port, "GET", "/api/auth/status")
                self.assertEqual(st, 200)
                self.assertEqual(json.loads(body), {"pin_required": False, "authenticated": True, "ttl_s": 0})

                # Health includes full details when open
                st, _, body = self._http_req(port, "GET", "/api/health")
                self.assertEqual(st, 200)
                h = json.loads(body)
                self.assertTrue(h["ok"])
                self.assertFalse(h["pin_enabled"])
                self.assertEqual(h["db_backend"], "sqlite")
                self.assertEqual(h["broker_host"], "private-broker.emqxsl.com")

                # Data & command APIs work directly
                for ep in ("/api/overview", "/api/history", "/api/commands", "/api/export.csv"):
                    st, _, _ = self._http_req(port, "GET", ep)
                    self.assertEqual(st, 200, f"Expected 200 for {ep}")

                st, _, body = self._http_req(
                    port,
                    "POST",
                    "/api/cmd",
                    headers={"Content-Type": "application/json"},
                    body=json.dumps({"crop": "strawberry"}).encode("utf-8"),
                )
                self.assertEqual(st, 200)
                self.assertTrue(json.loads(body)["ok"])
            finally:
                httpd.shutdown()
                httpd.server_close()
                storage.close()

    def test_pin_protected_session_lifecycle_and_bruteforce(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            httpd, storage, _, _ = self._start_server(Path(td) / "pin.db", pin="654321")
            port = httpd.server_address[1]
            try:
                # 1. Public shell & health probe stay open, but health hides private host/path
                st, _, _ = self._http_req(port, "GET", "/")
                self.assertEqual(st, 200)
                st, _, body = self._http_req(port, "GET", "/api/health")
                self.assertEqual(st, 200)
                h = json.loads(body)
                self.assertTrue(h["ok"])
                self.assertTrue(h["pin_enabled"])
                self.assertNotIn("broker_host", h)
                self.assertNotIn("db_path", h)

                st, _, body = self._http_req(port, "HEAD", "/api/health")
                self.assertEqual(st, 200)
                self.assertEqual(body, b"")

                # 2. All protected endpoints MUST reject unauthenticated requests with 401
                for ep in ("/api/overview", "/api/history", "/api/commands", "/api/export.csv"):
                    st, _, body = self._http_req(port, "GET", ep)
                    self.assertEqual(st, HTTPStatus.UNAUTHORIZED, f"Expected 401 for {ep}")
                    self.assertTrue(json.loads(body).get("auth_required"))

                st, _, _ = self._http_req(
                    port,
                    "POST",
                    "/api/cmd",
                    headers={"Content-Type": "application/json"},
                    body=b'{"ping":true}',
                )
                self.assertEqual(st, HTTPStatus.UNAUTHORIZED)

                # 3. Brute-force protection (5 failures -> 6th returns 429) scoped per IP
                for _ in range(5):
                    st, _, _ = self._http_req(
                        port,
                        "POST",
                        "/api/auth/login",
                        headers={
                            "Content-Type": "application/json",
                            "X-Forwarded-For": "10.0.0.1",
                        },
                        body=b'{"pin":"000000"}',
                    )
                    self.assertEqual(st, HTTPStatus.UNAUTHORIZED)

                st, hdrs, body = self._http_req(
                    port,
                    "POST",
                    "/api/auth/login",
                    headers={
                        "Content-Type": "application/json",
                        "X-Forwarded-For": "10.0.0.1",
                    },
                    body=b'{"pin":"654321"}',
                )
                self.assertEqual(st, HTTPStatus.TOO_MANY_REQUESTS)
                self.assertIn("retry-after", hdrs)

                # 4. Different IP logs in cleanly with valid PIN
                st, _, body = self._http_req(
                    port,
                    "POST",
                    "/api/auth/login",
                    headers={
                        "Content-Type": "application/json",
                        "X-Forwarded-For": "10.0.0.2",
                    },
                    body=b'{"pin":"654321"}',
                )
                self.assertEqual(st, 200)
                login_data = json.loads(body)
                self.assertTrue(login_data["ok"])
                token = login_data["token"]
                self.assertGreaterEqual(len(token), 32)

                # 5. Session token unlocks all endpoints (both X-TKADD-Session and Bearer)
                st, _, body = self._http_req(
                    port, "GET", "/api/auth/status", headers={"X-TKADD-Session": token}
                )
                self.assertTrue(json.loads(body)["authenticated"])

                st, _, body = self._http_req(
                    port, "GET", "/api/health", headers={"X-TKADD-Session": token}
                )
                self.assertIn("broker_host", json.loads(body))

                for ep in ("/api/overview", "/api/history", "/api/commands", "/api/export.csv"):
                    st, _, _ = self._http_req(port, "GET", ep, headers={"X-TKADD-Session": token})
                    self.assertEqual(st, 200, f"Expected 200 with session for {ep}")

                st, _, _ = self._http_req(
                    port, "GET", "/api/overview", headers={"Authorization": f"Bearer {token}"}
                )
                self.assertEqual(st, 200)

                st, _, body = self._http_req(
                    port,
                    "POST",
                    "/api/cmd",
                    headers={
                        "Content-Type": "application/json",
                        "X-TKADD-Session": token,
                    },
                    body=b'{"ping":true}',
                )
                self.assertEqual(st, 200)
                self.assertTrue(json.loads(body)["ok"])

                # 6. Logout immediately invalidates token (ending session forces re-entering PIN)
                st, _, _ = self._http_req(
                    port, "POST", "/api/auth/logout", headers={"X-TKADD-Session": token}
                )
                self.assertEqual(st, 200)

                st, _, _ = self._http_req(
                    port, "GET", "/api/overview", headers={"X-TKADD-Session": token}
                )
                self.assertEqual(st, HTTPStatus.UNAUTHORIZED)
            finally:
                httpd.shutdown()
                httpd.server_close()
                storage.close()

    def test_session_ttl_expiration(self) -> None:
        mgr = PinSessionManager("1234", ttl_s=60.0)
        ok, tok, _, _ = mgr.verify_and_create("1234", "127.0.0.1")
        self.assertTrue(ok)
        self.assertTrue(mgr.is_valid(tok))
        # Simulate idle timeout exceeding ttl_s
        assert tok is not None
        mgr._sessions[tok] = time.monotonic() - 120.0
        self.assertFalse(mgr.is_valid(tok))

    def test_session_store_bounded_eviction(self) -> None:
        mgr = PinSessionManager("1234", ttl_s=3600.0)
        first_tok = None
        for i in range(PinSessionManager.MAX_SESSIONS + 5):
            ok, tok, _, _ = mgr.verify_and_create("1234", f"10.0.0.{i % 250}")
            self.assertTrue(ok)
            if first_tok is None:
                first_tok = tok
        self.assertLessEqual(len(mgr._sessions), PinSessionManager.MAX_SESSIONS)
        self.assertFalse(mgr.is_valid(first_tok))

    def test_malformed_requests_and_db_error_handling(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            httpd, storage, _, _ = self._start_server(Path(td) / "edge.db", pin="1234")
            port = httpd.server_address[1]
            try:
                # Non-dict JSON body on login -> 400
                st, _, _ = self._http_req(
                    port,
                    "POST",
                    "/api/auth/login",
                    headers={"Content-Type": "application/json"},
                    body=b'["not-an-object"]',
                )
                self.assertEqual(st, HTTPStatus.BAD_REQUEST)

                # Empty PIN -> 400
                st, _, _ = self._http_req(
                    port,
                    "POST",
                    "/api/auth/login",
                    headers={"Content-Type": "application/json"},
                    body=b'{"pin":"   "}',
                )
                self.assertEqual(st, HTTPStatus.BAD_REQUEST)

                # Login cleanly
                st, _, body = self._http_req(
                    port,
                    "POST",
                    "/api/auth/login",
                    headers={"Content-Type": "application/json"},
                    body=b'{"pin":"1234"}',
                )
                self.assertEqual(st, 200)
                token = json.loads(body)["token"]

                # Simulate transient DB failure -> clean 503 without stack trace
                with mock.patch.object(storage, "get_overview", side_effect=RuntimeError("boom-secret-internal")):
                    st, _, body = self._http_req(
                        port, "GET", "/api/overview", headers={"X-TKADD-Session": token}
                    )
                    self.assertEqual(st, HTTPStatus.SERVICE_UNAVAILABLE)
                    self.assertNotIn(b"boom-secret-internal", body)
            finally:
                httpd.shutdown()
                httpd.server_close()
                storage.close()

    def test_ipv6_loopback_binding(self) -> None:
        if not socket.has_ipv6:
            self.skipTest("IPv6 not supported")
        with tempfile.TemporaryDirectory() as td:
            try:
                httpd, storage, _, _ = self._start_server(Path(td) / "v6.db", pin="", host="::1")
            except OSError:
                self.skipTest("IPv6 loopback unavailable in this environment")
                return
            port = httpd.server_address[1]
            try:
                st, _, body = self._http_req(port, "GET", "/api/health", host="::1")
                self.assertEqual(st, 200)
                self.assertTrue(json.loads(body)["ok"])
            finally:
                httpd.shutdown()
                httpd.server_close()
                storage.close()

    def test_bruteforce_global_cap_cf_connecting_ip_and_bounded_failures(self) -> None:
        # 1. Global failure cap blocks rotating spoofed IPs + keeps _failures bounded
        mgr = PinSessionManager("654321", ttl_s=3600.0)
        for i in range(PinSessionManager.MAX_GLOBAL_FAILURES):
            ok, _, _, retry_after = mgr.verify_and_create("000000", f"203.0.113.{i}")
            self.assertFalse(ok)
            self.assertEqual(retry_after, 0)
        ok, _, _, retry_after = mgr.verify_and_create("654321", "198.51.100.99")
        self.assertFalse(ok)
        self.assertGreater(retry_after, 0)

        # 2. HTTP server: CF-Connecting-IP overrides spoofed X-Forwarded-For, and global cap returns 429
        with tempfile.TemporaryDirectory() as td:
            httpd, storage, _, _ = self._start_server(Path(td) / "bf.db", pin="654321")
            port = httpd.server_address[1]
            try:
                for i in range(5):
                    st, _, _ = self._http_req(
                        port,
                        "POST",
                        "/api/auth/login",
                        headers={
                            "Content-Type": "application/json",
                            "CF-Connecting-IP": "198.51.100.7",
                            "X-Forwarded-For": f"1.2.3.{i}",
                        },
                        body=b'{"pin":"000000"}',
                    )
                    self.assertEqual(st, HTTPStatus.UNAUTHORIZED)

                # 6th attempt with SAME CF-Connecting-IP but DIFFERENT spoofed XFF MUST be 429!
                st, hdrs, _ = self._http_req(
                    port,
                    "POST",
                    "/api/auth/login",
                    headers={
                        "Content-Type": "application/json",
                        "CF-Connecting-IP": "198.51.100.7",
                        "X-Forwarded-For": "9.9.9.9",
                    },
                    body=b'{"pin":"654321"}',
                )
                self.assertEqual(st, HTTPStatus.TOO_MANY_REQUESTS)
                self.assertIn("retry-after", hdrs)

                # Rotating unique IPs eventually hits global cap (20 total failures) -> 429
                saw_429 = False
                for i in range(25):
                    st, _, _ = self._http_req(
                        port,
                        "POST",
                        "/api/auth/login",
                        headers={
                            "Content-Type": "application/json",
                            "X-Forwarded-For": f"203.0.113.{i}",
                        },
                        body=b'{"pin":"000000"}',
                    )
                    if st == HTTPStatus.TOO_MANY_REQUESTS:
                        saw_429 = True
                        break
                self.assertTrue(saw_429, "Expected global brute-force cap to return 429")
            finally:
                httpd.shutdown()
                httpd.server_close()
                storage.close()

    def test_csv_header_sanitization_and_pin_type_validation(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            httpd, storage, _, _ = self._start_server(Path(td) / "hdr.db", pin="0")
            port = httpd.server_address[1]
            try:
                # Reject non-string/non-int PIN types (list, bool, dict) with 400
                for bad_body in (b'{"pin":["0"]}', b'{"pin":true}', b'{"pin":{"a":1}}'):
                    st, _, _ = self._http_req(
                        port,
                        "POST",
                        "/api/auth/login",
                        headers={"Content-Type": "application/json"},
                        body=bad_body,
                    )
                    self.assertEqual(st, HTTPStatus.BAD_REQUEST)

                # Integer 0 PIN works cleanly (no falsy bug)
                st, _, body = self._http_req(
                    port,
                    "POST",
                    "/api/auth/login",
                    headers={"Content-Type": "application/json"},
                    body=b'{"pin":0}',
                )
                self.assertEqual(st, 200)
                token = json.loads(body)["token"]

                # Content-Disposition filename must strip quotes/semicolons/newlines
                st, hdrs, _ = self._http_req(
                    port,
                    "GET",
                    "/api/export.csv?device=dev%22%3B%20evil%3D%221",
                    headers={"X-TKADD-Session": token},
                )
                self.assertEqual(st, 200)
                cd = hdrs.get("content-disposition", "")
                self.assertTrue(cd.startswith('attachment; filename="'))
                self.assertNotIn("evil=", cd)
                self.assertEqual(cd.count('"'), 2)
            finally:
                httpd.shutdown()
                httpd.server_close()
                storage.close()

    def test_static_html_session_storage_and_ui_hygiene(self) -> None:
        html = (SERVER_DIR / "static" / "index.html").read_text(encoding="utf-8")
        self.assertIn('<body class="locked">', html)
        self.assertIn("sessionStorage", html)
        self.assertNotIn("localStorage", html)
        self.assertIn("X-TKADD-Session", html)
        self.assertIn("id=\"pin-overlay\"", html)
        self.assertIn("id=\"btn-lock\"", html)
        self.assertIn("Turso Cloud", html)
        self.assertIn("function escHtml", html)
        self.assertIn("if (isUnlocked)", html)


if __name__ == "__main__":
    unittest.main()
