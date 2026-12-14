#!/usr/bin/env python3
"""
TKADD Phase 0 — 2-Hour Soak Test & CSV Data Logger (Pure Python stdlib, Linux)

Features:
- Reads ESP32-C3 USB Serial/JTAG (/dev/ttyACM0) at 115200 8N1 without pyserial.
- Prepends PC wall-clock timestamp & elapsed seconds to EVERY CSV sample and raw log line.
- Supports both CONFIG_TKADD_CSV_OUTPUT=y (recommended) and standard ESP_LOGI output.
- Detects & timestamps anomalies in real time:
  * Unexpected reboot / reset (boot banner, rst:, Guru Meditation, Brownout, seq/t_s drop)
  * I2C / sensor CRC errors
  * Wi-Fi disconnects & weak RSSI
  * Data gaps (> 5s between consecutive samples)
  * High chip die temperature (> 65 C)
  * USB serial disconnects (with automatic reconnect)
- Appends a comprehensive diagnostic statement ("BẢN SAO KÊ CHẨN ĐOÁN") directly to the
  end of the .log file and prints it to stdout upon completion or Ctrl+C.
"""

import argparse
import datetime
import errno
import os
import re
import select
import signal
import statistics
import sys
import termios
import time
from dataclasses import dataclass
from typing import List, Optional, Tuple


BAUD_MAP = {
    9600: termios.B9600,
    19200: termios.B19200,
    38400: termios.B38400,
    57600: termios.B57600,
    115200: termios.B115200,
    230400: termios.B230400,
    460800: termios.B460800,
    921600: termios.B921600,
}

ANSI_RE = re.compile(r"\x1b\[[0-9;]*[A-Za-z]")
BOOT_RE = re.compile(r"TKADD boot OK \| id=([^|]+) \| reset_reason=([A-Z0-9_]+) \((\d+)\)")
LOG_LINE_RE = re.compile(
    r"\[#(\d+)\s+t=(\d+)s\]\s+"
    r"Raw\(T=([-\d.]+)\s+RH=([-\d.]+)\s+P=([-\d.]+)\)\s*->\s*"
    r"Filt\(T=([-\d.]+)\s+RH=([-\d.]+)\s+P=([-\d.]+)\)\s*\|\s*"
    r"Td=([-\d.]+)C\s+AH=([-\d.]+)g/m3\s+Alt=([-\d.]+)m\s+Trend=\S+\s+ev=(\d+)\s*\|\s*"
    r"WiFi=\S+\s+rssi=([-\d]+).*?\|\s*"
    r"ChipT=([-\d.]+)C\s+i2c_err=(\d+)\s+wifi_disc=(\d+)\s+min_heap=(\d+)"
)

CSV_HEADER = (
    "pc_timestamp,elapsed_s,seq,t_s,t_raw_c,t_filt_c,rh_raw,rh_filt,"
    "p_raw_hpa,p_filt_hpa,dew_c,ah_gm3,alt_m,flags,chip_temp_c,rssi_dbm,"
    "i2c_err,wifi_disc,min_heap"
)


@dataclass
class AnomalyEvent:
    index: int
    pc_time: str
    elapsed_s: float
    delta_prev_s: Optional[float]
    kind: str
    detail: str


def fmt_hms(seconds: float) -> str:
    sec = int(max(0, round(seconds)))
    h = sec // 3600
    m = (sec % 3600) // 60
    s = sec % 60
    return f"{h:02d}:{m:02d}:{s:02d}"


def open_serial_linux(port: str, baud: int) -> int:
    if baud not in BAUD_MAP:
        raise ValueError(f"Unsupported baud rate: {baud}")
    fd = os.open(port, os.O_RDONLY | os.O_NOCTTY | os.O_NONBLOCK)
    attrs = termios.tcgetattr(fd)
    # Raw input mode
    attrs[0] = 0
    attrs[1] = 0
    attrs[2] = termios.CS8 | termios.CREAD | termios.CLOCAL
    attrs[3] = 0
    attrs[4] = BAUD_MAP[baud]
    attrs[5] = BAUD_MAP[baud]
    attrs[6][termios.VMIN] = 0
    attrs[6][termios.VTIME] = 0
    termios.tcsetattr(fd, termios.TCSANOW, attrs)
    termios.tcflush(fd, termios.TCIFLUSH)
    return fd


def parse_sample_line(clean_line: str) -> Optional[Tuple]:
    """Return 17-element tuple matching firmware CSV columns, or None."""
    # Case 1: Firmware CSV output (17 columns)
    parts = clean_line.split(",")
    if len(parts) == 17 and parts[0].isdigit() and parts[1].isdigit():
        try:
            seq = int(parts[0])
            t_s = int(parts[1])
            t_raw = float(parts[2])
            t_filt = float(parts[3])
            rh_raw = float(parts[4])
            rh_filt = float(parts[5])
            p_raw = float(parts[6])
            p_filt = float(parts[7])
            dew = float(parts[8])
            ah = float(parts[9])
            alt = float(parts[10])
            flags = int(parts[11], 0)
            chip_t = float(parts[12])
            rssi = int(parts[13])
            i2c_err = int(parts[14])
            wifi_disc = int(parts[15])
            min_heap = int(parts[16])
            return (
                seq, t_s, t_raw, t_filt, rh_raw, rh_filt, p_raw, p_filt,
                dew, ah, alt, flags, chip_t, rssi, i2c_err, wifi_disc, min_heap
            )
        except ValueError:
            return None

    # Case 2: Standard ESP_LOGI output (fallback if CSV output is disabled)
    m = LOG_LINE_RE.search(clean_line)
    if m:
        seq = int(m.group(1))
        t_s = int(m.group(2))
        t_raw = float(m.group(3))
        rh_raw = float(m.group(4))
        p_raw = float(m.group(5))
        t_filt = float(m.group(6))
        rh_filt = float(m.group(7))
        p_filt = float(m.group(8))
        dew = float(m.group(9))
        ah = float(m.group(10))
        alt = float(m.group(11))
        ev = int(m.group(12))
        rssi = int(m.group(13))
        chip_t = float(m.group(14))
        i2c_err = int(m.group(15))
        wifi_disc = int(m.group(16))
        min_heap = int(m.group(17))
        flags = 0x01 if ev else 0x00
        return (
            seq, t_s, t_raw, t_filt, rh_raw, rh_filt, p_raw, p_filt,
            dew, ah, alt, flags, chip_t, rssi, i2c_err, wifi_disc, min_heap
        )

    return None


def stat_summary(vals: List[float], unit: str = "", fmt: str = ".2f") -> str:
    if not vals:
        return "N/A"
    return (
        f"min={min(vals):{fmt}}{unit}, "
        f"avg={statistics.mean(vals):{fmt}}{unit}, "
        f"max={max(vals):{fmt}}{unit}"
    )


def analyze_periodicity(events: List[AnomalyEvent]) -> str:
    if len(events) == 0:
        return "Không có lỗi nào xảy ra trong suốt phiên đo."
    if len(events) < 3:
        return f"Chỉ có {len(events)} sự kiện — chưa đủ để kết luận tính chu kỳ (khả năng cao là sự cố đơn lẻ/ngẫu nhiên)."
    deltas = [e.delta_prev_s for e in events if e.delta_prev_s is not None]
    if len(deltas) < 2:
        return "Không đủ khoảng cách Δt để đánh giá chu kỳ."
    mean_dt = statistics.mean(deltas)
    stdev_dt = statistics.stdev(deltas) if len(deltas) >= 2 else 0.0
    cv = (stdev_dt / mean_dt) if mean_dt > 0 else 999.0
    if cv < 0.20:
        return f"CÓ DẤU HIỆU LỖI THEO CHU KỲ (Δt trung bình ≈ {mean_dt:.1f}s, độ lệch chuẩn {stdev_dt:.1f}s, CV={cv:.2f})."
    return f"DẠNG LỖI NGẪU NHIÊN / KHÔNG ĐỀU (Δt trung bình ≈ {mean_dt:.1f}s, độ lệch chuẩn {stdev_dt:.1f}s, CV={cv:.2f})."


def main() -> int:
    parser = argparse.ArgumentParser(description="TKADD 2-hour Soak Test & CSV Logger")
    parser.add_argument("-p", "--port", default="/dev/ttyACM0", help="Serial port (default: /dev/ttyACM0)")
    parser.add_argument("-b", "--baud", type=int, default=115200, help="Baud rate (default: 115200)")
    parser.add_argument("-d", "--duration", type=int, default=7200, help="Duration in seconds (default: 7200 = 2h)")
    parser.add_argument("-o", "--out-dir", default="docs", help="Output directory (default: docs)")
    parser.add_argument("--prefix", default="soak_2h_c3", help="Output filename prefix (default: soak_2h_c3)")
    args = parser.parse_args()

    os.makedirs(args.out_dir, exist_ok=True)
    start_dt = datetime.datetime.now()
    tag = start_dt.strftime("%Y%m%d_%H%M%S")
    csv_path = os.path.join(args.out_dir, f"{args.prefix}_{tag}.csv")
    log_path = os.path.join(args.out_dir, f"{args.prefix}_{tag}.log")

    stop_requested = False

    def handle_sig(signum, frame):
        nonlocal stop_requested
        stop_requested = True

    signal.signal(signal.SIGINT, handle_sig)
    signal.signal(signal.SIGTERM, handle_sig)

    events: List[AnomalyEvent] = []
    boot_count = 0
    unexpected_resets = 0
    reset_reasons: List[str] = []

    sample_count = 0
    prev_seq: Optional[int] = None
    prev_t_s: Optional[int] = None
    prev_sample_mono: Optional[float] = None
    prev_i2c_err: Optional[int] = None
    prev_wifi_disc: Optional[int] = None
    max_gap_s = 0.0

    temps: List[float] = []
    rhs: List[float] = []
    pressures: List[float] = []
    chip_temps: List[float] = []
    rssis: List[float] = []
    first_min_heap: Optional[int] = None
    last_min_heap: Optional[int] = None
    final_i2c_err = 0
    final_wifi_disc = 0

    start_mono = time.monotonic()

    def record_event(kind: str, detail: str, now_dt: datetime.datetime, elapsed_s: float) -> None:
        delta = (elapsed_s - events[-1].elapsed_s) if events else None
        ev = AnomalyEvent(
            index=len(events) + 1,
            pc_time=now_dt.strftime("%Y-%m-%d %H:%M:%S.%f")[:-3],
            elapsed_s=elapsed_s,
            delta_prev_s=delta,
            kind=kind,
            detail=detail,
        )
        events.append(ev)
        delta_str = f"Δt={delta:.1f}s" if delta is not None else "first"
        print(
            f"[ALERT #{ev.index}] {ev.pc_time} (+{fmt_hms(elapsed_s)}, {delta_str}) "
            f"[{kind}] {detail}",
            flush=True,
        )

    print(f"=== TKADD SOAK LOGGER STARTED ===")
    print(f"Port     : {args.port} @ {args.baud} bps")
    print(f"Duration : {args.duration} s ({fmt_hms(args.duration)})")
    print(f"CSV file : {csv_path}")
    print(f"LOG file : {log_path}")
    print("Press Ctrl+C anytime to stop early and generate the diagnostic statement.\n", flush=True)

    fd: Optional[int] = None
    rx_buf = bytearray()
    usb_lost = False

    with open(csv_path, "w", encoding="utf-8", buffering=1) as csv_f, \
         open(log_path, "w", encoding="utf-8", buffering=1) as log_f:
        csv_f.write(CSV_HEADER + "\n")
        log_f.write(f"# TKADD Soak Test Log started at {start_dt.strftime('%Y-%m-%d %H:%M:%S')}\n")
        log_f.write(f"# Port={args.port} Baud={args.baud} TargetDuration={args.duration}s\n")

        while not stop_requested:
            now_mono = time.monotonic()
            elapsed = now_mono - start_mono
            if elapsed >= args.duration:
                break

            if fd is None:
                try:
                    fd = open_serial_linux(args.port, args.baud)
                    if usb_lost:
                        now_dt = datetime.datetime.now()
                        record_event("USB_RECONNECT", f"Reopened {args.port}", now_dt, elapsed)
                        log_f.write(f"[{now_dt.strftime('%Y-%m-%d %H:%M:%S.%f')[:-3]} | +{elapsed:8.2f}s] [HOST] Reopened {args.port}\n")
                        usb_lost = False
                except OSError as exc:
                    if not usb_lost:
                        now_dt = datetime.datetime.now()
                        record_event("USB_PORT_ERR", f"Cannot open {args.port}: {exc}", now_dt, elapsed)
                        log_f.write(f"[{now_dt.strftime('%Y-%m-%d %H:%M:%S.%f')[:-3]} | +{elapsed:8.2f}s] [HOST] Open failed: {exc}\n")
                        usb_lost = True
                    time.sleep(1.0)
                    continue

            timeout = min(0.5, max(0.05, args.duration - elapsed))
            try:
                rlist, _, _ = select.select([fd], [], [], timeout)
            except InterruptedError:
                continue

            if not rlist:
                continue

            try:
                chunk = os.read(fd, 4096)
                if not chunk:
                    # EOF on USB CDC ACM usually means device disconnected/reset
                    raise OSError(errno.EIO, "EOF on serial device")
            except OSError as exc:
                if exc.errno in (errno.EAGAIN, errno.EWOULDBLOCK):
                    continue
                now_dt = datetime.datetime.now()
                elapsed = time.monotonic() - start_mono
                record_event("USB_PORT_LOST", f"Serial read error ({exc}); retrying...", now_dt, elapsed)
                log_f.write(f"[{now_dt.strftime('%Y-%m-%d %H:%M:%S.%f')[:-3]} | +{elapsed:8.2f}s] [HOST] Serial lost: {exc}\n")
                try:
                    os.close(fd)
                except OSError:
                    pass
                fd = None
                usb_lost = True
                time.sleep(0.5)
                continue

            rx_buf.extend(chunk)
            while b"\n" in rx_buf:
                raw_line, _, rest = rx_buf.partition(b"\n")
                rx_buf = bytearray(rest)
                now_dt = datetime.datetime.now()
                now_mono = time.monotonic()
                elapsed = now_mono - start_mono
                ts_str = now_dt.strftime("%Y-%m-%d %H:%M:%S.%f")[:-3]

                text = raw_line.decode("utf-8", errors="replace").rstrip("\r")
                clean = ANSI_RE.sub("", text).strip()
                if not clean:
                    continue

                log_f.write(f"[{ts_str} | +{elapsed:8.2f}s] {clean}\n")

                # Detect boot banner & reset reason
                bm = BOOT_RE.search(clean)
                if bm:
                    boot_count += 1
                    reason_name = bm.group(2)
                    reset_reasons.append(f"{ts_str} (+{fmt_hms(elapsed)}): {reason_name}")
                    if sample_count > 0 or boot_count > 1:
                        unexpected_resets += 1
                        record_event("REBOOT", f"TKADD rebooted! reset_reason={reason_name}", now_dt, elapsed)
                    elif reason_name in ("BROWNOUT", "PANIC", "INT_WDT", "TASK_WDT", "OTHER_WDT"):
                        record_event("BOOT_WARN", f"Initial boot had abnormal reset_reason={reason_name}", now_dt, elapsed)
                    continue

                # Detect critical ESP-IDF crash/reset signatures
                if any(k in clean for k in ("Guru Meditation Error", "Brownout detector was triggered", "Task watchdog got triggered", "Backtrace:")):
                    record_event("CRASH_LOG", clean[:140], now_dt, elapsed)
                    continue

                parsed = parse_sample_line(clean)
                if parsed is None:
                    continue

                (
                    seq, t_s, t_raw, t_filt, rh_raw, rh_filt, p_raw, p_filt,
                    dew, ah, alt, flags, chip_t, rssi, i2c_err, wifi_disc, min_heap
                ) = parsed

                # Detect silent reboot via seq/t_s drop
                if prev_seq is not None and (seq <= prev_seq or (prev_t_s is not None and t_s < prev_t_s)):
                    unexpected_resets += 1
                    record_event("SEQ_RESET", f"seq {prev_seq}->{seq}, t_s {prev_t_s}->{t_s} (possible silent reboot)", now_dt, elapsed)

                # Detect data gap (> 5s between samples; nominal is 2s)
                if prev_sample_mono is not None:
                    gap = now_mono - prev_sample_mono
                    if gap > max_gap_s:
                        max_gap_s = gap
                    if gap > 5.0:
                        record_event("DATA_GAP", f"Gap of {gap:.2f}s between seq {prev_seq} and {seq}", now_dt, elapsed)

                # Detect new I2C errors
                if prev_i2c_err is not None and i2c_err > prev_i2c_err:
                    record_event("I2C_ERR", f"i2c_err increased {prev_i2c_err}->{i2c_err} at seq={seq} (flags=0x{flags:02X})", now_dt, elapsed)
                elif (flags & 0x02) and (prev_i2c_err is None or i2c_err == prev_i2c_err):
                    record_event("SENSOR_FLAG", f"ENV_FLAG_ERROR set at seq={seq} (flags=0x{flags:02X})", now_dt, elapsed)

                # Detect new Wi-Fi disconnects
                if prev_wifi_disc is not None and wifi_disc > prev_wifi_disc:
                    record_event("WIFI_DISC", f"wifi_disc increased {prev_wifi_disc}->{wifi_disc} at seq={seq} (rssi={rssi} dBm)", now_dt, elapsed)

                # Detect high chip die temperature
                if chip_t > 65.0:
                    record_event("HIGH_CHIP_T", f"Chip die temp {chip_t:.2f} C > 65 C at seq={seq}", now_dt, elapsed)

                # Write timestamped CSV row
                csv_f.write(
                    f"{ts_str},{elapsed:.2f},{seq},{t_s},{t_raw:.2f},{t_filt:.2f},"
                    f"{rh_raw:.2f},{rh_filt:.2f},{p_raw:.2f},{p_filt:.2f},"
                    f"{dew:.2f},{ah:.2f},{alt:.1f},0x{flags:02X},{chip_t:.2f},"
                    f"{rssi},{i2c_err},{wifi_disc},{min_heap}\n"
                )

                sample_count += 1
                prev_seq = seq
                prev_t_s = t_s
                prev_sample_mono = now_mono
                prev_i2c_err = i2c_err
                prev_wifi_disc = wifi_disc
                final_i2c_err = i2c_err
                final_wifi_disc = wifi_disc

                temps.append(t_filt)
                rhs.append(rh_filt)
                pressures.append(p_filt)
                if chip_t > -50.0:
                    chip_temps.append(chip_t)
                if rssi != -127:
                    rssis.append(float(rssi))
                if first_min_heap is None:
                    first_min_heap = min_heap
                last_min_heap = min_heap

                if sample_count == 1 or sample_count % 15 == 0:
                    pct = min(100.0, (elapsed / args.duration) * 100.0) if args.duration > 0 else 100.0
                    print(
                        f"[{ts_str}] {pct:5.1f}% ({fmt_hms(elapsed)}/{fmt_hms(args.duration)}) | "
                        f"n={sample_count} seq={seq} T={t_filt:.2f}C RH={rh_filt:.1f}% P={p_filt:.2f}hPa | "
                        f"ChipT={chip_t:.1f}C RSSI={rssi}dBm i2c_err={i2c_err} wifi_disc={wifi_disc} heap={min_heap}",
                        flush=True,
                    )

        if fd is not None:
            try:
                os.close(fd)
            except OSError:
                pass

        end_dt = datetime.datetime.now()
        total_elapsed = time.monotonic() - start_mono
        expected_samples = max(1, int(total_elapsed / 2.0))
        i2c_err_rate = (final_i2c_err / sample_count * 100.0) if sample_count > 0 else 0.0
        max_chip_t = max(chip_temps) if chip_temps else -99.0
        heap_drop = (first_min_heap - last_min_heap) if (first_min_heap is not None and last_min_heap is not None) else 0

        # Evaluate GO / NO-GO verdict
        fail_reasons: List[str] = []
        if sample_count == 0:
            fail_reasons.append("Không thu được mẫu dữ liệu nào (kiểm tra cổng USB / firmware)")
        if unexpected_resets > 0:
            fail_reasons.append(f"Phát hiện {unexpected_resets} lần reset/reboot bất thường")
        if max_chip_t > 65.0:
            fail_reasons.append(f"Nhiệt độ lõi chip vượt ngưỡng 65°C (max={max_chip_t:.2f}°C)")
        if i2c_err_rate >= 1.0:
            fail_reasons.append(f"Tỷ lệ lỗi I2C/CRC cao ({i2c_err_rate:.2f}% >= 1%)")
        verdict = "GO — XIAO ESP32-C3 ĐẠT ĐỘ ỔN ĐỊNH, TIẾP TỤC TRIỂN KHAI v1.0" if not fail_reasons else (
            "NO-GO / CẦN XEM XÉT — " + "; ".join(fail_reasons)
        )

        lines = [
            "",
            "=" * 84,
            "                 BẢN SAO KÊ CHẨN ĐOÁN PHẦN CỨNG (TKADD SOAK TEST)                 ",
            "=" * 84,
            f"Thời gian bắt đầu      : {start_dt.strftime('%Y-%m-%d %H:%M:%S')}",
            f"Thời gian kết thúc     : {end_dt.strftime('%Y-%m-%d %H:%M:%S')}",
            f"Tổng thời lượng chạy   : {fmt_hms(total_elapsed)} ({total_elapsed:.1f} s) / mục tiêu {fmt_hms(args.duration)}",
            f"Dừng sớm bằng Ctrl+C?  : {'Có' if stop_requested else 'Không (đủ thời lượng)'}",
            f"File CSV dữ liệu       : {csv_path}",
            f"File LOG + Sao kê      : {log_path}",
            "-" * 84,
            f"KẾT LUẬN TỔNG QUAN     : {verdict}",
            "-" * 84,
            f"Tổng số mẫu thu được   : {sample_count} mẫu (kỳ vọng ~{expected_samples} mẫu ở chu kỳ 2s)",
            f"Khoảng trễ max giữa mẫu: {max_gap_s:.2f} s",
            f"Số lần reset bất thường: {unexpected_resets} (tổng số lần thấy boot banner: {boot_count})",
            f"Lịch sử reset_reason   : {', '.join(reset_reasons) if reset_reasons else 'Không bắt được banner boot (board đã chạy sẵn trước khi mở logger)'}",
            f"Lỗi cảm biến I2C/CRC   : {final_i2c_err} lần ({i2c_err_rate:.3f}%)",
            f"Số lần rớt Wi-Fi STA   : {final_wifi_disc} lần",
            f"Nhiệt độ lõi ESP32-C3  : {stat_summary(chip_temps, '°C')}",
            f"RSSI Wi-Fi (TX 10 dBm) : {stat_summary(rssis, ' dBm', '.1f')}",
            f"Minimum Free Heap      : đầu phiên={first_min_heap} B, cuối phiên={last_min_heap} B (biến thiên={heap_drop} B)",
            f"Cảm biến T (đã lọc)    : {stat_summary(temps, '°C')}",
            f"Cảm biến RH (đã lọc)   : {stat_summary(rhs, '%RH')}",
            f"Cảm biến P (đã lọc)    : {stat_summary(pressures, ' hPa')}",
            "-" * 84,
            f"PHÂN TÍCH TÍNH CHU KỲ  : {analyze_periodicity(events)}",
            "-" * 84,
            f"BẢNG SAO KÊ CHI TIẾT SỰ KIỆN BẤT THƯỜNG (Tổng: {len(events)} sự kiện):",
        ]

        if not events:
            lines.append("  (Trống — Không ghi nhận sự kiện bất thường nào trong suốt phiên chạy)")
        else:
            lines.append("  STT | Mốc thời gian PC        | Sau lúc chạy | Δt từ lỗi trước | Loại lỗi     | Chi tiết")
            lines.append("  " + "-" * 80)
            for ev in events:
                dt_str = f"{ev.delta_prev_s:8.1f}s" if ev.delta_prev_s is not None else "    (đầu)"
                lines.append(
                    f"  {ev.index:3d} | {ev.pc_time:23s} | +{fmt_hms(ev.elapsed_s):11s} | {dt_str:15s} | {ev.kind:12s} | {ev.detail}"
                )

        lines.append("=" * 84)
        statement = "\n".join(lines) + "\n"
        log_f.write(statement)
        print(statement, flush=True)

    return 0


if __name__ == "__main__":
    sys.exit(main())
