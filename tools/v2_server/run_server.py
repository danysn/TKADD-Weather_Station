#!/usr/bin/env python3
"""Unified launcher for TKADD V2.2: MQTT Subscriber (SQLite/CSV) + Dashboard Web."""

from __future__ import annotations

import logging
import signal
import threading
from typing import Any

from config import parse_config
from dashboard import create_dashboard_server
from storage import TKADDStorage
from subscriber import TKADDSubscriber

log = logging.getLogger("tkadd.server")


def main() -> None:
    logging.basicConfig(
        level=logging.INFO,
        format="%(asctime)s [%(levelname)s] %(name)s: %(message)s",
        datefmt="%H:%M:%S",
    )
    cfg = parse_config()
    storage = TKADDStorage(
        cfg.db_path,
        turso_url=cfg.turso_url,
        turso_auth_token=cfg.turso_auth_token,
    )
    subscriber = TKADDSubscriber(cfg, storage)
    httpd = create_dashboard_server(cfg, storage, subscriber)

    stop_once = threading.Event()

    def _shutdown(signum: int, frame: Any) -> None:
        if not stop_once.is_set():
            stop_once.set()
            log.info("Shutting down TKADD V2.3 server (signal %d)...", signum)
            threading.Thread(target=httpd.shutdown, daemon=True).start()

    signal.signal(signal.SIGINT, _shutdown)
    signal.signal(signal.SIGTERM, _shutdown)

    subscriber.start()
    log.info(
        "TKADD V2.3 Dashboard listening on http://%s:%d/  (health: /api/health)",
        cfg.http_host,
        cfg.http_port,
    )
    log.info(
        "Storage: %s (%s) | MQTT Broker: %s:%d (tls=%s) | PIN: %s",
        storage.backend_name.upper(),
        storage.db_label,
        cfg.mqtt_host,
        cfg.mqtt_port,
        "ON" if cfg.mqtt_tls else "OFF",
        f"ENABLED (ttl={cfg.session_ttl_min}m)" if cfg.dashboard_pin else "DISABLED",
    )

    try:
        httpd.serve_forever(poll_interval=0.5)
    finally:
        httpd.server_close()
        subscriber.stop()
        storage.close()
        log.info("TKADD V2.3 server stopped cleanly.")


if __name__ == "__main__":
    main()
