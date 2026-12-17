# TKADD V2.3 — Hướng dẫn chuyển sang EMQX Cloud Serverless (Miễn phí, TLS 8883)

Mã nguồn ESP32-C3 ([mqtt_app.c](../components/communicate/mqtt_app.c)) và Python Server ([config.py](../tools/v2_server/config.py)) đã nhúng sẵn chứng chỉ gốc **DigiCert Global Root G2 + Root CA** ([emqxsl_ca.pem](../components/communicate/certs/emqxsl_ca.pem)), đồng bộ giờ **SNTP** và hỗ trợ **TLS 8883 + Username/Password**. Để dùng Broker Cloud riêng tư, bạn chỉ cần làm theo 4 bước sau (~5 phút).

---

## Bước 1: Tạo Deployment EMQX Cloud Serverless miễn phí
1. Truy cập `https://cloud.emqx.com/` và đăng ký/đăng nhập tài khoản.
2. Chọn **New Deployment** → gói **Serverless** (miễn phí **1 triệu session-min/tháng** + **1 GB traffic/tháng**).
3. Chọn vùng máy chủ gần Việt Nam nhất (ví dụ **Singapore — `ap-southeast-1`**) để độ trễ `cmd → ack` thấp (~60–150 ms).
4. Trong mục **Billing / Spend Limit**, đặt giới hạn chi tiêu tháng = **`$0`** để đảm bảo không bao giờ phát sinh phí.
5. Vào trang **Overview** của Deployment vừa tạo, sao chép **Address** (dạng `xxxxxxxx.ala.asia-southeast1.emqxsl.com`, port **`8883`**).

---

## Bước 2: Tạo tài khoản (Authentication) & Phân quyền (ACL)
Trong trang quản trị EMQX Deployment → **Access Control**:

1. **Authentication** → tạo 2 người dùng tách biệt:
   - Tài khoản thiết bị ESP32: `Username = tkadd-node1`, đặt mật khẩu mạnh `<PASS_NODE1>`.
   - Tài khoản máy chủ Dashboard: `Username = tkadd-dashboard`, đặt mật khẩu mạnh `<PASS_DASH>`.
2. **Authorization (ACL)** → thêm quy tắc chặn truy cập trái phép (mặc định cuối cùng: `Deny All`):

| Username | Action | Permission | Topic |
| :--- | :---: | :---: | :--- |
| `tkadd-node1` | Publish | Allow | `tkadd/tkadd-node1/telemetry` |
| `tkadd-node1` | Publish | Allow | `tkadd/tkadd-node1/status` |
| `tkadd-node1` | Publish | Allow | `tkadd/tkadd-node1/ack` |
| `tkadd-node1` | Subscribe | Allow | `tkadd/tkadd-node1/cmd` |
| `tkadd-dashboard` | Subscribe | Allow | `tkadd/+/telemetry` |
| `tkadd-dashboard` | Subscribe | Allow | `tkadd/+/status` |
| `tkadd-dashboard` | Subscribe | Allow | `tkadd/+/ack` |
| `tkadd-dashboard` | Publish | Allow | `tkadd/+/cmd` |

---

## Bước 3: Điền thông tin vào 2 tệp cấu hình cục bộ (đã git-ignore)

### 3.1. Cấu hình ESP32-C3 (`sdkconfig.defaults.local`)
Cập nhật các dòng MQTT trong `sdkconfig.defaults.local`:
```ini
CONFIG_TKADD_MQTT_ENABLE=y
CONFIG_TKADD_MQTT_BROKER_URI="mqtts://<YOUR_EMQX_HOST>:8883"
CONFIG_TKADD_MQTT_USERNAME="tkadd-node1"
CONFIG_TKADD_MQTT_PASSWORD="<PASS_NODE1>"
CONFIG_TKADD_MQTT_TOPIC_PREFIX="tkadd"
CONFIG_TKADD_MQTT_TLS_VERIFY_EMQX_CA=y
CONFIG_TKADD_MQTT_CLIENT_ID_APPEND_MAC=n
```
Sau đó cập nhật vào `sdkconfig` (hoặc chỉnh trực tiếp bằng `idf.py menuconfig` → `TKADD Configuration` → `MQTT Client`) rồi nạp lại:
```bash
source ~/esp32_projects/esp-idf/export.sh
idf.py -p /dev/ttyACM0 build flash monitor
```

### 3.2. Cấu hình Python Subscriber & Dashboard (`tools/v2_server/.env.cloud`)
```bash
cd tools/v2_server
cp .env.cloud.example .env.cloud
```
Sửa `TKADD_MQTT_HOST`, `TKADD_MQTT_USERNAME=tkadd-dashboard`, `TKADD_MQTT_PASSWORD=<PASS_DASH>` trong `.env.cloud`, sau đó chạy:
```bash
./.venv/bin/python run_server.py --cloud
```
Mở trình duyệt tại `http://localhost:8080/` → kiểm tra nhãn xanh **`CLOUD TLS :8883`**.

---

## Bước 4: Nghiệm thu chạy chéo 2 mạng Internet (ESP32 mạng A ↔ Máy tính mạng B)
1. Cho ESP32-C3 kết nối Wi-Fi nhà (mạng A) và cấp nguồn độc lập (sạc USB hoặc pin).
2. Chuyển máy tính chạy `run_server.py --cloud` sang phát Wi-Fi 4G từ điện thoại (mạng B — hoàn toàn khác LAN với ESP32!).
3. Mở `http://localhost:8080/`:
   - Kiểm tra nhãn **`CLOUD TLS :8883`** + **`ONLINE`** + số liệu cập nhật đều ~2s/mẫu.
   - Bấm đổi cây trồng (**Dâu tây** / **Vani**) và đổi chu kỳ (**5s** / **10s**) → xác nhận `ACK OK` và màn hình LCD trên ESP32 đổi theo dù ở 2 mạng khác nhau.
   - Tắt nguồn ESP32 → sau ~22s xác nhận nhãn chuyển **`OFFLINE (LWT)`**; cấp nguồn lại → tự sáng xanh **`ONLINE`**.
