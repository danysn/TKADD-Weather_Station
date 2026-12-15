# TKADD — Hệ thống Thu thập & Giám sát Dữ liệu Môi trường Nhà kính

Dự án nhúng thu thập dữ liệu thời tiết quy mô nhỏ (**Nhiệt độ**, **Độ ẩm**, **Áp suất khí quyển**) sử dụng **Seeed Studio XIAO ESP32-C3** kết hợp module cảm biến kép **AHT20 + BMP280** và màn hình **ST7789VW QVGA (240×320)**.

---

## 1. Tính năng theo phiên bản

- **v1.0 (Đang phát triển):**
  - Giao tiếp I²C đọc song song **AHT20** (`0x38`, kiểm tra CRC8) và **BMP280** (`0x76`/`0x77`, forced mode, thuật toán bù số nguyên 32-bit).
  - Xử lý tín hiệu: lọc trung vị (Median) + EMA (trạng thái lưu trong `RTC_DATA_ATTR`), tính **Điểm sương (Magnus)**, **Độ ẩm tuyệt đối**, **Độ cao ước tính**, **Xu hướng áp suất 3 giờ**, phát hiện sự kiện vượt ngưỡng và xuất CSV phục vụ phân tích offline.
  - **WebServer nhúng (DEMO mode):** Giao diện responsive cho máy tính & điện thoại, hiển thị 6 thông số 2 cột (ngưỡng cảnh báo Lục/Vàng/Đỏ theo hồ sơ nhà kính cà chua), 3 đồ thị xu hướng thời gian thực, cảnh báo mức RSSI và giới hạn công suất phát Wi-Fi ~10 mW (`10 dBm`).
  - **BLE Advertising + Deep Sleep (LOGGER mode)** *(kế hoạch giai đoạn 4)*.
  - **Màn hình LCD ST7789VW** *(kế hoạch giai đoạn 5)*.
  - **Phân tích offline (FFT/PSD/Allan deviation) & Đánh giá năng lượng** *(kế hoạch giai đoạn 6)*.
- **v2.0 (Định hướng):**
  - MQTT Client + Broker cloud & bộ đệm NVS.
  - Tính toán **VPD**, cảnh báo rủi ro ngưng tụ/nấm mốc, đề xuất tưới tiêu theo loại cây trồng và tích hợp API thời tiết (Edge-Cloud).

---

## 2. Phần cứng & Sơ đồ đấu nối (XIAO ESP32-C3)

| Tín hiệu | GPIO (ESP32-C3) | Chân trên board XIAO | Ngoại vi |
| :--- | :---: | :---: | :--- |
| **SDA** | `GPIO6` | **D4** | AHT20 + BMP280 (I²C) |
| **SCL** | `GPIO7` | **D5** | AHT20 + BMP280 (I²C) |
| **LCD_RST** | `GPIO3` | **D1** | ST7789VW (SPI) |
| **LCD_DC** | `GPIO4` | **D2** | ST7789VW (SPI) |
| **LCD_CS** | `GPIO5` | **D3** | ST7789VW (SPI) |
| **LCD_CLK** | `GPIO8` | **D8** | ST7789VW (SPI) |
| **LCD_MOSI** | `GPIO10` | **D10** | ST7789VW (SPI) |
| **Nguồn** | 3.3V / GND | **3V3 / GND** | Cấp chung cho cảm biến và màn hình (kể cả đèn nền LCD) |

> **Lưu ý phần cứng:**
> - `GPIO8` (`LCD_CLK`) là *strapping pin* trên ESP32-C3; nếu gắn LCD làm mạch không vào được Download Mode khi nạp, hãy kiểm tra hoặc tạm rút dây `LCD_CLK` lúc flash.
> - Cần gắn anten 2.4 GHz trước khi bật Wi-Fi/BLE.

---

## 3. Cấu trúc mã nguồn

```text
CMakeLists.txt                   # Tự động nạp sdkconfig.defaults + sdkconfig.defaults.local (nếu có)
sdkconfig.defaults               # Cấu hình mặc định công khai cho esp32c3 (4MB Flash, USB Serial/JTAG)
sdkconfig.defaults.local.example # Mẫu cấu hình Wi-Fi cục bộ (copy sang sdkconfig.defaults.local)
main/
  main.c                         # Điều phối khởi tạo, vòng lặp đo, xuất log/CSV và cập nhật WebServer
  Kconfig.projbuild              # Cấu hình chân GPIO, ngưỡng sự kiện, chu kỳ và thông tin Wi-Fi
components/
  sensor_types/                  # Định nghĩa struct dùng chung env_sample_t (fixed-point)
  i2c_bus/                       # Driver I2C master (ESP-IDF) + hàm quét địa chỉ bus
  aht20/                         # Driver cảm biến nhiệt độ & độ ẩm AHT20
  bmp280/                        # Driver cảm biến áp suất & nhiệt độ BMP280
  temperature/                   # Chuẩn hóa & kết hợp nhiệt độ
  humidity/                      # Chuẩn hóa độ ẩm
  pressure/                      # Chuẩn hóa áp suất
  analysis/                      # Lọc Median + EMA, đại lượng suy ra, xu hướng 3h, cờ sự kiện
  communicate/                   # Wi-Fi Station (TX 10 dBm) + HTTP WebServer (/, /api/data)
tools/analysis/                  # Script Python phân tích offline (FFT/PSD/Allan) — Giai đoạn 6
docs/                            # Số liệu CSV, biểu đồ và báo cáo năng lượng — Giai đoạn 6
```

---

## 4. Hướng dẫn cài đặt, cấu hình & nạp firmware

### Yêu cầu môi trường
- **ESP-IDF v6.0.2** (Linux hoặc Windows ESP-IDF Tools Installer / VSCode ESP-IDF Extension).

### Bước 1: Clone dự án & tạo cấu hình Wi-Fi cục bộ (bảo mật)
```bash
git clone https://github.com/danysn/TKADD-Weather_Station.git
cd EMSY
cp sdkconfig.defaults.local.example sdkconfig.defaults.local   # Windows: copy sdkconfig.defaults.local.example sdkconfig.defaults.local
```
Mở `sdkconfig.defaults.local` và điền `CONFIG_TKADD_WIFI_SSID` / `CONFIG_TKADD_WIFI_PASSWORD` của bạn. File này đã nằm trong `.gitignore`.

### Bước 2: Chọn target, build & nạp firmware
- **Trên Linux:**
  ```bash
  source ~/esp32_projects/esp-idf/export.sh
  idf.py set-target esp32c3
  idf.py build
  idf.py -p /dev/ttyACM0 flash monitor
  ```
- **Trên Windows (ESP-IDF PowerShell):**
  ```powershell
  idf.py set-target esp32c3
  idf.py build
  idf.py -p COMx flash monitor   # thay COMx bằng cổng COM thực tế
  ```

---

## 5. Vận hành & Kiểm thử

- **Cấu hình tham số:** Chạy `idf.py menuconfig` → `TKADD Configuration` để chỉnh chế độ (`DEMO` / `LOGGER`), bật `Enable CSV output on Serial Monitor`, hoặc đổi chân GPIO / ngưỡng sự kiện.
- **WebServer (chế độ DEMO):** Sau khi mạch kết nối Wi-Fi, xem địa chỉ IP in trên Serial Monitor (`WiFi connected | IP=192.168.x.x`), mở trình duyệt trên máy tính hoặc điện thoại cùng mạng tại:
  - `http://<IP>/` — Giao diện giám sát nhà kính & 3 đồ thị xu hướng.
  - `http://<IP>/api/data` — API JSON trả về mẫu mới nhất, RSSI và lịch sử mẫu gần nhất.

---

## 6. Tài liệu liên quan

- [TKADD Design Document.md](TKADD%20Design%20Document.md) — Đặc tả kiến trúc và kế hoạch triển khai chi tiết theo từng giai đoạn.
