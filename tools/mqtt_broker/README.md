# TKADD V2.1 — Local Mosquitto LAN Broker

Broker thuần chuyển tin phục vụ phát triển & kiểm thử V2.1 trên mạng LAN (port `1883` MQTT TCP và `9001` WebSockets).

## 1. Khởi chạy / Dừng Broker
```bash
cd tools/mqtt_broker
docker compose up -d          # Khởi chạy nền
docker compose logs -f        # Xem log kết nối & LWT
docker compose down           # Dừng và gỡ container
```

## 2. Lắng nghe toàn bộ topic TKADD
```bash
docker exec -it tkadd-mosquitto mosquitto_sub -h localhost -t 'tkadd/#' -v
```

## 3. Gửi lệnh điều khiển từ xa tới `tkadd-node1`
```bash
# Đổi cây trồng sang Dâu tây (đồng bộ ngay LCD + WebServer + Status)
docker exec tkadd-mosquitto mosquitto_pub -h localhost -t 'tkadd/tkadd-node1/cmd' \
  -m '{"cmd_id":"1","crop":"strawberry"}'

# Đổi chu kỳ publish MQTT sang 5 giây (5000 ms)
docker exec tkadd-mosquitto mosquitto_pub -h localhost -t 'tkadd/tkadd-node1/cmd' \
  -m '{"cmd_id":"2","interval_ms":5000}'

# Yêu cầu gửi mẫu tức thì
docker exec tkadd-mosquitto mosquitto_pub -h localhost -t 'tkadd/tkadd-node1/cmd' \
  -m '{"cmd_id":"3","measure_now":true}'

# Kiểm tra phản hồi (ping -> pong + republish status)
docker exec tkadd-mosquitto mosquitto_pub -h localhost -t 'tkadd/tkadd-node1/cmd' \
  -m '{"cmd_id":"4","ping":true}'

# Gửi lệnh sai để kiểm tra phản hồi lỗi (ok:false)
docker exec tkadd-mosquitto mosquitto_pub -h localhost -t 'tkadd/tkadd-node1/cmd' \
  -m '{"cmd_id":"5","crop":"banana"}'
```
