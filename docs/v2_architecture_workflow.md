# TKADD V2 — Tài liệu Kiến trúc & Quy trình Vận hành Luồng dữ liệu 2 chiều

Tài liệu này giải thích rõ **cách toàn bộ hệ thống TKADD V2 hoạt động từ bên trong** — từng thành phần làm gì, dữ liệu đi qua đâu, lệnh điều khiển quay về ra sao, và vì sao hệ thống được tách lớp như vậy.

---

## 1. Tổng quan Kiến trúc 4 tầng & Nguyên tắc tách vai trò

```mermaid
flowchart LR
    subgraph EDGE["1. Thiết bị biên (ESP32-C3)"]
        S["AHT20 + BMP280<br/>Battery ADC"] --> A["Lọc Median + EMA<br/>Tính Td, AH, Alt"]
        A --> M["MQTT Client<br/>(mqtt_app.c)"]
        M --> LCD["LCD ST7789VW<br/>& WebServer LAN"]
    end

    subgraph BROKER["2. Máy chủ trung gian (MQTT Broker)"]
        B["Mosquitto LAN (V2.1–V2.2)<br/>→ EMQX Cloud TLS (V2.3)<br/><i>Chỉ chuyển tin, KHÔNG lưu DB</i>"]
    end

    subgraph SERVER["3. Tầng ứng dụng (tools/v2_server)"]
        SUB["Python Subscriber<br/>(subscriber.py)"] --> DB[("SQLite WAL<br/>tkadd.db")]
        DB --> WEB["Dashboard Server<br/>(dashboard.py)"]
        WEB -- "POST /api/cmd" --> SUB
    end

    subgraph USER["4. Người dùng"]
        UI["Trình duyệt PC / Điện thoại<br/>Biểu đồ · Điều khiển · Tải CSV"]
    end

    M -- "Publish: telemetry, status, ack" --> B
    B -- "Subscribe: telemetry, status, ack" --> SUB
    SUB -- "Publish: cmd" --> B
    B -- "Subscribe: cmd" --> M
    WEB <--> UI
```

### Vì sao tách rõ 4 tầng thay vì gộp chung?
| Tầng | Trách nhiệm duy nhất | Lý do kỹ thuật |
| :--- | :--- | :--- |
| **ESP32-C3 (Edge)** | Đo cảm biến, lọc nhiễu, hiển thị LCD, đẩy telemetry, nhận lệnh `cmd`. | Flash/RAM hạn chế, có thể vào **Deep Sleep** để tiết kiệm pin → không thể gánh lưu trữ lịch sử dài ngày. |
| **MQTT Broker** | **Chỉ chuyển phát tin nhắn (Pub/Sub)**, giữ cờ `retain` và phát `LWT`. | Giúp ESP32 và Người dùng **không cần biết IP của nhau**, vượt NAT/router dễ dàng khi lên Cloud miễn phí (V2.3). |
| **Subscriber + SQLite** | Hứng mọi bản tin từ Broker, tính thêm `VPD` & nhịp mẫu `Δt`, ghi bền vững vào `SQLite` và xuất `CSV`. | Ngay cả khi ESP32 tắt nguồn, reset hay ngủ Deep Sleep, **toàn bộ lịch sử dữ liệu vẫn còn nguyên trong DB**. |
| **Dashboard Web** | Đọc DB vẽ biểu đồ, hiển thị trạng thái Online/LWT, cung cấp nút bấm gửi lệnh điều khiển từ xa. | Người dùng thao tác trực quan bằng trình duyệt mà không cần gõ lệnh terminal; tách biệt giao diện với tầng thu thập dữ liệu. |

---

## 2. Bản đồ 4 Topic MQTT & Cơ chế Giao thức

Mọi bản tin đi theo quy ước `<prefix>/<device_id>/<loại>` (mặc định `tkadd/tkadd-node1/...`) để sau này gắn thêm `tkadd-node2`, `tkadd-node3` không bị đụng nhau:

| Topic | Chiều truyền | QoS | Retain | Vai trò |
| :--- | :--- | :---: | :---: | :--- |
| `tkadd/<id>/telemetry` | ESP32 → Broker → Subscriber | **1** | `false` | Dữ liệu đo môi trường định kỳ (nhiệt độ, độ ẩm, áp suất, pin, RSSI, cây trồng, chu kỳ hiện tại). |
| `tkadd/<id>/status` | ESP32 → Broker → Subscriber | **1** | **`true`** | Trạng thái sống/chết (`online: true/false`) + cấu hình hiện hành. Nhờ `retain=true`, ai mở sau cũng thấy ngay trạng thái mới nhất. |
| `tkadd/<id>/cmd` | Dashboard → Broker → ESP32 | **1** | `false` *(V2.4 dùng `true` cho Deep Sleep)* | Lệnh điều khiển từ xa gửi xuống thiết bị (`crop`, `interval_ms`, `measure_now`, `ping`). |
| `tkadd/<id>/ack` | ESP32 → Broker → Subscriber | **1** | `false` | Xác nhận thực thi lệnh kèm `cmd_id` và `ok: true/false` để khép kín vòng điều khiển. |

> **Giải thích ngắn 3 khái niệm cốt lõi của MQTT:**
> - **QoS 1 (At Least Once):** Bên gửi chờ gói `PUBACK` từ Broker; nếu mạng chập chờn sẽ tự gửi lại → không bị rớt âm thầm như QoS 0.
> - **Retain = true:** Broker giữ lại đúng **1 bản tin cuối cùng** trên topic đó trong RAM để bất kỳ Subscriber nào kết nối sau đều nhận ngay tức thì.
> - **LWT (Last Will and Testament — "Di chúc"):** Khi ESP32 kết nối, nó dặn trước Broker: *"Nếu quá `1.5 × keepalive` không thấy tôi trả lời mà không chào tạm biệt, hãy tự thay tôi đăng bản tin `{"id":"tkadd-node1","online":false}` lên topic `status` với cờ `retain=true`."*

---

## 3. Quy trình Khởi động & Kết nối (Boot Sequence)

1. **ESP32-C3 khởi động ([main.c](../main/main.c)):**
   - Khởi tạo I²C (`AHT20` + `BMP280`), ADC đo pin (`GPIO2`), bộ lọc Median/EMA và LCD `ST7789VW`.
   - Khởi chạy Wi-Fi Station ([wifi_sta.c](../components/communicate/wifi_sta.c)): giới hạn công suất phát `10 dBm` (~10 mW, an toàn anten DIY) và tắt modem-sleep (`WIFI_PS_NONE`) ở chế độ DEMO để độ trễ TCP/MQTT luôn thấp (~20–30 ms).
   - Khởi tạo `communicate_mqtt_init("DEMO")` ([mqtt_app.c](../components/communicate/mqtt_app.c)): cấu hình Broker URI, `keepalive = 15s`, đăng ký **LWT**, chờ sự kiện `IP_EVENT_STA_GOT_IP`.
2. **Ngay khi có IP Wi-Fi:**
   - ESP32 mở kết nối TCP tới Broker (`192.168.1.18:1883` ở V2.1–V2.2; hoặc TLS `:8883` ở V2.3).
   - Khi sự kiện `MQTT_EVENT_CONNECTED` kích hoạt:
     1. ESP32 tự động **Subscribe** vào `tkadd/tkadd-node1/cmd` (QoS 1) để sẵn sàng nhận lệnh.
     2. ESP32 **Publish** bản tin `status` (`online: true`, `retain=1`) lên `tkadd/tkadd-node1/status`.
3. **Phía Server ([run_server.py](../tools/v2_server/run_server.py)):**
   - Mở/khởi tạo file `tools/v2_server/data/tkadd.db` ở chế độ **SQLite WAL** (cho phép Subscriber ghi và Dashboard đọc đồng thời không khóa lẫn nhau).
   - `subscriber.py` kết nối Broker, đăng ký wildcard `tkadd/+/{telemetry,status,ack}` → nhận ngay bản tin `status` retained của ESP32 và cập nhật trạng thái `ONLINE`.
   - `dashboard.py` mở cổng HTTP `8080` phục vụ giao diện Web và REST API.

---

## 4. Luồng Dữ liệu Chiều lên (Telemetry Uplink)

```mermaid
sequenceDiagram
    participant ESP as ESP32-C3 (main.c + mqtt_app.c)
    participant BRK as MQTT Broker (Mosquitto/EMQX)
    participant SUB as Python Subscriber
    participant DB as SQLite (tkadd.db)
    participant UI as Dashboard Web (Trình duyệt)

    loop Mỗi chu kỳ interval_ms (mặc định 2000ms)
        ESP->>ESP: Đọc AHT20+BMP280+ADC → Lọc Median+EMA → Cập nhật LCD
        ESP->>BRK: ENQUEUE PUBLISH tkadd/tkadd-node1/telemetry (QoS 1)
        BRK-->>ESP: PUBACK
        BRK->>SUB: Forward JSON telemetry
        SUB->>SUB: Tính VPD (kPa) & nhịp Δt (so với mẫu trước)
        SUB->>DB: INSERT INTO telemetry + UPDATE device_status
    end
    loop Mỗi 2 giây
        UI->>DB: GET /api/overview & GET /api/history (qua dashboard.py)
        DB-->>UI: Trạng thái ONLINE, Δt thực, 6 thẻ thông số, chuỗi lịch sử vẽ đồ thị
    end
```

### Điểm kỹ thuật quan trọng trên chiều lên:
- **Gửi không chặn (`esp_mqtt_client_enqueue`):** Vòng lặp chính `main.c` đẩy bản tin vào hàng đợi `outbox` (giới hạn `4096 B`) rồi quay lại cập nhật cảm biến/LCD ngay, không bao giờ bị treo nếu Wi-Fi chập chờn.
- **Tính `VPD` & `Δt` tại Subscriber ([storage.py](../tools/v2_server/storage.py)):**
  - `vpd_kpa`: Thiếu hụt áp suất hơi bão hòa tính theo công thức Tetens/Magnus (chỉ số vàng trong nhà kính).
  - `delta_s` (`Δt`): Khoảng thời gian thực tế (giây) giữa 2 bản tin liên tiếp từ cùng một thiết bị. Đây chính là thước đo trực quan để phân biệt **trạng thái thức (`Δt ≈ 2s`)** và **trạng thái ngủ Deep Sleep (`Δt ≈ 10s` hoặc `600s`)**.
- **Mẫu JSON thực tế trên `tkadd/tkadd-node1/telemetry`:**
  ```json
  {
    "id": "tkadd-node1", "mode": "DEMO", "seq": 48, "t_s": 49,
    "t": 32.88, "rh": 80.50, "p": 1007.44,
    "dew": 29.08, "ah": 28.52, "alt": 48.5, "trend": "STEADY",
    "ev": 0, "err": 0, "rssi": -48,
    "vbat_mv": 4251, "soc": 100, "bat_valid": 1,
    "crop": "melon", "interval_ms": 2000
  }
  ```

---

## 5. Luồng Điều khiển Chiều xuống (2-Way Remote Command: `cmd → ack`)

```mermaid
sequenceDiagram
    participant UI as Người dùng (Dashboard)
    participant API as dashboard.py (/api/cmd)
    participant SUB as subscriber.py
    participant DB as SQLite (cmd_log)
    participant BRK as MQTT Broker
    participant ESP as ESP32-C3 (mqtt_app.c)

    UI->>API: Click "Dâu tây" → POST /api/cmd {crop:"strawberry"}
    API->>SUB: send_command("tkadd-node1", {crop:"strawberry"})
    SUB->>DB: Ghi cmd_log (cmd_id="web-...", status="PENDING")
    SUB->>BRK: PUBLISH tkadd/tkadd-node1/cmd (QoS 1)
    Note over SUB: Chờ threading.Event tối đa 3.5s
    BRK->>ESP: Forward JSON cmd
    ESP->>ESP: Parse JSON (zero-heap) → crop_profile_set_by_key("strawberry")
    Note over ESP: LCD ST7789 + WebServer tự đổi sang DAU TAY ở nhịp kế tiếp
    ESP->>BRK: PUBLISH tkadd/tkadd-node1/ack {cmd_id, ok:true, msg:"applied"}
    ESP->>BRK: PUBLISH tkadd/tkadd-node1/status (retain=1, crop:"strawberry")
    BRK->>SUB: Forward ack & status
    SUB->>DB: Cập nhật cmd_log (ACK_OK, tính RTT ms) + device_status
    SUB-->>API: Đánh thức Event → trả JSON ACK + RTT
    API-->>UI: Hiện thanh xanh "ACK OK (RTT ~90 ms)" & đổi giao diện
```

### Các lệnh ESP32-C3 hỗ trợ hiện tại ([mqtt_app.c](../components/communicate/mqtt_app.c)):
| Trường JSON | Giá trị hợp lệ | Tác dụng trên ESP32-C3 |
| :--- | :--- | :--- |
| `"crop"` | `"melon"`, `"strawberry"`, `"vanilla"` | Đổi hồ sơ cây trồng runtime; **LCD + WebServer + Dashboard** đồng bộ đổi ngưỡng & màu cảnh báo ngay không cần reset. |
| `"interval_ms"` | `1000` .. `60000` (ms) | Thay đổi tức thì tốc độ bắn bản tin `telemetry` lên Broker (LCD vẫn mượt 1 Hz). |
| `"measure_now"` | `true` | Kích hoạt bắn 1 mẫu `telemetry` ngay lập tức ở vòng đo kế tiếp (`< 1.2s`), không cần chờ hết chu kỳ. |
| `"ping"` | `true` | Trả `ack` với `"msg":"pong"` và phát lại bản tin `status` hiện hành. |

*Nếu gửi sai cú pháp hoặc giá trị ngoài miền (ví dụ `crop: "banana"` hay `interval_ms: 999999`), ESP32 không bị treo mà trả về `ack` với `"ok": false` kèm lý do lỗi (`invalid_crop`, `interval_out_of_range`), được ghi nhận là `ACK_ERR` trong bảng `cmd_log`.*

---

## 6. Cơ chế Giám sát Sống/Chết Tự động (Keepalive & LWT)

1. ESP32 kết nối với `keepalive = 15 giây`. Khi không có dữ liệu gửi, client tự gửi gói `PINGREQ` định kỳ để báo còn sống.
2. Nếu ESP32 **mất nguồn đột ngột / rút cáp / rớt Wi-Fi** (không kịp gửi gói `DISCONNECT` êm):
   - Theo chuẩn MQTT 3.1.1, Broker đợi `1.5 × keepalive = 22.5 giây`.
   - Quá hạn không thấy gói tin → Broker tự cắt session và phát bản tin di chúc **LWT** `{"id":"tkadd-node1","online":false}` (với `retain = 1`) lên `tkadd/tkadd-node1/status`.
   - Subscriber nhận ngay LWT, cập nhật `device_status.online = 0` (nhưng **vẫn giữ nguyên** thông tin `crop`, `ip`, `mode` cũ và toàn bộ lịch sử `telemetry`).
   - Dashboard lập tức chuyển nhãn sang **`OFFLINE (LWT)`** màu đỏ.
3. Khi ESP32 có điện/Wi-Fi trở lại (~7 giây sau reset): nó tự kết nối lại và phát `status` với `"online": true` (`retain = 1`) đè lên bản tin LWT cũ → Dashboard tự sáng xanh **`ONLINE`** trở lại.

---

## 7. Cấu trúc Cơ sở dữ liệu SQLite (`tools/v2_server/data/tkadd.db`)

| Bảng | Mục đích | Cột nổi bật |
| :--- | :--- | :--- |
| **`telemetry`** | Lưu toàn bộ lịch sử đo môi trường | `received_at`, `device_id`, `mode`, `seq`, `delta_s` (`Δt`), `temp_c`, `rh`, `press_hpa`, `dew_c`, `ah_gm3`, `alt_m`, `vpd_kpa`, `trend`, `rssi`, `vbat_mv`, `soc`, `crop`, `interval_ms` |
| **`device_status`** | Lưu trạng thái mới nhất của từng node | `device_id` (PK), `online` (`1`/`0`), `mode`, `crop`, `interval_ms`, `ip`, `rssi`, `updated_at` |
| **`cmd_log`** | Nhật ký kiểm toán mọi lệnh 2 chiều | `cmd_id` (PK), `device_id`, `sent_at`, `payload_json`, `status` (`PENDING`/`ACK_OK`/`ACK_ERR`/`TIMEOUT`), `rtt_ms`, `ack_msg` |

Nút **Tải CSV** (`GET /api/export.csv`) trích xuất trực tiếp từ bảng `telemetry` theo khung thời gian chọn (`15 phút`, `1 giờ`, `24 giờ`, `Toàn bộ`), sẵn sàng mở bằng Excel hoặc nạp vào script Python phân tích FFT/Allan sau này.

---

## 8. Kết nối liền mạch sang các chặng tiếp theo

- **Sang V2.3 (EMQX Cloud Serverless miễn phí — TLS 8883):**
  - **Không cần sửa logic code!** Cả ESP32 (`mqtt_app.c` đã tự bật `esp_crt_bundle_attach` khi URI bắt đầu bằng `mqtts://`) và Python (`subscriber.py` đã hỗ trợ `--mqtt-tls --mqtt-port 8883 --mqtt-username --mqtt-password`) chỉ cần đổi tham số cấu hình là chạy thẳng qua Internet.
- **Sang V2.0 (`DISPLAY_DETECT` dùng cặp `10kΩ / 100kΩ` trên `GPIO5`) & V2.4 (Deep Sleep MQTT + Offline Buffer):**
  - Khi rút LCD, ESP32 tự vào **LOGGER mode** (thức mỗi 10s khi test / 10 phút khi triển khai pin, gửi telemetry rồi ngủ).
  - Trên Dashboard V2.2 hiện tại, bạn sẽ thấy trực tiếp **`MODE: LOGGER`** và **`Δt thực: 10.0s`** (so với `MODE: DEMO` và `Δt thực: 2.0s`), trong khi toàn bộ lịch sử vẫn được giữ nguyên vẹn trong SQLite!
