# TKADD V2.3 — Hướng dẫn triển khai Cloud 24/7 (Render + Turso SQLite + PIN phiên + cron-job.org)

Tài liệu này hướng dẫn đưa toàn bộ Dashboard & MQTT Subscriber (`tools/v2_server/`) lên **Render Free Web Service (Singapore)** kết hợp **Turso Cloud SQLite (Singapore)** và **bảo vệ bằng mã PIN theo phiên**, vận hành 0 đồng mà không cần bật máy tính cá nhân.

---

## 1. Kiến trúc Cloud hoàn chỉnh

```
[ESP32-C3] ──TLS 8883──▶ [EMQX Cloud Serverless (Singapore)]
                                      ▲ │
                           cmd (QoS1) │ │ telemetry / status / ack
                                      │ ▼
                      [Render Free Web Service (Singapore)]
                       ├── tools/v2_server/run_server.py
                       ├── HTTPS /v2/pipeline ──▶ [Turso Cloud SQLite (Singapore)]
                       ├── /api/health (GET/HEAD) ◀── [cron-job.org ping mỗi 10 phút]
                       └── Dashboard HTTPS + PIN phiên ◀── [Điện thoại / Máy tính bất kỳ]
```

Điểm mạnh của kiến trúc này:
- **Không mất dữ liệu khi Render ngủ hoặc deploy lại**: Mọi bảng `telemetry`, `device_status`, `cmd_log` được lưu bền vững trên **Turso Cloud SQLite** (tự động chuyển sang Turso khi có đủ `TURSO_DATABASE_URL` + `TURSO_AUTH_TOKEN`, còn chạy máy cá nhân không đặt 2 biến này thì vẫn dùng SQLite cục bộ `data/tkadd.db`).
- **0 dependency C/Rust khi build trên Render**: Backend Turso gọi trực tiếp libSQL Hrana HTTPS v2 (`/v2/pipeline`) bằng thư viện chuẩn Python `urllib`, gom nhiều truy vấn vào 1 HTTP round-trip nên vừa build cực nhanh vừa độ trễ thấp.
- **Bảo vệ truy cập & điều khiển bằng PIN phiên**: Nhập PIN **1 lần** cho mỗi lần mở tab; đóng tab hoặc bấm nút **Khóa** sẽ huỷ phiên ngay và bắt nhập lại PIN.

---

## 2. Lấy mã PIN ở đâu? (Thiết lập `TKADD_DASHBOARD_PIN`)

> **Không có mã PIN mặc định gắn cứng trong mã nguồn** (tránh lộ mã mặc định trên GitHub). **Mã PIN là mã bí mật do chính bạn tự chọn và cấu hình qua biến môi trường `TKADD_DASHBOARD_PIN`.**

- **Trên Render Cloud**: Bạn tự đặt giá trị cho biến môi trường `TKADD_DASHBOARD_PIN` trong mục **Render → Service → Environment** (nên chọn 6–8 chữ số hoặc chuỗi bí mật khó đoán, ví dụ sinh ngẫu nhiên 6 số bằng lệnh bên dưới):
  ```bash
  python3 -c "import secrets; print(f'{secrets.randbelow(1000000):06d}')"
  ```
- **Khi chạy cục bộ (`--cloud`)**: Bạn có thể đặt `TKADD_DASHBOARD_PIN=...` trong `tools/v2_server/.env.cloud` (file đã nằm trong `.gitignore`), hoặc **để trống** nếu chạy mạng LAN gia đình không cần khóa.
- **Cơ chế phiên an toàn**:
  - Sau khi đăng nhập đúng PIN, server cấp token phiên ngẫu nhiên (256-bit) lưu ở `sessionStorage` của tab trình duyệt (tự mất ngay khi đóng tab/trình duyệt; tải lại trang `F5` trong cùng tab không phải nhập lại).
  - Bấm nút **🔒 Khóa** trên góc phải Dashboard sẽ gọi `POST /api/auth/logout` thu hồi token ngay trên server.
  - Phiên nhàn rỗi quá `TKADD_SESSION_TTL_MIN` phút (mặc định `60` phút) hoặc khi server restart cũng tự hết hạn.
  - Chống dò mật khẩu: Nhập sai quá **5 lần / 60 giây** trên cùng IP (ưu tiên đọc `CF-Connecting-IP` trên Render) hoặc quá **20 lần / 60 giây** trên toàn hệ thống sẽ bị khóa tạm (HTTP `429 Too Many Requests`).
  - Mọi API dữ liệu (`/api/overview`, `/api/history`, `/api/commands`, `/api/export.csv`) và điều khiển (`POST /api/cmd`) đều bị chặn ở phía server (`401 Unauthorized`) nếu chưa có phiên hợp lệ.
  - Riêng `GET`/`HEAD` `/api/health` luôn mở để Render và `cron-job.org` kiểm tra sống, đồng thời tự ẩn `broker_host` và `db_path` khi chưa xác thực PIN.

---

## 3. Lấy `TURSO_DATABASE_URL` và `TURSO_AUTH_TOKEN`

Nếu bạn đã tạo database Turso ở vùng Singapore (`aws-ap-southeast-1`), bạn cần 2 thông tin:

1. **`TURSO_DATABASE_URL`**: Dạng `libsql://<ten-db>.aws-ap-southeast-1.turso.io` (sao chép từ trang Database Overview trên [Turso Dashboard](https://app.turso.tech/) hoặc lệnh `turso db show <ten-db> --url`).
2. **`TURSO_AUTH_TOKEN`**:
   - **Cách 1 (Turso Web Dashboard)**: Mở Database của bạn → bấm **Create Token** (chọn quyền **Read & Write**, đặt thời hạn phù hợp hoặc No Expiration) → sao chép chuỗi JWT ngay (chỉ hiện 1 lần).
   - **Cách 2 (Turso CLI)**:
     ```bash
     turso db tokens create <ten-db>
     ```
3. **Tuyệt đối không commit** `TURSO_AUTH_TOKEN` hay URL riêng tư vào Git — chỉ dán vào Render Environment Variables (hoặc file `.env.cloud` đã nằm trong `.gitignore`).

---

## 4. Triển khai lên Render Free Web Service (Singapore)

### Bước 4.1. Đẩy mã nguồn sạch lên GitHub
Trước khi push, luôn kiểm tra `git status` để chắc chắn **không có** `sdkconfig`, `sdkconfig.defaults.local`, `.env.cloud`, `cloudflared`, `*.db` nào nằm trong danh sách theo dõi của Git.

### Bước 4.2. Tạo Web Service trên Render
Có 2 cách (khuyên dùng **Cách A — Blueprint** vì repo đã có sẵn [`render.yaml`](../render.yaml)):

- **Cách A — Dùng Blueprint (`render.yaml`)**:
  1. Truy cập [Render Dashboard](https://dashboard.render.com/) → **New +** → **Blueprint**.
  2. Chọn repository GitHub của dự án → Render tự đọc `render.yaml` (`region: singapore`, `plan: free`, `rootDir: tools/v2_server`, `startCommand: python run_server.py`, `healthCheckPath: /api/health`).
  3. Điền các biến bí mật (`sync: false`) theo bảng ở Bước 4.3 → bấm **Apply**.

- **Cách B — Tạo Web Service thủ công**:
  1. **New +** → **Web Service** → chọn repo GitHub.
  2. Điền cấu hình:
     - **Region**: `Singapore`
     - **Instance Type**: `Free`
     - **Root Directory**: `tools/v2_server`
     - **Build Command**: `pip install -r requirements.txt`
     - **Start Command**: `python run_server.py`
     - **Health Check Path**: `/api/health`
  3. Thêm các Environment Variables ở bảng dưới → bấm **Create Web Service**.

### Bước 4.3. Bảng Environment Variables trên Render

| Biến môi trường | Giá trị mẫu / Gợi ý | Bắt buộc |
| :--- | :--- | :---: |
| `PYTHONUNBUFFERED` | `1` (xem log thời gian thực trên Render) | Khuyến nghị |
| `TKADD_MQTT_HOST` | `<your-deployment>.ala.asia-southeast1.emqxsl.com` | Bắt buộc |
| `TKADD_MQTT_PORT` | `8883` | Bắt buộc |
| `TKADD_MQTT_TLS` | `1` | Bắt buộc |
| `TKADD_MQTT_CA_CERT` | `emqx` (dùng chứng chỉ gốc DigiCert đã đóng gói sẵn) | Bắt buộc |
| `TKADD_MQTT_USERNAME` | `tkadd-dashboard` | Bắt buộc |
| `TKADD_MQTT_PASSWORD` | `<mật khẩu tài khoản dashboard trên EMQX>` | Bắt buộc |
| `TKADD_TOPIC_PREFIX` | `tkadd` | Bắt buộc |
| `TKADD_DEVICE_ID` | `tkadd-node1` | Bắt buộc |
| `TURSO_DATABASE_URL` | `libsql://<your-db>.aws-ap-southeast-1.turso.io` | Khuyến nghị |
| `TURSO_AUTH_TOKEN` | `<JWT token tạo từ Turso>` | Khuyến nghị |
| `TKADD_DASHBOARD_PIN` | `<mã PIN bí mật do bạn tự đặt>` | Khuyến nghị |
| `TKADD_SESSION_TTL_MIN` | `60` (tự khóa sau 60 phút không thao tác) | Tuỳ chọn |

> **Lưu ý về cổng (`PORT`)**: Render tự cấp biến môi trường `PORT` (thường là `10000`). Tệp `config.py` đã ưu tiên đọc tự động `PORT` nên **không cần** đặt `TKADD_HTTP_PORT` trên Render.

Sau khi Deploy thành công, mở mục **Logs** trên Render và kiểm tra các dòng xác nhận:
```text
Storage: TURSO (libsql://...) | MQTT Broker: ...:8883 (tls=ON) | PIN: ENABLED (ttl=60m)
Connected to MQTT broker ...:8883 (tls=ON) | subscribed tkadd/+/{telemetry,status,ack}
```

---

## 5. Giữ ấm Render 24/7 bằng `cron-job.org` (miễn phí)

Render gói Free sẽ đưa dịch vụ vào chế độ ngủ sau **15 phút** không có request HTTP vào. Để MQTT Subscriber luôn thức và ghi dữ liệu 24/7 vào Turso:

1. Tạo tài khoản miễn phí tại [https://cron-job.org/](https://cron-job.org/).
2. Chọn **Create Cronjob**:
   - **Title**: `TKADD Render Keep-Alive`
   - **URL**: `https://<ten-service-cua-ban>.onrender.com/api/health`
   - **Execution schedule**: Chọn **Every 10 minutes** (`*/10 * * * *`).
   - **Request method** (mục Advanced): `GET` hoặc `HEAD` đều được hỗ trợ và trả về HTTP `200 OK`.
   - **Timeout**: `30` seconds (đủ thời gian đánh thức nếu Render vừa restart).
3. Lưu và bấm **Test Run** → xác nhận HTTP **`200 OK`** với JSON:
   ```json
   {"ok": true, "broker_tls": true, "broker_connected": true, "db_backend": "turso", "pin_enabled": true}
   ```

> **Lưu ý quota Free Tier**: Render Free có hạn mức **750 giờ miễn phí / tháng** cho tất cả Web Service cộng lại (1 tháng 31 ngày = 744 giờ), nên chạy **1** Web Service TKADD giữ ấm 24/7 vẫn nằm gọn trong mức 0 đồng miễn là bạn không bật thêm Web Service khác cùng tài khoản.

---

## 6. Quy trình nghiệm thu (Verification Checklist)

1. **Kiểm tra Health Check công khai**:
   - Mở `https://<your-app>.onrender.com/api/health` → trả về `ok: true`, `broker_connected: true`, `db_backend: "turso"`, `pin_enabled: true`, và **không** lộ `broker_host` hay `db_path`.
2. **Kiểm tra khóa PIN phiên**:
   - Mở `https://<your-app>.onrender.com/` → hộp thoại nhập PIN hiện ra ngay, dữ liệu phía sau bị làm mờ.
   - Thử gọi trực tiếp `/api/overview` khi chưa đăng nhập → phải trả về HTTP `401`.
   - Nhập sai PIN → báo lỗi kèm số lần thử còn lại.
   - Nhập đúng PIN → mở khóa Dashboard, góc trên hiện nhãn **`Turso Cloud: <N> mẫu`**, **`CLOUD TLS :8883`**, **`ONLINE`** và nút **🔒 Khóa**.
   - Nhấn `F5` tải lại trang trong cùng tab → vẫn giữ phiên, **không** hỏi lại PIN.
   - Đóng tab và mở URL ở một tab mới (hoặc bấm **🔒 Khóa**) → **bắt buộc nhập lại PIN**.
3. **Kiểm tra điều khiển 2 chiều & bền vững dữ liệu**:
   - Mở Dashboard bằng **4G điện thoại** (khác hoàn toàn Wi-Fi của ESP32), bấm đổi cây trồng / chu kỳ → xác nhận `ACK OK` + RTT (ms) và LCD ESP32 cập nhật tức thì.
   - Trên Render bấm **Manual Deploy → Restart** → sau khi khởi động lại, đăng nhập PIN và kiểm tra biểu đồ lịch sử + số mẫu trên **Turso Cloud** vẫn còn nguyên vẹn không bị reset về 0.
4. **Kiểm tra vệ sinh Git trước khi push**:
   ```bash
   git status
   git check-ignore -v sdkconfig sdkconfig.defaults.local tools/v2_server/.env.cloud cloudflared tools/v2_server/data/tkadd.db
   ```
   Tất cả các tệp riêng tư trên phải hiển thị khớp với `.gitignore` và tuyệt đối không xuất hiện dưới dạng untracked/staged.
