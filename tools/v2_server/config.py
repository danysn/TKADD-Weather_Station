"""Configuration and shared crop profile thresholds for TKADD V2.2+ Server."""

from __future__ import annotations

import argparse
import os
from dataclasses import dataclass
from pathlib import Path
from typing import Dict, Any

BASE_DIR = Path(__file__).resolve().parent
DEFAULT_DB_PATH = BASE_DIR / "data" / "tkadd.db"
DEFAULT_EMQX_CA_PATH = BASE_DIR / "certs" / "emqxsl_ca.pem"
DEFAULT_CLOUD_ENV_PATH = BASE_DIR / ".env.cloud"

# Synchronized 1-to-1 with components/sensor_types/include/crop_profile.h
CROP_PROFILES: Dict[str, Dict[str, Any]] = {
    "melon": {
        "key": "melon",
        "name": "Dưa lưới",
        "compat": "Tương thích: Cao (Nhiệt đới)",
        "t": [24.0, 34.0, 20.0, 38.0],
        "rh": [60.0, 85.0, 50.0, 92.0],
        "p": [1000.0, 1025.0, 990.0, 1035.0],
        "dew": [2.5, 1.5],
        "ah": [14.0, 32.0, 10.0, 36.0],
        "vpd": [0.4, 1.4, 0.2, 1.8],
    },
    "strawberry": {
        "key": "strawberry",
        "name": "Dâu tây",
        "compat": "Tương thích: Yếu (Ôn đới)",
        "t": [16.0, 24.0, 12.0, 28.0],
        "rh": [60.0, 75.0, 50.0, 85.0],
        "p": [1000.0, 1025.0, 990.0, 1035.0],
        "dew": [4.0, 2.0],
        "ah": [8.0, 16.0, 6.0, 20.0],
        "vpd": [0.5, 1.2, 0.3, 1.6],
    },
    "vanilla": {
        "key": "vanilla",
        "name": "Vani",
        "compat": "Tương thích: Kém (Siêu ẩm)",
        "t": [24.0, 35.0, 20.0, 38.0],
        "rh": [85.0, 95.0, 75.0, 98.0],
        "p": [1000.0, 1025.0, 990.0, 1035.0],
        "dew": [1.0, 0.5],
        "ah": [26.0, 38.0, 20.0, 42.0],
        "vpd": [0.2, 0.8, 0.1, 1.2],
    },
}


@dataclass
class ServerConfig:
    mqtt_host: str = "127.0.0.1"
    mqtt_port: int = 1883
    mqtt_tls: bool = False
    mqtt_ca_cert: str | None = None
    mqtt_username: str = ""
    mqtt_password: str = ""
    topic_prefix: str = "tkadd"
    default_device: str = "tkadd-node1"
    db_path: Path = DEFAULT_DB_PATH
    turso_url: str = ""
    turso_auth_token: str = ""
    http_host: str = "0.0.0.0"
    http_port: int = 8080
    dashboard_pin: str = ""
    session_ttl_min: int = 60


def _load_env_file(path: Path) -> Dict[str, str]:
    values: Dict[str, str] = {}
    if not path.exists():
        raise FileNotFoundError(
            f"Không tìm thấy tệp cấu hình Cloud: {path}\n"
            f"Hãy tạo bằng lệnh: cp {BASE_DIR / '.env.cloud.example'} {path}"
        )
    for raw_line in path.read_text(encoding="utf-8").splitlines():
        line = raw_line.strip()
        if not line or line.startswith("#") or "=" not in line:
            continue
        k, v = line.split("=", 1)
        k = k.strip()
        v = v.strip()
        if len(v) >= 2 and ((v[0] == '"' and v[-1] == '"') or (v[0] == "'" and v[-1] == "'")):
            v = v[1:-1]
        if k:
            values[k] = v
    return values


def _env_get(env_map: Dict[str, str], name: str, default: str = "") -> str:
    if name in os.environ:
        return os.environ[name]
    return env_map.get(name, default)


def _env_bool(env_map: Dict[str, str], name: str, default: bool = False) -> bool:
    val = _env_get(env_map, name, "")
    if val == "":
        return default
    return val.strip().lower() in ("1", "true", "yes", "on")


def _env_int(env_map: Dict[str, str], name: str, default: int) -> int:
    val = _env_get(env_map, name, "").strip()
    if not val:
        return default
    return int(val)


def _default_http_port(env_map: Dict[str, str]) -> int:
    # Render and most Cloud PaaS inject PORT; prioritize it over TKADD_HTTP_PORT
    for candidate in (
        os.environ.get("PORT", "").strip(),
        _env_get(env_map, "TKADD_HTTP_PORT", "").strip(),
    ):
        if candidate:
            return int(candidate)
    return 8080


def parse_config(argv: list[str] | None = None) -> ServerConfig:
    # Pre-parse --cloud / --env-file so .env values act as defaults (CLI flags still override)
    pre = argparse.ArgumentParser(add_help=False)
    pre.add_argument("--cloud", action="store_true", default=False)
    pre.add_argument("--env-file", default=None)
    pre_args, _ = pre.parse_known_args(argv)

    env_map: Dict[str, str] = {}
    if pre_args.env_file:
        env_map = _load_env_file(Path(pre_args.env_file).expanduser())
    elif pre_args.cloud:
        if DEFAULT_CLOUD_ENV_PATH.exists():
            env_map = _load_env_file(DEFAULT_CLOUD_ENV_PATH)
        elif os.environ.get("TKADD_MQTT_HOST", "").strip():
            # Running on Cloud PaaS (e.g. Render) with Environment Variables and no .env.cloud file
            env_map = {
                "TKADD_MQTT_PORT": "8883",
                "TKADD_MQTT_TLS": "1",
                "TKADD_MQTT_CA_CERT": "emqx",
            }
        else:
            # Raise friendly FileNotFoundError with cp hint for local development
            env_map = _load_env_file(DEFAULT_CLOUD_ENV_PATH)

    parser = argparse.ArgumentParser(
        description="TKADD V2.2/V2.3 MQTT Subscriber (SQLite/Turso/CSV) & Dashboard Server"
    )
    parser.add_argument(
        "--cloud",
        action="store_true",
        default=False,
        help=f"Load EMQX Cloud TLS profile from {DEFAULT_CLOUD_ENV_PATH.name} (or env vars on Cloud)",
    )
    parser.add_argument(
        "--env-file",
        default=None,
        help="Path to custom .env profile file (e.g. .env.cloud)",
    )
    parser.add_argument(
        "--mqtt-host",
        default=_env_get(env_map, "TKADD_MQTT_HOST", "127.0.0.1").strip() or "127.0.0.1",
        help="MQTT broker host (default: 127.0.0.1 for LAN, *.emqxsl.com for Cloud)",
    )
    parser.add_argument(
        "--mqtt-port",
        type=int,
        default=_env_int(env_map, "TKADD_MQTT_PORT", 1883),
        help="MQTT broker port (1883 for LAN TCP, 8883 for V2.3 Cloud TLS)",
    )
    parser.add_argument(
        "--mqtt-tls",
        action="store_true",
        default=_env_bool(env_map, "TKADD_MQTT_TLS", False),
        help="Enable TLS for MQTT broker (V2.3 EMQX Cloud Serverless)",
    )
    parser.add_argument(
        "--mqtt-ca-cert",
        default=_env_get(env_map, "TKADD_MQTT_CA_CERT", "").strip() or None,
        help="CA cert PEM path, or 'emqx' to use bundled DigiCert EMQX Root CA",
    )
    parser.add_argument(
        "--mqtt-username",
        default=_env_get(env_map, "TKADD_MQTT_USERNAME", ""),
        help="MQTT username (optional for LAN, required for Cloud)",
    )
    parser.add_argument(
        "--mqtt-password",
        default=_env_get(env_map, "TKADD_MQTT_PASSWORD", ""),
        help="MQTT password (optional for LAN, required for Cloud)",
    )
    parser.add_argument(
        "--topic-prefix",
        default=_env_get(env_map, "TKADD_TOPIC_PREFIX", "tkadd"),
        help="MQTT root topic prefix (default: tkadd)",
    )
    parser.add_argument(
        "--device-id",
        default=_env_get(env_map, "TKADD_DEVICE_ID", "tkadd-node1"),
        help="Default ESP32 device ID shown on dashboard",
    )
    parser.add_argument(
        "--db",
        default=_env_get(env_map, "TKADD_DB_PATH", str(DEFAULT_DB_PATH)),
        help="Local SQLite database file path (fallback when Turso env vars are unset)",
    )
    parser.add_argument(
        "--turso-url",
        default=_env_get(env_map, "TURSO_DATABASE_URL", "").strip(),
        help="Turso Cloud SQLite URL (e.g. libsql://<db>.turso.io); requires --turso-auth-token",
    )
    parser.add_argument(
        "--turso-auth-token",
        default=_env_get(env_map, "TURSO_AUTH_TOKEN", "").strip(),
        help="Turso Cloud SQLite auth token (env: TURSO_AUTH_TOKEN)",
    )
    parser.add_argument(
        "--http-host",
        default=_env_get(env_map, "TKADD_HTTP_HOST", "0.0.0.0").strip() or "0.0.0.0",
        help="Dashboard HTTP bind address (default: 0.0.0.0; supports IPv4 and IPv6)",
    )
    parser.add_argument(
        "--http-port",
        type=int,
        default=_default_http_port(env_map),
        help="Dashboard HTTP port (auto-reads PORT env var on Render, else TKADD_HTTP_PORT or 8080)",
    )
    parser.add_argument(
        "--dashboard-pin",
        default=_env_get(env_map, "TKADD_DASHBOARD_PIN", "").strip(),
        help="Optional session PIN to lock the web dashboard (env: TKADD_DASHBOARD_PIN)",
    )
    parser.add_argument(
        "--session-ttl-min",
        type=int,
        default=_env_int(env_map, "TKADD_SESSION_TTL_MIN", 60),
        help="Idle session timeout in minutes when PIN is enabled (default: 60)",
    )
    args = parser.parse_args(argv)

    ca_cert = args.mqtt_ca_cert
    if ca_cert and ca_cert.strip().lower() == "emqx":
        ca_cert = str(DEFAULT_EMQX_CA_PATH)

    return ServerConfig(
        mqtt_host=args.mqtt_host,
        mqtt_port=args.mqtt_port,
        mqtt_tls=args.mqtt_tls,
        mqtt_ca_cert=ca_cert,
        mqtt_username=args.mqtt_username,
        mqtt_password=args.mqtt_password,
        topic_prefix=args.topic_prefix.strip("/"),
        default_device=args.device_id,
        db_path=Path(args.db).expanduser().resolve(),
        turso_url=args.turso_url.strip(),
        turso_auth_token=args.turso_auth_token.strip(),
        http_host=args.http_host,
        http_port=args.http_port,
        dashboard_pin=args.dashboard_pin.strip(),
        session_ttl_min=max(1, int(args.session_ttl_min)),
    )
