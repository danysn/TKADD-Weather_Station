**Đây là gì?**

* Đây là dự án nhúng của nhóm TKADD về thu dữ liệu thời tiết.  
* Dự án sẽ thu thập 3 loại dữ liệu là Nhiệt độ, Độ ẩm và Áp suất; dự án sử dụng vi điều khiển là Seeed Studio XIAO ESP32-C3 và module ngoại vi kép AHT20 \+ BMP280. Dự án cũng sử dụng thêm màn hình LCD độ phân giải QVGA (240x320) để tiện quan sát trong các bài kiểm tra lấy mẫu nhanh.

**Ứng dụng thế nào?**

* Dùng để ghi nhận dữ liệu thời tiết trong các môi trường cần theo dõi liên tục với quy mô nhỏ như nhà kính,...

**Sơ đồ phân bổ GPIO:**

| ![][image1] *Sơ đồ phân bố GPIO và các loại tín hiệu truyền dẫn của vi điều khiển.* |  |
| :---: | :---: |
| **Tên tín hiệu** | **Chân cắm GPIO** |
| SDA | 6 |
| SCL | 7 |
| LCD\_CS | 5 |
| LCD\_DC | 4 |
| LCD\_RST | 3 |
| LCD\_MOSI | 10 |
| LCD\_CLK | 8 |

---

## Kế hoạch \- Plan

### 1\. Thông số & Quyết định kiến trúc đã chốt (v1.0 → v2.0)

- **Tên dự án:** **TKADD** (device\_id mặc định: tkadd-node1).  
- **Phần cứng:** Seeed Studio XIAO ESP32-C3 (4MB Flash, kết nối USB-C qua USB Serial/JTAG tích hợp), module kép **AHT20 \+ BMP280** (SDA \= GPIO6, SCL \= GPIO7, nguồn 3.3V trực tiếp), màn hình **ST7789VW** (CS \= 5, DC \= 4, RST \= 3, MOSI \= 10, CLK \= 8, đèn nền nối 3.3V).  
- **Môi trường phát triển:** **ESP-IDF v6.0.2** tại \~/esp32\_projects/esp-idf/export.sh (kích hoạt qua alias runenv).  
- **Chiến lược triển khai:**  
  - **v1.0 ("Chạy được trước, tối ưu sau"):** Cắm cáp USB liên tục để kiểm thử từng bước trên **Serial Monitor**. Ưu tiên **Hướng A**: Cảm biến → Xử lý/Phân tích → **Wi-Fi WebServer nhúng trên ESP32** → **BLE Advertising \+ Deep Sleep** → **LCD ST7789VW** (tham khảo \~/Projects/ESP32-CAM/DanysnXD/components/display/st7789.{c,h}, bỏ phần pcf8575) → **Phân tích offline (FFT/PSD/Allan) & Đánh giá năng lượng**.  
  - **v2.0 (Tối ưu & mở rộng):** Sau khi v1.0 ổn định, chuyển sang **MQTT Client \+ Broker cloud** (nếu cần), bổ sung DISPLAY\_DETECT / SENSOR\_PWR và tối ưu triệt để để chạy **pin Li-Po 3.7V** lâu dài.

---

### 2\. Kế hoạch triển khai chi tiết theo giai đoạn

#### Giai đoạn 0: Khởi tạo Git, Môi trường & Khung dự án ESP-IDF

1. **Khởi tạo Git & bảo mật cấu hình:**  
   - Khởi tạo kho Git tại /home/danysn/Projects/EMSY, tạo .gitignore (loại trừ build/, sdkconfig, sdkconfig.defaults.local, file log/CSV tạm).  
2. **Tạo cấu trúc thư mục chuẩn (theo README.md §4):**  
   - main/, components/{sensor\_types,i2c\_bus,aht20,bmp280,temperature,humidity,pressure,analysis,communicate,power\_mgr,display}/, tools/analysis/, docs/.  
3. **Cấu hình sdkconfig.defaults & Kconfig:**  
   - Target esp32c3 (Flash 4MB, console USB Serial/JTAG), cấu hình log mức hợp lý, tạo Kconfig.projbuild cho các tham số: chu kỳ đo, ngưỡng sự kiện, hệ số EMA α, chế độ vận hành (DEMO\_WEBSERVER / LOGGER\_BLE\_SLEEP), thông tin Wi-Fi cục bộ (sdkconfig.defaults.local).  
4. **Chốt giao diện dữ liệu dùng chung:**  
   - Tạo components/sensor\_types/include/sensor\_types.h định nghĩa env\_sample\_t (dùng số nguyên fixed-point: temp\_c\_x100, rh\_x100, press\_pa\_x10, t\_rel\_s, seq, flags).  
- **Kiểm thử (Monitor):** Chạy runenv, idf.py set-target esp32c3, idf.py build sạch lỗi; nạp lên board và kiểm tra Monitor in thông tin khởi động (esp32c3, 1 core, flash=4 MB).

#### Giai đoạn 1: Bus I²C & Driver cảm biến (i2c\_bus, aht20, bmp280, temperature, humidity, pressure)

1. **components/i2c\_bus:**  
   - Bọc driver driver/i2c\_master.h của ESP-IDF v6.0.2 trên SDA=6, SCL=7.  
   - Viết hàm i2c\_bus\_scan() để tự động dò thiết bị trên bus (do chưa biết BMP280 dùng 0x76 hay 0x77).  
2. **components/aht20:**  
   - Hiện thực aht20\_init(), aht20\_start(), aht20\_read(), aht20\_deinit().  
   - Kiểm tra bit hiệu chuẩn khi init, gửi lệnh đo 0xAC 0x33 0x00, tách pha start/read để không chờ bận (đảm bảo ≥ 80 ms), kiểm tra **CRC8** (đa thức 0x31, init 0xFF), chuyển đổi 20-bit RH & T kèm chú thích công thức vật lý.  
3. **components/bmp280:**  
   - Tự dò địa chỉ 0x76 / 0x77, kiểm tra Chip ID (0x58), đọc hệ số hiệu chuẩn dig\_T1..T3, dig\_P1..P9 (0x88–0xA1).  
   - Cấu hình **forced mode**, hiện thực thuật toán bù số nguyên 32-bit theo datasheet Bosch (t\_fine trước, áp suất sau) kèm chú thích giải thích công thức.  
4. **temperature, humidity, pressure:**  
   - Chuẩn hóa đầu ra về fixed-point của env\_sample\_t (có thể kết hợp/đối chiếu nhiệt độ giữa AHT20 và BMP280).  
- **Kiểm thử (Monitor):** Monitor in danh sách địa chỉ I²C quét được (0x38 và 0x76/0x77), đọc song song 2 cảm biến mỗi 1–2s, hiển thị giá trị raw, trạng thái CRC OK, nhiệt độ (°C), độ ẩm (%RH) và áp suất (hPa) hợp lý.

#### Giai đoạn 2: Xử lý tín hiệu, Đại lượng suy ra & Phát hiện sự kiện (analysis)

1. **Lọc nhiễu (Median \+ EMA):**  
   - Lọc trung vị (Median) trên cửa sổ N mẫu ngắn để loại bỏ điểm nhiễu đột biến (outlier), sau đó đưa qua bộ lọc **EMA** với hệ số α cấu hình qua Kconfig.  
   - Lưu trạng thái EMA và lịch sử áp suất vào RTC\_DATA\_ATTR để bảo toàn qua deep sleep.  
2. **Đại lượng suy ra:**  
   - **Điểm sương (Magnus):** Td (°C).  
   - **Độ ẩm tuyệt đối:** AH (g/m³).  
   - **Độ cao ước tính:** từ áp suất và p0 cấu hình (mặc định 1013.25 hPa).  
   - **Xu hướng áp suất 3 giờ:** phân loại tăng/giảm nhanh/ổn định theo ngưỡng cấu hình.  
3. **Phát hiện sự kiện & Chế độ xuất CSV:**  
   - Đặt cờ flags khi nhiệt độ/độ ẩm/áp suất biến thiên vượt ngưỡng hoặc có mẫu lỗi.  
   - Thêm tùy chọn in log dạng CSV qua Monitor để phục vụ thu mẫu cho Giai đoạn 6\.  
- **Kiểm thử (Monitor):** Monitor in giá trị trước lọc vs sau lọc, điểm sương, độ ẩm tuyệt đối, độ cao; thổi hơi ấm/ẩm vào cảm biến để kiểm tra cờ sự kiện kích hoạt đúng ngưỡng.

#### Giai đoạn 3: Wi-Fi & WebServer nhúng trên ESP32 (communicate — Nhánh v1.0)

1. **Kết nối Wi-Fi Station:**  
   - Cấu hình SSID/mật khẩu qua menuconfig hoặc sdkconfig.defaults.local (không hard-code trong source).  
   - Tự động kết nối lại khi mất mạng, in IP và RSSI ra Serial Monitor.  
2. **HTTP WebServer (esp\_http\_server):**  
   - Endpoint GET /: Trang web HTML/JS nhúng gọn nhẹ hiển thị thông số thời tiết, đại lượng suy ra, xu hướng áp suất, trạng thái sự kiện và RSSI, tự động cập nhật định kỳ.  
   - Endpoint GET /api/data: Trả về JSON chuẩn (id, seq, t, rh, p, dew, ah, alt, ev, rssi).  
3. **Bộ đệm lịch sử ngắn:**  
   - Lưu vòng N mẫu gần nhất trong RAM để hiển thị biểu đồ xu hướng trực tiếp trên trang web.  
- **Kiểm thử (Monitor \+ Trình duyệt):** Monitor in IP của ESP32; mở trình duyệt trên máy tính/điện thoại cùng mạng Wi-Fi truy cập http\://\<IP\>/ thấy số liệu cập nhật mượt và khớp hoàn toàn với log Monitor.

#### Giai đoạn 4: BLE Advertising & Deep Sleep (communicate, power\_mgr)

1. **Nhánh BLE Advertising:**  
   - Dùng BLE advertising không kết nối (UUID 0x181A — Environmental Sensing), gói tin \~10 byte (temp \| rh \| press \| seq, nằm gọn trong 31 byte), tên quảng bá TKADD-node1, giới hạn công suất phát khoảng \~10 mW (tương tự Wi-Fi 10 dBm) để an toàn với anten DIY.  
2. **Quản lý năng lượng (components/power\_mgr):**  
   - Đo thời gian thức từng pha bằng esp\_timer, lưu/khôi phục bộ đếm seq và trạng thái lọc trong RTC memory.  
   - Giải phóng ngoại vi/radio trước khi gọi esp\_deep\_sleep\_start().  
3. **Chế độ LOGGER:**  
   - Chu trình khép kín: WAKE → đo song song AHT20+BMP280 → lọc & suy ra → kiểm tra sự kiện → phát BLE → lưu RTC → DEEP SLEEP. (Khi test đặt chu kỳ ngủ 10–15s; khi chạy thực tế đặt 10 phút).  
- **Kiểm thử (Monitor \+ nRF Connect):** Monitor in thời gian thức (ms) và thông báo vào deep sleep; sau 10–15s mạch tự wake với seq tăng liên tục. Dùng ứng dụng **nRF Connect** trên điện thoại bắt được gói 0x181A đúng giá trị đo.

#### Giai đoạn 5: Màn hình LCD ST7789VW (display)

1. **Chuyển thể driver:**  
   - Lấy st7789.c / st7789.h từ \~/Projects/ESP32-CAM/DanysnXD/components/display/, lược bỏ hoàn toàn phụ thuộc pcf8575.  
   - Cấu hình chân SPI theo sơ đồ TKADD (CS=5, DC=4, RST=3, MOSI=10, CLK=8), đèn nền nối cố định 3.3V.  
2. **Giao diện hiển thị DEMO:**  
   - Vẽ các thông số chính (Nhiệt độ, Độ ẩm, Áp suất, Điểm sương, Xu hướng, IP WebServer / BLE, trạng thái sự kiện) cập nhật 1 Hz khi chạy ở chế độ DEMO (cắm USB).  
- **Kiểm thử (LCD \+ Monitor):** LCD hiển thị đúng màu, đúng hướng, không nhấp nháy; số liệu trên màn hình khớp với Monitor và WebServer.

#### Giai đoạn 6: Phiên đặc trưng hóa offline & Đánh giá năng lượng (tools/analysis, docs/power.md)

1. **Phiên đặc trưng hóa offline:**  
   - Bật chế độ xuất CSV qua Monitor, thu liên tục vài nghìn mẫu, lưu file CSV vào docs/.  
   - Viết script Python trong tools/analysis/ để tính độ lệch chuẩn, **PSD/FFT**, **Allan deviation**; dùng kết quả này để chốt tham số tối ưu cho oversampling BMP280, bộ lọc IIR và α của EMA.  
2. **Đo & ước tính năng lượng (docs/power.md):**  
   - Đo dòng ngủ (µA) bằng **phương pháp xả tụ 470 µF \+ đồng hồ Aneng M118A** (có hiệu chuẩn qua tải điện trở biết trước).  
   - Đo chính xác thời gian từng pha thức (boot, đo, xử lý, BLE/Wi-Fi, tắt) trực tiếp bằng esp\_timer trên firmware; kết hợp dòng tiêu thụ tham chiếu từ datasheet ESP32-C3/AHT20/BMP280 để tính I\_tb và ước tính tuổi thọ cho pin Li-Po 3.7V.
   - Ghi chú minh bạch từng con số trong docs/power.md: mục nào **\[ĐO\]** và mục nào **\[ƯỚC TÍNH\]**.  
- **Kiểm thử:** Có đầy đủ biểu đồ FFT/Allan, bảng đánh giá năng lượng hoàn chỉnh phục vụ báo cáo giảng viên.

---

### 3\. Lộ trình v2.0 (Sau khi v1.0 hoàn thành)

- Chuyển nhánh Wi-Fi từ WebServer sang **MQTT Client** đẩy dữ liệu lên Broker cloud miễn phí \+ Dashboard riêng (như README.md §6.2), kèm bộ đệm NVS gửi bù khi mất kết nối.  
- Bổ sung mạch/chân DISPLAY\_DETECT để tự động chuyển chế độ DEMO/LOGGER khi chạy thử nghiệm bằng **pin Li-Po 3.7V** dài ngày.