# TKADD V2.2 / V2.3 — MQTT Subscriber (SQLite/Turso/CSV) & Dashboard Web

Tầng máy chủ ứng dụng phía người dùng theo kiến trúc:
`ESP32-C3 → MQTT Broker (LAN hoặc EMQX Cloud TLS 8883) → Subscriber (SQLite / Turso Cloud SQLite + CSV) → Dashboard Web (PIN phiên) → Người dùng`.

## 1. Cấu trúc tệp
- `config.py`: Cấu hình Broker (LAN / Cloud TLS), tự nhận biến `PORT` trên Render, cấu hình Turso (`TURSO_DATABASE_URL`, `TURSO_AUTH_TOKEN`), PIN phiên (`TKADD_DASHBOARD_PIN`), và ngưỡng 3 hồ sơ cây trồng đồng bộ với `crop_profile.h`.
- `storage.py`: Hai backend lưu trữ tự động chuyển đổi:
  - **SQLite cục bộ (WAL)** (`data/tkadd.db`) khi chạy nội bộ không đặt biến Turso.
  - **Turso Cloud SQLite** (HTTPS libSQL Hrana v2 `/v2/pipeline`, thuần thư viện chuẩn `urllib`, 0 dependency C/Rust) tự động kích hoạt khi đặt cả `TURSO_DATABASE_URL` và `TURSO_AUTH_TOKEN`.
- `subscriber.py`: Dịch vụ MQTT Subscriber (`paho-mqtt` 2.x), có thể chạy độc lập hoặc nhúng cùng Dashboard.
- `dashboard.py` + `static/index.html`: Web Server (hỗ trợ IPv4/IPv6, `HEAD`/`GET` health check) + bảo vệ PIN theo phiên (`sessionStorage`, chống dò brute-force 5 lần/phút) + giao diện giám sát, biểu đồ lịch sử, xuất CSV và điều khiển từ xa 2 chiều (`cmd → ack`).
- `run_server.py`: Điểm khởi chạy đồng thời Subscriber + Dashboard Web.

## 2. Khởi chạy cục bộ (V2.2 LAN với Mosquitto)
```bash
cd tools/v2_server
./.venv/bin/python run_server.py
```
Mở trình duyệt tại:
- Máy tính hiện tại: `http://localhost:8080/`
- Điện thoại / máy khác cùng Wi-Fi: `http://<IP-MAY-TINH>:8080/`

## 3. Khởi chạy chế độ V2.3 Cloud (EMQX Serverless TLS 8883 + tuỳ chọn Turso/PIN)
```bash
cd tools/v2_server
cp .env.cloud.example .env.cloud   # Điền host/user/pass EMQX (và tuỳ chọn Turso + PIN)
./.venv/bin/python run_server.py --cloud
```
*(Trên Render Cloud không cần file `.env.cloud` — chỉ cần điền Environment Variables và chạy `python run_server.py`. Xem chi tiết tại [docs/v23_cloud_hosting_guide.md](../../docs/v23_cloud_hosting_guide.md).)*

## 4. API chính
- `GET` / `HEAD` `/api/health` — Kiểm tra tình trạng dịch vụ (không yêu cầu PIN, dùng cho Render & `cron-job.org`).
- `GET /api/auth/status`, `POST /api/auth/login`, `POST /api/auth/logout` — Quản lý phiên xác thực PIN.
- `GET /api/overview?device=tkadd-node1` — Trạng thái thiết bị (`online`/LWT), mẫu mới nhất, nhịp mẫu `Δt`, backend DB (`sqlite` / `turso`).
- `GET /api/history?device=tkadd-node1&minutes=15` — Chuỗi lịch sử từ SQLite / Turso.
- `GET /api/commands?device=tkadd-node1&limit=10` — Nhật ký lệnh `cmd → ack` kèm độ trễ `RTT (ms)`.
- `POST /api/cmd` — Gửi lệnh điều khiển từ xa (`crop`, `interval_ms`, `measure_now`, `ping`) và chờ `ack`.
- `GET /api/export.csv?device=tkadd-node1&minutes=60` — Tải file CSV chuẩn hóa.

## 5. Chạy bộ kiểm thử tự động
```bash
cd tools/v2_server
./.venv/bin/python -m unittest discover -s tests -v
```
