"""HTTP Dashboard Server & REST API for TKADD V2.2/V2.3 (zero external web dependencies)."""

from __future__ import annotations

import hmac
import json
import logging
import os
import re
import secrets
import socket
import threading
import time
from datetime import datetime
from http import HTTPStatus
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from typing import Any, Dict, Optional, Tuple
from urllib.parse import parse_qs, urlparse

from config import BASE_DIR, CROP_PROFILES, ServerConfig
from storage import TKADDStorage
from subscriber import TKADDSubscriber

log = logging.getLogger("tkadd.dashboard")
STATIC_INDEX_PATH = BASE_DIR / "static" / "index.html"


class PinSessionManager:
    """In-memory session token store & brute-force limiter for per-session PIN protection."""

    MAX_SESSIONS = 256
    MAX_FAILURES = 5
    MAX_GLOBAL_FAILURES = 20
    MAX_TRACKED_IPS = 1024
    FAILURE_WINDOW_S = 60.0

    def __init__(self, pin: str, ttl_s: float = 3600.0) -> None:
        self._pin = (pin or "").strip()
        self.ttl_s = max(60.0, float(ttl_s))
        self._lock = threading.Lock()
        self._sessions: Dict[str, float] = {}
        self._failures: Dict[str, list[float]] = {}
        self._global_failures: list[float] = []

    @property
    def enabled(self) -> bool:
        return bool(self._pin)

    def _prune_sessions_locked(self, now: float) -> None:
        expired = [tok for tok, ts in self._sessions.items() if now - ts > self.ttl_s]
        for tok in expired:
            self._sessions.pop(tok, None)

    def _prune_failures_locked(self, now: float) -> None:
        self._global_failures = [
            t for t in self._global_failures if now - t < self.FAILURE_WINDOW_S
        ]
        stale_ips = []
        for ip, ts_list in self._failures.items():
            fresh = [t for t in ts_list if now - t < self.FAILURE_WINDOW_S]
            if fresh:
                self._failures[ip] = fresh
            else:
                stale_ips.append(ip)
        for ip in stale_ips:
            self._failures.pop(ip, None)

        while len(self._failures) >= self.MAX_TRACKED_IPS:
            oldest_ip = min(self._failures, key=lambda k: self._failures[k][-1])
            self._failures.pop(oldest_ip, None)

    def verify_and_create(
        self, pin_attempt: str, client_ip: str
    ) -> Tuple[bool, Optional[str], Optional[str], int]:
        """Verify PIN and issue a fresh session token.

        Returns (ok, token, error_message, retry_after_s).
        """
        if not self.enabled:
            return True, None, None, 0

        now = time.monotonic()
        ip_key = (client_ip or "unknown").strip() or "unknown"

        with self._lock:
            self._global_failures = [
                t for t in self._global_failures if now - t < self.FAILURE_WINDOW_S
            ]
            if len(self._global_failures) >= self.MAX_GLOBAL_FAILURES:
                retry_after = max(
                    1, int(self.FAILURE_WINDOW_S - (now - self._global_failures[0])) + 1
                )
                return (
                    False,
                    None,
                    f"Hệ thống đang tạm khóa xác thực do quá nhiều lần thử sai. Vui lòng thử lại sau {retry_after} giây.",
                    retry_after,
                )

            fails = [t for t in self._failures.get(ip_key, []) if now - t < self.FAILURE_WINDOW_S]
            if fails:
                self._failures[ip_key] = fails
            else:
                self._failures.pop(ip_key, None)

            if len(fails) >= self.MAX_FAILURES:
                retry_after = max(1, int(self.FAILURE_WINDOW_S - (now - fails[0])) + 1)
                return (
                    False,
                    None,
                    f"Nhập sai quá {self.MAX_FAILURES} lần. Vui lòng thử lại sau {retry_after} giây.",
                    retry_after,
                )

            matched = hmac.compare_digest(
                pin_attempt.encode("utf-8"),
                self._pin.encode("utf-8"),
            )
            if not matched:
                if len(self._failures) >= 64:
                    self._prune_failures_locked(now)
                fails.append(now)
                self._failures[ip_key] = fails
                self._global_failures.append(now)
                remaining = max(0, self.MAX_FAILURES - len(fails))
                if remaining == 0:
                    return (
                        False,
                        None,
                        f"Mã PIN không đúng. Tạm khóa {int(self.FAILURE_WINDOW_S)} giây.",
                        0,
                    )
                return (
                    False,
                    None,
                    f"Mã PIN không đúng (còn {remaining} lần thử).",
                    0,
                )

            self._failures.pop(ip_key, None)
            self._prune_sessions_locked(now)
            if len(self._sessions) >= self.MAX_SESSIONS:
                oldest_tok = min(self._sessions, key=self._sessions.get)  # type: ignore[arg-type]
                self._sessions.pop(oldest_tok, None)

            token = secrets.token_urlsafe(32)
            self._sessions[token] = now
            return True, token, None, 0

    def is_valid(self, token: Optional[str]) -> bool:
        if not self.enabled:
            return True
        if not token:
            return False
        now = time.monotonic()
        with self._lock:
            last_seen = self._sessions.get(token)
            if last_seen is None:
                return False
            if now - last_seen > self.ttl_s:
                self._sessions.pop(token, None)
                return False
            self._sessions[token] = now
            return True

    def revoke(self, token: Optional[str]) -> None:
        if not token:
            return
        with self._lock:
            self._sessions.pop(token, None)


class DashboardHTTPServer(ThreadingHTTPServer):
    allow_reuse_address = True
    daemon_threads = True

    def __init__(
        self,
        server_address: tuple[str, int],
        cfg: ServerConfig,
        storage: TKADDStorage,
        subscriber: Optional[TKADDSubscriber],
    ) -> None:
        self.cfg = cfg
        self.storage = storage
        self.subscriber = subscriber
        self.auth = PinSessionManager(
            cfg.dashboard_pin,
            ttl_s=max(1, cfg.session_ttl_min) * 60.0,
        )
        host = server_address[0]
        self.address_family = socket.AF_INET6 if ":" in host else socket.AF_INET
        super().__init__(server_address, DashboardRequestHandler)

    def server_bind(self) -> None:
        if self.address_family == socket.AF_INET6 and self.server_address[0] == "::":
            try:
                self.socket.setsockopt(socket.IPPROTO_IPV6, socket.IPV6_V6ONLY, 0)
            except OSError:
                pass
        super().server_bind()


class DashboardRequestHandler(BaseHTTPRequestHandler):
    server: DashboardHTTPServer  # type: ignore[assignment]
    timeout = 15.0

    def log_message(self, format: str, *args: Any) -> None:
        # Keep access logs quiet unless debug level is enabled
        log.debug("%s - %s", self.address_string(), format % args)

    def _send_security_headers(self) -> None:
        self.send_header("Cache-Control", "no-store")
        self.send_header("X-Content-Type-Options", "nosniff")
        self.send_header("X-Frame-Options", "DENY")
        self.send_header("Referrer-Policy", "no-referrer")

    def _send_json(
        self,
        obj: Any,
        status: int = HTTPStatus.OK,
        extra_headers: Dict[str, str] | None = None,
    ) -> None:
        raw = json.dumps(obj, ensure_ascii=False).encode("utf-8")
        self.send_response(status)
        self.send_header("Content-Type", "application/json; charset=utf-8")
        self._send_security_headers()
        self.send_header("Content-Length", str(len(raw)))
        if extra_headers:
            for k, v in extra_headers.items():
                self.send_header(k, v)
        self.end_headers()
        self.wfile.write(raw)

    def _send_bytes(
        self,
        data: bytes,
        content_type: str,
        status: int = HTTPStatus.OK,
        extra_headers: Dict[str, str] | None = None,
        head_only: bool = False,
    ) -> None:
        self.send_response(status)
        self.send_header("Content-Type", content_type)
        self._send_security_headers()
        self.send_header("Content-Length", str(len(data)))
        if extra_headers:
            for k, v in extra_headers.items():
                self.send_header(k, v)
        self.end_headers()
        if not head_only:
            self.wfile.write(data)

    def _query_str(self, qs: Dict[str, list[str]], key: str, default: str) -> str:
        vals = qs.get(key)
        return vals[0].strip() if vals and vals[0].strip() else default

    def _query_int(self, qs: Dict[str, list[str]], key: str, default: int) -> int:
        vals = qs.get(key)
        if not vals:
            return default
        try:
            return int(vals[0])
        except ValueError:
            return default

    def _get_session_token(self) -> Optional[str]:
        tok = (self.headers.get("X-TKADD-Session") or "").strip()
        if tok:
            return tok
        auth_hdr = (self.headers.get("Authorization") or "").strip()
        if auth_hdr.lower().startswith("bearer "):
            bearer = auth_hdr[7:].strip()
            if bearer:
                return bearer
        return None

    def _get_client_ip(self) -> str:
        remote_ip = self.client_address[0] if self.client_address else "unknown"
        trust_proxy = (
            os.environ.get("RENDER", "").strip().lower() in ("1", "true", "yes")
            or os.environ.get("TKADD_TRUST_PROXY", "").strip().lower() in ("1", "true", "yes")
            or remote_ip in ("127.0.0.1", "::1", "::ffff:127.0.0.1")
        )
        if trust_proxy:
            # Prefer Cloudflare's unspoofable edge IP header on Render before X-Forwarded-For
            for hdr in ("CF-Connecting-IP", "True-Client-IP"):
                val = (self.headers.get(hdr) or "").strip()
                if val:
                    return val
            xff = (self.headers.get("X-Forwarded-For") or "").strip()
            if xff:
                first_ip = xff.split(",")[0].strip()
                if first_ip:
                    return first_ip
        return remote_ip

    def _require_auth(self) -> bool:
        if self.server.auth.is_valid(self._get_session_token()):
            return True
        self._send_json(
            {
                "ok": False,
                "auth_required": True,
                "error": "Phiên chưa xác thực hoặc đã hết hạn — vui lòng nhập mã PIN.",
            },
            HTTPStatus.UNAUTHORIZED,
        )
        return False

    def _read_json_body(self, max_bytes: int = 4096) -> Optional[Dict[str, Any]]:
        try:
            content_len = int(self.headers.get("Content-Length", "0"))
        except ValueError:
            self._send_json(
                {"ok": False, "error": "Invalid Content-Length header"},
                HTTPStatus.BAD_REQUEST,
            )
            return None

        if content_len <= 0 or content_len > max_bytes:
            self._send_json(
                {"ok": False, "error": "Invalid request body size"},
                HTTPStatus.BAD_REQUEST,
            )
            return None

        try:
            body = json.loads(self.rfile.read(content_len).decode("utf-8"))
            if not isinstance(body, dict):
                raise ValueError("JSON body must be an object")
            return body
        except Exception as exc:
            self._send_json(
                {"ok": False, "error": f"Invalid JSON: {exc}"},
                HTTPStatus.BAD_REQUEST,
            )
            return None

    def _build_health_payload(self) -> Dict[str, Any]:
        cfg = self.server.cfg
        storage = self.server.storage
        sub = self.server.subscriber
        auth = self.server.auth
        authed = auth.is_valid(self._get_session_token())

        payload: Dict[str, Any] = {
            "ok": True,
            "broker_tls": cfg.mqtt_tls,
            "broker_connected": bool(sub.connected) if sub else False,
            "db_backend": storage.backend_name,
            "pin_enabled": auth.enabled,
        }
        if authed:
            payload.update(
                {
                    "broker_host": cfg.mqtt_host,
                    "broker_port": cfg.mqtt_port,
                    "broker_error": sub.last_error if sub else None,
                    "db_path": storage.db_label,
                }
            )
        return payload

    def do_HEAD(self) -> None:
        path = urlparse(self.path).path
        if path in ("/", "/index.html"):
            if not STATIC_INDEX_PATH.exists():
                self._send_bytes(b"", "application/json; charset=utf-8", HTTPStatus.NOT_FOUND, head_only=True)
                return
            self._send_bytes(
                STATIC_INDEX_PATH.read_bytes(),
                "text/html; charset=utf-8",
                HTTPStatus.OK,
                head_only=True,
            )
            return

        if path == "/api/health":
            raw = json.dumps(self._build_health_payload(), ensure_ascii=False).encode("utf-8")
            self._send_bytes(raw, "application/json; charset=utf-8", HTTPStatus.OK, head_only=True)
            return

        self._send_bytes(b"", "application/json; charset=utf-8", HTTPStatus.NOT_FOUND, head_only=True)

    def do_GET(self) -> None:
        parsed = urlparse(self.path)
        path = parsed.path
        qs = parse_qs(parsed.query)
        cfg = self.server.cfg
        storage = self.server.storage
        sub = self.server.subscriber
        auth = self.server.auth

        if path in ("/", "/index.html"):
            if not STATIC_INDEX_PATH.exists():
                self._send_json({"error": "index.html missing"}, HTTPStatus.NOT_FOUND)
                return
            self._send_bytes(
                STATIC_INDEX_PATH.read_bytes(), "text/html; charset=utf-8"
            )
            return

        if path == "/api/health":
            self._send_json(self._build_health_payload())
            return

        if path == "/api/auth/status":
            tok = self._get_session_token()
            self._send_json(
                {
                    "pin_required": auth.enabled,
                    "authenticated": auth.is_valid(tok),
                    "ttl_s": int(auth.ttl_s) if auth.enabled else 0,
                }
            )
            return

        # All endpoints below expose sensor data or history -> require active session when PIN is enabled
        if path in ("/api/overview", "/api/history", "/api/commands", "/api/export.csv"):
            if not self._require_auth():
                return

        device_id = self._query_str(qs, "device", cfg.default_device)

        if path == "/api/overview":
            try:
                ov = storage.get_overview(device_id, cfg.default_device)
            except Exception as exc:
                log.error("Failed to load overview for %s: %s", device_id, exc)
                self._send_json(
                    {"ok": False, "error": "Không thể truy vấn dữ liệu tổng quan từ cơ sở dữ liệu."},
                    HTTPStatus.SERVICE_UNAVAILABLE,
                )
                return
            active_crop_key = (
                (ov["status"] or {}).get("crop")
                or (ov["latest"] or {}).get("crop")
                or "melon"
            )
            crop_profile = CROP_PROFILES.get(active_crop_key, CROP_PROFILES["melon"])
            ov["crop_profile"] = crop_profile
            ov["all_crops"] = CROP_PROFILES
            ov["broker"] = {
                "host": cfg.mqtt_host,
                "port": cfg.mqtt_port,
                "tls": cfg.mqtt_tls,
                "connected": bool(sub.connected) if sub else False,
                "error": sub.last_error if sub else None,
            }
            self._send_json(ov)
            return

        if path == "/api/history":
            minutes = self._query_int(qs, "minutes", 15)
            limit = self._query_int(qs, "limit", 300)
            try:
                pts = storage.get_history(device_id, minutes=minutes, limit=limit)
            except Exception as exc:
                log.error("Failed to load history for %s: %s", device_id, exc)
                self._send_json(
                    {"ok": False, "error": "Không thể truy vấn lịch sử từ cơ sở dữ liệu."},
                    HTTPStatus.SERVICE_UNAVAILABLE,
                )
                return
            self._send_json({"device_id": device_id, "minutes": minutes, "points": pts})
            return

        if path == "/api/commands":
            limit = self._query_int(qs, "limit", 15)
            try:
                cmds = storage.get_commands(device_id, limit=limit)
            except Exception as exc:
                log.error("Failed to load commands for %s: %s", device_id, exc)
                self._send_json(
                    {"ok": False, "error": "Không thể truy vấn nhật ký lệnh từ cơ sở dữ liệu."},
                    HTTPStatus.SERVICE_UNAVAILABLE,
                )
                return
            self._send_json({"device_id": device_id, "commands": cmds})
            return

        if path == "/api/export.csv":
            minutes = self._query_int(qs, "minutes", 0)
            try:
                csv_text = storage.export_csv_text(device_id, minutes=minutes)
            except Exception as exc:
                log.error("Failed to export CSV for %s: %s", device_id, exc)
                self._send_json(
                    {"ok": False, "error": "Không thể xuất tệp CSV từ cơ sở dữ liệu."},
                    HTTPStatus.SERVICE_UNAVAILABLE,
                )
                return
            stamp = datetime.now().strftime("%Y%m%d_%H%M%S")
            suffix = f"_{minutes}m" if minutes > 0 else "_all"
            safe_dev = re.sub(r"[^A-Za-z0-9_.-]+", "_", device_id).strip("._") or "device"
            filename = f"{safe_dev[:64]}{suffix}_{stamp}.csv"
            self._send_bytes(
                csv_text.encode("utf-8"),
                "text/csv; charset=utf-8",
                extra_headers={
                    "Content-Disposition": f'attachment; filename="{filename}"'
                },
            )
            return

        self._send_json({"error": f"Not found: {path}"}, HTTPStatus.NOT_FOUND)

    def do_POST(self) -> None:
        parsed = urlparse(self.path)
        path = parsed.path
        auth = self.server.auth

        if path == "/api/auth/login":
            if not auth.enabled:
                self._send_json({"ok": True, "pin_required": False})
                return

            body = self._read_json_body(max_bytes=512)
            if body is None:
                return

            raw_pin = body.get("pin")
            if isinstance(raw_pin, str):
                pin_attempt = raw_pin.strip()
            elif isinstance(raw_pin, int) and not isinstance(raw_pin, bool):
                pin_attempt = str(raw_pin)
            else:
                self._send_json(
                    {"ok": False, "error": "Mã PIN không hợp lệ."},
                    HTTPStatus.BAD_REQUEST,
                )
                return

            if not pin_attempt:
                self._send_json(
                    {"ok": False, "error": "Vui lòng nhập mã PIN."},
                    HTTPStatus.BAD_REQUEST,
                )
                return

            ok, token, err, retry_after = auth.verify_and_create(
                pin_attempt, self._get_client_ip()
            )
            if ok:
                self._send_json(
                    {"ok": True, "token": token, "ttl_s": int(auth.ttl_s)},
                    HTTPStatus.OK,
                )
                return

            if retry_after > 0:
                self._send_json(
                    {"ok": False, "error": err, "retry_after_s": retry_after},
                    HTTPStatus.TOO_MANY_REQUESTS,
                    extra_headers={"Retry-After": str(retry_after)},
                )
                return

            self._send_json({"ok": False, "error": err}, HTTPStatus.UNAUTHORIZED)
            return

        if path == "/api/auth/logout":
            auth.revoke(self._get_session_token())
            self._send_json({"ok": True})
            return

        if path != "/api/cmd":
            self._send_json({"error": f"Not found: {path}"}, HTTPStatus.NOT_FOUND)
            return

        if not self._require_auth():
            return

        sub = self.server.subscriber
        if sub is None:
            self._send_json(
                {"ok": False, "error": "Dashboard đang chạy ở chế độ chỉ đọc (không có MQTT publisher)"},
                HTTPStatus.SERVICE_UNAVAILABLE,
            )
            return

        body = self._read_json_body(max_bytes=4096)
        if body is None:
            return

        device_id = str(body.get("device_id") or self.server.cfg.default_device).strip()
        try:
            wait_ack_s = float(body.get("wait_ack_s", 5.0))
        except (TypeError, ValueError):
            wait_ack_s = 5.0
        wait_ack_s = max(0.5, min(wait_ack_s, 10.0))

        result = sub.send_command(device_id, body, wait_ack_s=wait_ack_s)
        status = HTTPStatus.OK if result.get("ok") else (
            HTTPStatus.GATEWAY_TIMEOUT if result.get("acked") is False else HTTPStatus.BAD_REQUEST
        )
        self._send_json(result, status=status)


def create_dashboard_server(
    cfg: ServerConfig,
    storage: TKADDStorage,
    subscriber: Optional[TKADDSubscriber],
) -> DashboardHTTPServer:
    return DashboardHTTPServer((cfg.http_host, cfg.http_port), cfg, storage, subscriber)
