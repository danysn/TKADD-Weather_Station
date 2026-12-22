"""Thread-safe SQLite WAL / Turso Cloud SQLite storage and CSV export for TKADD V2.2+."""

from __future__ import annotations

import base64
import csv
import http.client
import io
import json
import logging
import math
import sqlite3
import ssl
import threading
import time
import urllib.error
import urllib.request
from datetime import datetime, timedelta, timezone
from pathlib import Path
from typing import Any, Dict, List, Optional, Sequence, Tuple
from urllib.parse import urlparse

log = logging.getLogger("tkadd.storage")

Statement = Tuple[str, Sequence[Any]]


def iso_now(ts: float | None = None) -> str:
    val = ts if ts is not None else time.time()
    dt_utc = datetime(1970, 1, 1, tzinfo=timezone.utc) + timedelta(seconds=val)
    try:
        dt = dt_utc.astimezone()
    except (OSError, ValueError, OverflowError):
        # Windows cannot resolve local tz for dates near the epoch; use fixed current offset.
        dt = dt_utc.astimezone(datetime.now().astimezone().tzinfo)
    return dt.isoformat(timespec="milliseconds")


def _safe_int(val: Any, default: int = 0) -> int:
    if val is None:
        return default
    if isinstance(val, bool):
        return 1 if val else 0
    try:
        return int(val)
    except (TypeError, ValueError):
        return default


def _opt_int(val: Any) -> Optional[int]:
    if val is None or isinstance(val, bool):
        return None
    try:
        return int(val)
    except (TypeError, ValueError):
        return None


def _opt_float(val: Any) -> Optional[float]:
    if val is None or isinstance(val, bool):
        return None
    try:
        f = float(val)
    except (TypeError, ValueError):
        return None
    if math.isnan(f) or math.isinf(f):
        return None
    return f


def calc_vpd_kpa(temp_c: float | None, rh: float | None) -> float | None:
    """Compute Vapor Pressure Deficit (kPa) using Tetens/Magnus formula."""
    if temp_c is None or rh is None:
        return None
    try:
        t_val = float(temp_c)
        rh_val = float(rh)
    except (TypeError, ValueError):
        return None
    if math.isnan(t_val) or math.isnan(rh_val) or math.isinf(t_val) or math.isinf(rh_val):
        return None
    es = 0.6108 * math.exp((17.27 * t_val) / (t_val + 237.3))
    vpd = es * max(0.0, 1.0 - (rh_val / 100.0))
    return round(vpd, 3)


CSV_COLUMNS = [
    "received_at",
    "device_id",
    "mode",
    "seq",
    "t_s",
    "delta_s",
    "temp_c",
    "rh",
    "press_hpa",
    "dew_c",
    "ah_gm3",
    "alt_m",
    "vpd_kpa",
    "trend",
    "ev",
    "err",
    "rssi",
    "vbat_mv",
    "soc",
    "bat_valid",
    "crop",
    "interval_ms",
]


def normalize_turso_pipeline_url(raw_url: str) -> Tuple[str, str]:
    """Convert libsql:// or https:// Turso DB URL to HTTPS /v2/pipeline endpoint.

    Returns (pipeline_url, sanitized_display_label).
    """
    url = raw_url.strip()
    if not url:
        raise ValueError("TURSO_DATABASE_URL is empty")

    lower = url.lower()
    if lower.startswith("libsql://"):
        url = "https://" + url[len("libsql://"):]
    elif lower.startswith("wss://"):
        url = "https://" + url[len("wss://"):]
    elif lower.startswith("ws://"):
        url = "http://" + url[len("ws://"):]

    parsed = urlparse(url)
    if parsed.scheme not in ("http", "https") or not parsed.hostname:
        raise ValueError(f"Invalid TURSO_DATABASE_URL scheme or host: {raw_url!r}")

    netloc = parsed.hostname
    if parsed.port:
        netloc = f"{netloc}:{parsed.port}"

    path = (parsed.path or "").rstrip("/")
    if not path.endswith("/v2/pipeline"):
        path = f"{path}/v2/pipeline"

    pipeline_url = f"{parsed.scheme}://{netloc}{path}"
    label = f"libsql://{netloc}"
    return pipeline_url, label


def _turso_encode_arg(value: Any) -> Dict[str, Any]:
    """Encode a Python value into a Hrana v2 tagged value object."""
    if value is None:
        return {"type": "null"}
    if isinstance(value, bool):
        return {"type": "integer", "value": "1" if value else "0"}
    if isinstance(value, int):
        return {"type": "integer", "value": str(value)}
    if isinstance(value, float):
        if math.isnan(value) or math.isinf(value):
            return {"type": "null"}
        # Hrana v2 spec: float values MUST be native JSON numbers (unlike 64-bit integer strings)
        return {"type": "float", "value": float(value)}
    if isinstance(value, (bytes, bytearray)):
        return {"type": "blob", "base64": base64.b64encode(bytes(value)).decode("ascii")}
    return {"type": "text", "value": str(value)}


def _turso_decode_cell(cell: Dict[str, Any]) -> Any:
    """Decode a Hrana v2 cell object back into a Python native type."""
    if not isinstance(cell, dict):
        return cell
    ctype = cell.get("type")
    if ctype == "null" or ctype is None:
        return None
    if ctype == "integer":
        return int(cell["value"])
    if ctype == "float":
        return float(cell["value"])
    if ctype == "text":
        return str(cell["value"])
    if ctype == "blob":
        b64 = cell.get("base64")
        return base64.b64decode(b64) if b64 is not None else None
    return cell.get("value")


class _SQLiteBackend:
    backend_name = "sqlite"

    def __init__(self, db_path: Path) -> None:
        self.db_path = Path(db_path)
        self.db_path.parent.mkdir(parents=True, exist_ok=True)
        self.db_label = str(self.db_path)
        self._lock = threading.Lock()
        self._conn = sqlite3.connect(str(self.db_path), check_same_thread=False)
        self._conn.row_factory = sqlite3.Row
        with self._lock:
            cur = self._conn.cursor()
            cur.execute("PRAGMA journal_mode=WAL;")
            cur.execute("PRAGMA synchronous=NORMAL;")
            cur.execute("PRAGMA busy_timeout=5000;")
            self._conn.commit()

    def execute_batch(
        self, statements: Sequence[Statement], *, write: bool = False
    ) -> List[List[Dict[str, Any]]]:
        results: List[List[Dict[str, Any]]] = []
        with self._lock:
            cur = self._conn.cursor()
            try:
                for sql, params in statements:
                    cur.execute(sql, tuple(params))
                    if cur.description is not None:
                        results.append([dict(r) for r in cur.fetchall()])
                    else:
                        results.append([])
                if write:
                    self._conn.commit()
            except Exception:
                if write or self._conn.in_transaction:
                    try:
                        self._conn.rollback()
                    except sqlite3.Error:
                        pass
                raise
        return results

    def get_size_bytes(self) -> Optional[int]:
        return self.db_path.stat().st_size if self.db_path.exists() else 0

    def close(self) -> None:
        with self._lock:
            self._conn.close()


class _TursoHTTPBackend:
    """Zero-dependency Turso Cloud SQLite adapter using libSQL Hrana HTTP v2 /v2/pipeline."""

    backend_name = "turso"

    def __init__(self, url: str, auth_token: str, timeout: float = 10.0) -> None:
        self._pipeline_url, self.db_label = normalize_turso_pipeline_url(url)
        self._auth_token = auth_token.strip()
        self._timeout = max(1.0, float(timeout))
        self._ssl_ctx = (
            ssl.create_default_context()
            if self._pipeline_url.startswith("https://")
            else None
        )

    def _post_pipeline(self, payload: bytes, *, retryable: bool) -> Dict[str, Any]:
        headers = {
            "Content-Type": "application/json",
            "Accept": "application/json",
            "User-Agent": "tkadd-v2-server/1.0",
        }
        if self._auth_token:
            headers["Authorization"] = f"Bearer {self._auth_token}"

        attempts = 2 if retryable else 1
        last_exc: Exception | None = None

        for attempt in range(attempts):
            req = urllib.request.Request(
                self._pipeline_url,
                data=payload,
                headers=headers,
                method="POST",
            )
            try:
                with urllib.request.urlopen(
                    req, timeout=self._timeout, context=self._ssl_ctx
                ) as resp:
                    raw = resp.read().decode("utf-8")
                    data = json.loads(raw)
                    if not isinstance(data, dict):
                        raise RuntimeError("Turso returned non-object JSON response")
                    return data
            except urllib.error.HTTPError as exc:
                detail = ""
                try:
                    detail = exc.read(256).decode("utf-8", errors="replace").strip()
                except Exception:
                    pass
                finally:
                    try:
                        exc.close()
                    except Exception:
                        pass
                err = RuntimeError(
                    f"Turso HTTP {exc.code}" + (f": {detail}" if detail else "")
                )
                last_exc = err
                if retryable and exc.code in (502, 503, 504) and attempt + 1 < attempts:
                    time.sleep(0.25)
                    continue
                raise err from None
            except (
                urllib.error.URLError,
                http.client.HTTPException,
                json.JSONDecodeError,
                TimeoutError,
                OSError,
            ) as exc:
                last_exc = RuntimeError(f"Turso connection/response error: {exc}")
                if retryable and attempt + 1 < attempts:
                    time.sleep(0.25)
                    continue
                raise last_exc from None

        assert last_exc is not None
        raise last_exc

    @staticmethod
    def _parse_stmt_result(res: Dict[str, Any]) -> List[Dict[str, Any]]:
        cols = [
            (c.get("name") or f"col_{c_idx}")
            for c_idx, c in enumerate(res.get("cols", []))
        ]
        rows: List[Dict[str, Any]] = []
        for raw_row in res.get("rows", []):
            row_dict = {
                cols[col_idx]: _turso_decode_cell(cell)
                for col_idx, cell in enumerate(raw_row)
                if col_idx < len(cols)
            }
            rows.append(row_dict)
        return rows

    @staticmethod
    def _build_stmt_obj(sql: str, params: Sequence[Any]) -> Dict[str, Any]:
        stmt: Dict[str, Any] = {"sql": sql}
        if params:
            stmt["args"] = [_turso_encode_arg(p) for p in params]
        return stmt

    def execute_batch(
        self, statements: Sequence[Statement], *, write: bool = False
    ) -> List[List[Dict[str, Any]]]:
        if not statements:
            return []

        # Multi-statement writes use Hrana v2 conditional batch (BEGIN..COMMIT/ROLLBACK)
        # so partial failures roll back atomically in a single HTTP round-trip.
        if write and len(statements) > 1:
            steps: List[Dict[str, Any]] = [
                {"stmt": {"sql": "BEGIN", "want_rows": False}}
            ]
            for idx, (sql, params) in enumerate(statements):
                steps.append(
                    {
                        "condition": {"type": "ok", "step": idx},
                        "stmt": self._build_stmt_obj(sql, params),
                    }
                )
            commit_step = len(statements) + 1
            steps.append(
                {
                    "condition": {"type": "ok", "step": len(statements)},
                    "stmt": {"sql": "COMMIT", "want_rows": False},
                }
            )
            steps.append(
                {
                    "condition": {
                        "type": "not",
                        "cond": {"type": "ok", "step": commit_step},
                    },
                    "stmt": {"sql": "ROLLBACK", "want_rows": False},
                }
            )

            payload = json.dumps(
                {
                    "baton": None,
                    "requests": [
                        {"type": "batch", "batch": {"steps": steps}},
                        {"type": "close"},
                    ],
                },
                ensure_ascii=False,
                separators=(",", ":"),
            ).encode("utf-8")

            data = self._post_pipeline(payload, retryable=False)
            raw_results = data.get("results")
            if not isinstance(raw_results, list) or not raw_results:
                raise RuntimeError("Turso pipeline response missing batch result")
            entry = raw_results[0]
            if not isinstance(entry, dict) or entry.get("type") != "ok":
                err_obj = entry.get("error", {}) if isinstance(entry, dict) else entry
                err_msg = (
                    err_obj.get("message")
                    if isinstance(err_obj, dict) and err_obj.get("message")
                    else str(err_obj)
                )
                raise RuntimeError(f"Turso batch error: {err_msg}")

            resp = entry.get("response", {})
            batch_res = resp.get("result", {}) if isinstance(resp, dict) else {}
            step_results = batch_res.get("step_results")
            step_errors = batch_res.get("step_errors")
            if (
                not isinstance(step_results, list)
                or not isinstance(step_errors, list)
                or len(step_results) < commit_step + 1
                or len(step_errors) < commit_step + 1
            ):
                raise RuntimeError("Turso batch response missing step results")

            def _fmt_err(err_obj: Any) -> str:
                if isinstance(err_obj, dict) and err_obj.get("message"):
                    return str(err_obj["message"])
                return str(err_obj)

            if step_errors[0] is not None:
                raise RuntimeError(f"Turso SQL error (BEGIN): {_fmt_err(step_errors[0])}")

            parsed_rows: List[List[Dict[str, Any]]] = []
            for idx in range(len(statements)):
                s_idx = idx + 1
                if step_errors[s_idx] is not None:
                    raise RuntimeError(
                        f"Turso SQL error (stmt #{idx}): {_fmt_err(step_errors[s_idx])}"
                    )
                s_res = step_results[s_idx]
                if not isinstance(s_res, dict):
                    raise RuntimeError(f"Turso SQL error (stmt #{idx}): step did not execute")
                parsed_rows.append(self._parse_stmt_result(s_res))

            if step_errors[commit_step] is not None:
                raise RuntimeError(
                    f"Turso SQL error (COMMIT): {_fmt_err(step_errors[commit_step])}"
                )
            return parsed_rows

        requests: List[Dict[str, Any]] = [
            {"type": "execute", "stmt": self._build_stmt_obj(sql, params)}
            for sql, params in statements
        ]
        requests.append({"type": "close"})

        payload = json.dumps(
            {"baton": None, "requests": requests},
            ensure_ascii=False,
            separators=(",", ":"),
        ).encode("utf-8")

        data = self._post_pipeline(payload, retryable=not write)
        raw_results = data.get("results")
        if not isinstance(raw_results, list) or len(raw_results) < len(statements):
            raise RuntimeError("Turso pipeline response missing results")

        parsed_rows = []
        for idx in range(len(statements)):
            entry = raw_results[idx]
            if not isinstance(entry, dict):
                raise RuntimeError(f"Turso malformed result entry at #{idx}")
            if entry.get("type") != "ok":
                err_obj = entry.get("error", {})
                err_msg = (
                    err_obj.get("message")
                    if isinstance(err_obj, dict) and err_obj.get("message")
                    else str(err_obj)
                )
                raise RuntimeError(f"Turso SQL error (stmt #{idx}): {err_msg}")

            resp = entry.get("response", {})
            res = resp.get("result", {}) if isinstance(resp, dict) else {}
            parsed_rows.append(self._parse_stmt_result(res))

        return parsed_rows

    def get_size_bytes(self) -> Optional[int]:
        return None

    def close(self) -> None:
        return None


class TKADDStorage:
    def __init__(
        self,
        db_path: Path,
        turso_url: str = "",
        turso_auth_token: str = "",
        turso_timeout: float = 10.0,
    ) -> None:
        self.db_path = Path(db_path)
        self._write_lock = threading.Lock()

        clean_url = (turso_url or "").strip()
        clean_token = (turso_auth_token or "").strip()
        if clean_url and clean_token:
            self._backend: _SQLiteBackend | _TursoHTTPBackend = _TursoHTTPBackend(
                clean_url, clean_token, timeout=turso_timeout
            )
            log.info("Storage backend: Turso Cloud SQLite (%s)", self._backend.db_label)
        else:
            if clean_url and not clean_token:
                log.warning(
                    "TURSO_DATABASE_URL is set without TURSO_AUTH_TOKEN; "
                    "falling back to local SQLite (%s)",
                    self.db_path,
                )
            elif clean_token and not clean_url:
                log.warning(
                    "TURSO_AUTH_TOKEN is set without TURSO_DATABASE_URL; "
                    "falling back to local SQLite (%s)",
                    self.db_path,
                )
            self._backend = _SQLiteBackend(self.db_path)

        self.backend_name = self._backend.backend_name
        self.db_label = self._backend.db_label
        self._init_schema()

    def _init_schema(self) -> None:
        statements: List[Statement] = [
            (
                """
                CREATE TABLE IF NOT EXISTS telemetry (
                    id           INTEGER PRIMARY KEY AUTOINCREMENT,
                    received_at  TEXT    NOT NULL,
                    received_ts  REAL    NOT NULL,
                    device_id    TEXT    NOT NULL,
                    mode         TEXT,
                    seq          INTEGER,
                    t_s          INTEGER,
                    delta_s      REAL,
                    temp_c       REAL,
                    rh           REAL,
                    press_hpa    REAL,
                    dew_c        REAL,
                    ah_gm3       REAL,
                    alt_m        REAL,
                    vpd_kpa      REAL,
                    trend        TEXT,
                    ev           INTEGER DEFAULT 0,
                    err          INTEGER DEFAULT 0,
                    rssi         INTEGER,
                    vbat_mv      INTEGER,
                    soc          INTEGER,
                    bat_valid    INTEGER DEFAULT 0,
                    crop         TEXT,
                    interval_ms  INTEGER
                );
                """,
                (),
            ),
            (
                """
                CREATE INDEX IF NOT EXISTS idx_telemetry_dev_ts
                ON telemetry (device_id, received_ts DESC);
                """,
                (),
            ),
            (
                """
                CREATE INDEX IF NOT EXISTS idx_telemetry_dev_id
                ON telemetry (device_id, id DESC, received_ts, delta_s);
                """,
                (),
            ),
            (
                """
                CREATE TABLE IF NOT EXISTS device_stats (
                    device_id      TEXT    PRIMARY KEY,
                    total_samples  INTEGER NOT NULL DEFAULT 0
                );
                """,
                (),
            ),
            (
                """
                CREATE TABLE IF NOT EXISTS device_status (
                    device_id    TEXT PRIMARY KEY,
                    online       INTEGER NOT NULL DEFAULT 0,
                    mode         TEXT,
                    crop         TEXT,
                    interval_ms  INTEGER,
                    ip           TEXT,
                    rssi         INTEGER,
                    updated_at   TEXT    NOT NULL,
                    updated_ts   REAL    NOT NULL,
                    raw_json     TEXT
                );
                """,
                (),
            ),
            (
                """
                CREATE TABLE IF NOT EXISTS cmd_log (
                    cmd_id        TEXT PRIMARY KEY,
                    device_id     TEXT NOT NULL,
                    sent_at       TEXT NOT NULL,
                    sent_ts       REAL NOT NULL,
                    payload_json  TEXT NOT NULL,
                    status        TEXT NOT NULL,
                    ack_at        TEXT,
                    rtt_ms        REAL,
                    ack_msg       TEXT,
                    ack_json      TEXT
                );
                """,
                (),
            ),
            (
                """
                CREATE INDEX IF NOT EXISTS idx_cmd_log_dev_ts
                ON cmd_log (device_id, sent_ts DESC);
                """,
                (),
            ),
            (
                # One-time backfill for existing V2.2 databases; O(1) short-circuit once populated
                """
                INSERT OR IGNORE INTO device_stats (device_id, total_samples)
                SELECT device_id, COUNT(*)
                FROM telemetry
                WHERE NOT EXISTS (SELECT 1 FROM device_stats)
                GROUP BY device_id;
                """,
                (),
            ),
        ]
        with self._write_lock:
            self._backend.execute_batch(statements, write=True)

    def close(self) -> None:
        self._backend.close()

    def insert_telemetry(
        self, device_id: str, payload: Dict[str, Any], received_ts: float | None = None
    ) -> Dict[str, Any]:
        ts = received_ts if received_ts is not None else time.time()
        ts_iso = iso_now(ts)
        temp_c = _opt_float(payload.get("t"))
        rh = _opt_float(payload.get("rh"))
        vpd_kpa = calc_vpd_kpa(temp_c, rh)

        # Single atomic batch: insert telemetry (O(1) delta_s via idx_telemetry_dev_id)
        # + increment device_stats + upsert device_status
        statements: List[Statement] = [
            (
                """
                INSERT INTO telemetry (
                    received_at, received_ts, device_id, mode, seq, t_s, delta_s,
                    temp_c, rh, press_hpa, dew_c, ah_gm3, alt_m, vpd_kpa,
                    trend, ev, err, rssi, vbat_mv, soc, bat_valid, crop, interval_ms
                ) VALUES (
                    ?, ?, ?, ?, ?, ?,
                    (SELECT MAX(0.0, ROUND(? - received_ts, 2)) FROM telemetry WHERE device_id = ? ORDER BY id DESC LIMIT 1),
                    ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?
                )
                RETURNING delta_s
                """,
                (
                    ts_iso,
                    ts,
                    device_id,
                    payload.get("mode"),
                    _opt_int(payload.get("seq")),
                    _opt_int(payload.get("t_s")),
                    ts,
                    device_id,
                    temp_c,
                    rh,
                    _opt_float(payload.get("p")),
                    _opt_float(payload.get("dew")),
                    _opt_float(payload.get("ah")),
                    _opt_float(payload.get("alt")),
                    vpd_kpa,
                    payload.get("trend"),
                    _safe_int(payload.get("ev"), 0),
                    _safe_int(payload.get("err"), 0),
                    _opt_int(payload.get("rssi")),
                    _opt_int(payload.get("vbat_mv")),
                    _opt_int(payload.get("soc")),
                    _safe_int(payload.get("bat_valid"), 0),
                    payload.get("crop"),
                    _opt_int(payload.get("interval_ms")),
                ),
            ),
            (
                """
                INSERT INTO device_stats (device_id, total_samples)
                VALUES (?, 1)
                ON CONFLICT(device_id) DO UPDATE SET
                    total_samples = total_samples + 1
                """,
                (device_id,),
            ),
            (
                # Keep device_status online/rssi fresh without letting stale in-flight telemetry
                # overwrite a freshly ACKed crop or interval_ms from status/ack.
                """
                INSERT INTO device_status (
                    device_id, online, mode, crop, interval_ms, ip, rssi, updated_at, updated_ts, raw_json
                ) VALUES (?, 1, ?, ?, ?, NULL, ?, ?, ?, NULL)
                ON CONFLICT(device_id) DO UPDATE SET
                    online = 1,
                    mode = COALESCE(excluded.mode, device_status.mode),
                    crop = COALESCE(device_status.crop, excluded.crop),
                    interval_ms = COALESCE(device_status.interval_ms, excluded.interval_ms),
                    rssi = COALESCE(excluded.rssi, device_status.rssi),
                    updated_at = excluded.updated_at,
                    updated_ts = excluded.updated_ts
                """,
                (
                    device_id,
                    payload.get("mode"),
                    payload.get("crop"),
                    _opt_int(payload.get("interval_ms")),
                    _opt_int(payload.get("rssi")),
                    ts_iso,
                    ts,
                ),
            ),
        ]

        with self._write_lock:
            res = self._backend.execute_batch(statements, write=True)

        ret_rows = res[0]
        raw_delta = ret_rows[0]["delta_s"] if ret_rows else None
        delta_s = round(float(raw_delta), 2) if raw_delta is not None else None

        return {
            "received_at": ts_iso,
            "received_ts": ts,
            "delta_s": delta_s,
            "vpd_kpa": vpd_kpa,
        }

    def upsert_status(
        self, device_id: str, payload: Dict[str, Any], updated_ts: float | None = None
    ) -> None:
        ts = updated_ts if updated_ts is not None else time.time()
        ts_iso = iso_now(ts)
        online = 1 if bool(payload.get("online", False)) else 0
        raw_json = json.dumps(payload, ensure_ascii=False, separators=(",", ":"))

        if online == 0:
            # LWT offline message carries only {"id":..., "online":false}; preserve last known metadata
            stmt: Statement = (
                """
                INSERT INTO device_status (
                    device_id, online, updated_at, updated_ts, raw_json
                ) VALUES (?, 0, ?, ?, ?)
                ON CONFLICT(device_id) DO UPDATE SET
                    online = 0,
                    updated_at = excluded.updated_at,
                    updated_ts = excluded.updated_ts,
                    raw_json = excluded.raw_json
                """,
                (device_id, ts_iso, ts, raw_json),
            )
        else:
            stmt = (
                """
                INSERT INTO device_status (
                    device_id, online, mode, crop, interval_ms, ip, rssi,
                    updated_at, updated_ts, raw_json
                ) VALUES (?, 1, ?, ?, ?, ?, ?, ?, ?, ?)
                ON CONFLICT(device_id) DO UPDATE SET
                    online = 1,
                    mode = COALESCE(excluded.mode, device_status.mode),
                    crop = COALESCE(excluded.crop, device_status.crop),
                    interval_ms = COALESCE(excluded.interval_ms, device_status.interval_ms),
                    ip = COALESCE(excluded.ip, device_status.ip),
                    rssi = COALESCE(excluded.rssi, device_status.rssi),
                    updated_at = excluded.updated_at,
                    updated_ts = excluded.updated_ts,
                    raw_json = excluded.raw_json
                """,
                (
                    device_id,
                    payload.get("mode"),
                    payload.get("crop"),
                    payload.get("interval_ms"),
                    payload.get("ip"),
                    payload.get("rssi"),
                    ts_iso,
                    ts,
                    raw_json,
                ),
            )

        with self._write_lock:
            self._backend.execute_batch([stmt], write=True)

    def record_cmd_sent(
        self,
        cmd_id: str,
        device_id: str,
        payload: Dict[str, Any],
        sent_ts: float | None = None,
    ) -> None:
        ts = sent_ts if sent_ts is not None else time.time()
        ts_iso = iso_now(ts)
        payload_json = json.dumps(payload, ensure_ascii=False, separators=(",", ":"))
        stmt: Statement = (
            """
            INSERT OR REPLACE INTO cmd_log (
                cmd_id, device_id, sent_at, sent_ts, payload_json, status
            ) VALUES (?, ?, ?, ?, ?, 'PENDING')
            """,
            (cmd_id, device_id, ts_iso, ts, payload_json),
        )
        with self._write_lock:
            self._backend.execute_batch([stmt], write=True)

    def record_cmd_ack(
        self,
        device_id: str,
        ack_payload: Dict[str, Any],
        ack_ts: float | None = None,
    ) -> Optional[float]:
        ts = ack_ts if ack_ts is not None else time.time()
        ts_iso = iso_now(ts)
        cmd_id = str(ack_payload.get("cmd_id", "none"))
        ok = bool(ack_payload.get("ok", False))
        status = "ACK_OK" if ok else "ACK_ERR"
        ack_msg = str(ack_payload.get("msg", ""))
        ack_json = json.dumps(ack_payload, ensure_ascii=False, separators=(",", ":"))

        with self._write_lock:
            found = self._backend.execute_batch(
                [("SELECT sent_ts FROM cmd_log WHERE cmd_id = ?", (cmd_id,))],
                write=False,
            )[0]
            write_stmts: List[Statement] = []
            if found:
                rtt_ms: Optional[float] = round(
                    max(0.0, (ts - float(found[0]["sent_ts"])) * 1000.0), 1
                )
                write_stmts.append(
                    (
                        """
                        UPDATE cmd_log
                        SET status = ?, ack_at = ?, rtt_ms = ?, ack_msg = ?, ack_json = ?
                        WHERE cmd_id = ?
                        """,
                        (status, ts_iso, rtt_ms, ack_msg, ack_json, cmd_id),
                    )
                )
            else:
                # Command initiated outside dashboard (e.g., CLI mosquitto_pub)
                rtt_ms = None
                synthetic_id = f"{cmd_id}@{int(ts * 1000)}" if cmd_id == "none" else cmd_id
                write_stmts.append(
                    (
                        """
                        INSERT OR REPLACE INTO cmd_log (
                            cmd_id, device_id, sent_at, sent_ts, payload_json,
                            status, ack_at, rtt_ms, ack_msg, ack_json
                        ) VALUES (?, ?, ?, ?, '(external)', ?, ?, NULL, ?, ?)
                        """,
                        (synthetic_id, device_id, ts_iso, ts, status, ts_iso, ack_msg, ack_json),
                    )
                )

            # Immediately sync authoritative crop/interval_ms from successful ACK into device_status
            if ok and (ack_payload.get("crop") or ack_payload.get("interval_ms")):
                write_stmts.append(
                    (
                        """
                        INSERT INTO device_status (
                            device_id, online, crop, interval_ms, updated_at, updated_ts
                        ) VALUES (?, 1, ?, ?, ?, ?)
                        ON CONFLICT(device_id) DO UPDATE SET
                            online = 1,
                            crop = COALESCE(excluded.crop, device_status.crop),
                            interval_ms = COALESCE(excluded.interval_ms, device_status.interval_ms),
                            updated_at = excluded.updated_at,
                            updated_ts = excluded.updated_ts
                        """,
                        (
                            device_id,
                            ack_payload.get("crop"),
                            ack_payload.get("interval_ms"),
                            ts_iso,
                            ts,
                        ),
                    )
                )

            self._backend.execute_batch(write_stmts, write=True)
            return rtt_ms

    def mark_cmd_timeout(self, cmd_id: str) -> None:
        with self._write_lock:
            self._backend.execute_batch(
                [
                    (
                        "UPDATE cmd_log SET status = 'TIMEOUT' WHERE cmd_id = ? AND status = 'PENDING'",
                        (cmd_id,),
                    )
                ],
                write=True,
            )

    _DISTINCT_DEVICES_SQL = """
        WITH RECURSIVE tel_dev(d) AS (
            SELECT MIN(device_id) FROM telemetry
            UNION ALL
            SELECT (SELECT MIN(device_id) FROM telemetry WHERE device_id > tel_dev.d)
            FROM tel_dev WHERE tel_dev.d IS NOT NULL
        )
        SELECT device_id FROM (
            SELECT device_id FROM device_status
            UNION
            SELECT d AS device_id FROM tel_dev WHERE d IS NOT NULL
        ) ORDER BY device_id ASC
    """

    def list_devices(self, default_device: str) -> List[str]:
        rows = self._backend.execute_batch(
            [(self._DISTINCT_DEVICES_SQL, ())],
            write=False,
        )[0]
        devices = [str(r["device_id"]) for r in rows]
        if default_device and default_device not in devices:
            devices.insert(0, default_device)
        return devices

    def get_overview(self, device_id: str, default_device: str) -> Dict[str, Any]:
        now = time.time()
        # Execute all 6 overview queries in ONE round-trip using O(1) indexed lookups
        res = self._backend.execute_batch(
            [
                (self._DISTINCT_DEVICES_SQL, ()),
                ("SELECT * FROM device_status WHERE device_id = ?", (device_id,)),
                (
                    "SELECT * FROM telemetry WHERE device_id = ? ORDER BY id DESC LIMIT 1",
                    (device_id,),
                ),
                (
                    "SELECT total_samples AS c FROM device_stats WHERE device_id = ?",
                    (device_id,),
                ),
                (
                    "SELECT COUNT(*) AS c FROM telemetry WHERE device_id = ? AND received_ts >= ?",
                    (device_id, now - 3600.0),
                ),
                (
                    """
                    SELECT delta_s FROM telemetry
                    WHERE device_id = ? AND delta_s IS NOT NULL
                    ORDER BY id DESC LIMIT 5
                    """,
                    (device_id,),
                ),
            ],
            write=False,
        )

        devices = [str(r["device_id"]) for r in res[0]]
        if default_device and default_device not in devices:
            devices.insert(0, default_device)

        status = res[1][0] if res[1] else None
        latest = res[2][0] if res[2] else None
        total_count = int(res[3][0]["c"]) if res[3] else 0
        last_1h = int(res[4][0]["c"]) if res[4] else 0
        deltas = [float(r["delta_s"]) for r in res[5]]
        avg_delta_s = round(sum(deltas) / len(deltas), 2) if deltas else None
        age_s = round(max(0.0, now - float(latest["received_ts"])), 1) if latest else None

        return {
            "device_id": device_id,
            "devices": devices,
            "status": status,
            "latest": latest,
            "age_s": age_s,
            "total_samples": total_count,
            "samples_last_1h": last_1h,
            "avg_delta_s": avg_delta_s,
            "db_backend": self.backend_name,
            "db_size_bytes": self._backend.get_size_bytes(),
        }

    def get_history(
        self, device_id: str, minutes: int = 15, limit: int = 300
    ) -> List[Dict[str, Any]]:
        limit = max(10, min(int(limit), 2000))
        if minutes > 0:
            since_ts = time.time() - (minutes * 60.0)
            stmt: Statement = (
                """
                SELECT received_at, received_ts, seq, delta_s,
                       temp_c, rh, press_hpa, dew_c, ah_gm3, vpd_kpa,
                       rssi, vbat_mv, soc, mode, crop
                FROM telemetry
                WHERE device_id = ? AND received_ts >= ?
                ORDER BY received_ts ASC
                """,
                (device_id, since_ts),
            )
            points = self._backend.execute_batch([stmt], write=False)[0]
        else:
            stmt = (
                """
                SELECT id, received_at, received_ts, seq, delta_s,
                       temp_c, rh, press_hpa, dew_c, ah_gm3, vpd_kpa,
                       rssi, vbat_mv, soc, mode, crop
                FROM telemetry
                WHERE device_id = ?
                ORDER BY id DESC LIMIT ?
                """,
                (device_id, limit),
            )
            points = self._backend.execute_batch([stmt], write=False)[0]
            points.reverse()

        if len(points) > limit:
            # Uniformly downsample while always preserving first and latest point
            step = (len(points) - 1) / float(limit - 1)
            points = [points[int(round(i * step))] for i in range(limit)]
        return points

    def get_commands(self, device_id: str, limit: int = 20) -> List[Dict[str, Any]]:
        limit = max(1, min(int(limit), 100))
        return self._backend.execute_batch(
            [
                (
                    """
                    SELECT cmd_id, device_id, sent_at, payload_json,
                           status, ack_at, rtt_ms, ack_msg
                    FROM cmd_log
                    WHERE device_id = ?
                    ORDER BY sent_ts DESC
                    LIMIT ?
                    """,
                    (device_id, limit),
                )
            ],
            write=False,
        )[0]

    def export_csv_text(self, device_id: str, minutes: int = 0) -> str:
        col_sql = ", ".join(CSV_COLUMNS)
        if minutes > 0:
            since_ts = time.time() - (minutes * 60.0)
            stmt: Statement = (
                f"""
                SELECT {col_sql} FROM telemetry
                WHERE device_id = ? AND received_ts >= ?
                ORDER BY received_ts ASC
                """,
                (device_id, since_ts),
            )
        else:
            stmt = (
                f"""
                SELECT {col_sql} FROM telemetry
                WHERE device_id = ?
                ORDER BY id ASC
                """,
                (device_id,),
            )

        rows = self._backend.execute_batch([stmt], write=False)[0]
        buf = io.StringIO()
        writer = csv.writer(buf)
        writer.writerow(CSV_COLUMNS)
        for r in rows:
            writer.writerow([r[c] for c in CSV_COLUMNS])
        return buf.getvalue()
