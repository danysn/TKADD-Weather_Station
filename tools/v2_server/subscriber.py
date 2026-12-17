"""MQTT Subscriber & 2-Way Command Dispatcher for TKADD V2.2+ (LAN & V2.3 Cloud TLS)."""

from __future__ import annotations

import json
import logging
import os
import signal
import ssl
import threading
import time
from typing import Any, Dict, Tuple

import paho.mqtt.client as mqtt

from config import CROP_PROFILES, ServerConfig, parse_config
from storage import TKADDStorage

log = logging.getLogger("tkadd.subscriber")


def _fmt_num(val: Any) -> str:
    if val is None or isinstance(val, bool):
        return "-"
    try:
        return f"{float(val):.2f}"
    except (TypeError, ValueError):
        return "-"


class TKADDSubscriber:
    def __init__(self, cfg: ServerConfig, storage: TKADDStorage) -> None:
        self.cfg = cfg
        self.storage = storage
        self.connected = False
        self.last_error: str | None = None
        self._cmd_seq = 0
        self._pending_lock = threading.Lock()
        self._pending_acks: Dict[str, Tuple[threading.Event, Dict[str, Any]]] = {}

        client_id = f"tkadd-sub-{os.getpid()}-{int(time.time()) % 10000}"
        self._client = mqtt.Client(
            callback_api_version=mqtt.CallbackAPIVersion.VERSION2,
            client_id=client_id,
            protocol=mqtt.MQTTv311,
        )
        self._client.reconnect_delay_set(min_delay=1, max_delay=15)

        if cfg.mqtt_username:
            self._client.username_pw_set(cfg.mqtt_username, cfg.mqtt_password)

        if cfg.mqtt_tls:
            if cfg.mqtt_ca_cert:
                self._client.tls_set(ca_certs=cfg.mqtt_ca_cert, tls_version=ssl.PROTOCOL_TLS_CLIENT)
            else:
                self._client.tls_set(tls_version=ssl.PROTOCOL_TLS_CLIENT)

        self._client.on_connect = self._on_connect
        self._client.on_disconnect = self._on_disconnect
        self._client.on_message = self._on_message

    def _on_connect(
        self,
        client: mqtt.Client,
        userdata: Any,
        flags: mqtt.ConnectFlags,
        reason_code: mqtt.ReasonCode,
        properties: Any,
    ) -> None:
        if reason_code.is_failure:
            self.connected = False
            self.last_error = f"Connect refused: {reason_code}"
            log.error("MQTT connect failed: %s", reason_code)
            return

        self.connected = True
        self.last_error = None
        prefix = self.cfg.topic_prefix
        topics = [
            (f"{prefix}/+/telemetry", 1),
            (f"{prefix}/+/status", 1),
            (f"{prefix}/+/ack", 1),
        ]
        client.subscribe(topics)
        log.info(
            "Connected to MQTT broker %s:%d (tls=%s) | subscribed %s/+/{telemetry,status,ack}",
            self.cfg.mqtt_host,
            self.cfg.mqtt_port,
            "ON" if self.cfg.mqtt_tls else "OFF",
            prefix,
        )

    def _on_disconnect(
        self,
        client: mqtt.Client,
        userdata: Any,
        disconnect_flags: mqtt.DisconnectFlags,
        reason_code: mqtt.ReasonCode,
        properties: Any,
    ) -> None:
        self.connected = False
        if reason_code.is_failure:
            self.last_error = f"Disconnected: {reason_code}"
            log.warning("MQTT disconnected (%s); auto-reconnecting...", reason_code)
        else:
            log.info("MQTT disconnected cleanly")

    def _on_message(
        self,
        client: mqtt.Client,
        userdata: Any,
        msg: mqtt.MQTTMessage,
    ) -> None:
        now = time.time()
        parts = msg.topic.split("/")
        if len(parts) < 3 or parts[0] != self.cfg.topic_prefix:
            return
        device_id = parts[1]
        kind = parts[2]

        raw_text = msg.payload.decode("utf-8", errors="replace").strip()
        if not raw_text:
            return

        try:
            data = json.loads(raw_text)
            if not isinstance(data, dict):
                raise ValueError("JSON payload must be an object")
        except Exception as exc:
            log.warning("Invalid JSON on %s: %s (%s)", msg.topic, exc, raw_text[:120])
            return

        if kind == "telemetry":
            try:
                meta = self.storage.insert_telemetry(device_id, data, received_ts=now)
            except Exception as exc:
                log.error("[TEL] Failed to persist telemetry for %s: %s", device_id, exc)
                return
            log.info(
                "[TEL] %s seq=%s dt=%ss T=%sC RH=%s%% P=%shPa VPD=%skPa crop=%s",
                device_id,
                data.get("seq"),
                meta["delta_s"] if meta["delta_s"] is not None else "-",
                _fmt_num(data.get("t")),
                _fmt_num(data.get("rh")),
                _fmt_num(data.get("p")),
                meta["vpd_kpa"] if meta["vpd_kpa"] is not None else "-",
                data.get("crop"),
            )
        elif kind == "status":
            try:
                self.storage.upsert_status(device_id, data, updated_ts=now)
            except Exception as exc:
                log.error("[STATUS] Failed to persist status for %s: %s", device_id, exc)
                return
            log.info(
                "[STATUS] %s online=%s mode=%s crop=%s interval=%sms ip=%s",
                device_id,
                data.get("online"),
                data.get("mode"),
                data.get("crop"),
                data.get("interval_ms"),
                data.get("ip"),
            )
        elif kind == "ack":
            try:
                rtt_ms = self.storage.record_cmd_ack(device_id, data, ack_ts=now)
            except Exception as exc:
                log.error("[ACK] Failed to persist ACK for %s: %s", device_id, exc)
                rtt_ms = None
            cmd_id = str(data.get("cmd_id", "none"))
            log.info(
                "[ACK] %s cmd_id=%s ok=%s msg=%s rtt=%sms",
                device_id,
                cmd_id,
                data.get("ok"),
                data.get("msg"),
                rtt_ms if rtt_ms is not None else "-",
            )
            with self._pending_lock:
                waiter = self._pending_acks.get(cmd_id)
                if waiter is not None:
                    ev, holder = waiter
                    holder["ack"] = data
                    holder["rtt_ms"] = rtt_ms
                    ev.set()

    def start(self) -> None:
        self._client.connect_async(self.cfg.mqtt_host, self.cfg.mqtt_port, keepalive=30)
        self._client.loop_start()

    def stop(self) -> None:
        self._client.loop_stop()
        try:
            self._client.disconnect()
        except Exception:
            pass

    def send_command(
        self,
        device_id: str,
        cmd_fields: Dict[str, Any],
        wait_ack_s: float = 5.0,
    ) -> Dict[str, Any]:
        if not self.connected:
            return {"ok": False, "error": "Subscriber chưa kết nối tới MQTT Broker"}

        # Sanitize and build command payload matching ESP32 mqtt_app.c schema
        payload: Dict[str, Any] = {}
        with self._pending_lock:
            self._cmd_seq += 1
            cmd_id = str(cmd_fields.get("cmd_id") or f"web-{int(time.time()) % 10000}-{self._cmd_seq}")
        payload["cmd_id"] = cmd_id

        if "crop" in cmd_fields and cmd_fields["crop"] is not None:
            crop = str(cmd_fields["crop"]).strip().lower()
            if not cmd_fields.get("allow_invalid") and crop not in CROP_PROFILES:
                return {"ok": False, "error": f"Hồ sơ cây trồng không hợp lệ: {crop}"}
            payload["crop"] = crop

        if "interval_ms" in cmd_fields and cmd_fields["interval_ms"] is not None:
            raw_int = cmd_fields["interval_ms"]
            if isinstance(raw_int, bool):
                return {"ok": False, "error": "Chu kỳ interval_ms phải là số nguyên (1000..60000 ms)"}
            try:
                interval_ms = int(raw_int)
            except (TypeError, ValueError):
                return {"ok": False, "error": "Chu kỳ interval_ms phải là số nguyên (1000..60000 ms)"}
            if not cmd_fields.get("allow_invalid") and not (1000 <= interval_ms <= 60000):
                return {"ok": False, "error": "Chu kỳ interval_ms phải nằm trong 1000..60000 ms"}
            payload["interval_ms"] = interval_ms

        if cmd_fields.get("measure_now"):
            payload["measure_now"] = True

        if cmd_fields.get("ping"):
            payload["ping"] = True

        if len(payload) == 1:
            return {"ok": False, "error": "Chưa có trường lệnh hợp lệ (crop, interval_ms, measure_now, ping)"}

        ev = threading.Event()
        holder: Dict[str, Any] = {}
        with self._pending_lock:
            self._pending_acks[cmd_id] = (ev, holder)

        topic = f"{self.cfg.topic_prefix}/{device_id}/cmd"
        body = json.dumps(payload, ensure_ascii=False, separators=(",", ":"))
        try:
            self.storage.record_cmd_sent(cmd_id, device_id, payload)
        except Exception as exc:
            log.warning("[CMD] Failed to log cmd_sent (%s): %s", cmd_id, exc)

        try:
            pub_info = self._client.publish(topic, body, qos=1, retain=False)
            pub_info.wait_for_publish(timeout=2.0)
            log.info("[CMD ->] %s: %s", topic, body)

            acked = ev.wait(timeout=max(0.5, float(wait_ack_s)))
            if acked:
                ack_data = holder.get("ack", {})
                return {
                    "ok": bool(ack_data.get("ok", False)),
                    "acked": True,
                    "cmd_id": cmd_id,
                    "sent": payload,
                    "ack": ack_data,
                    "rtt_ms": holder.get("rtt_ms"),
                }

            try:
                self.storage.mark_cmd_timeout(cmd_id)
            except Exception as exc:
                log.warning("[CMD] Failed to mark timeout (%s): %s", cmd_id, exc)
            return {
                "ok": False,
                "acked": False,
                "cmd_id": cmd_id,
                "sent": payload,
                "error": f"Hết thời gian chờ ACK ({wait_ack_s:.1f}s) — kiểm tra ESP32 đang online?",
            }
        finally:
            with self._pending_lock:
                self._pending_acks.pop(cmd_id, None)


def main() -> None:
    """Standalone Subscriber runner (no HTTP dashboard)."""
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
    sub = TKADDSubscriber(cfg, storage)
    stop_event = threading.Event()

    def _handle_sig(signum: int, frame: Any) -> None:
        stop_event.set()

    signal.signal(signal.SIGINT, _handle_sig)
    signal.signal(signal.SIGTERM, _handle_sig)

    log.info(
        "Starting standalone TKADD Subscriber | Backend=%s (%s)",
        storage.backend_name.upper(),
        storage.db_label,
    )
    sub.start()
    try:
        while not stop_event.is_set():
            stop_event.wait(0.5)
    finally:
        sub.stop()
        storage.close()
        log.info("Standalone Subscriber stopped cleanly")


if __name__ == "__main__":
    main()
