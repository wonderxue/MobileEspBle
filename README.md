# MobileEspBle

ESP32-S3 蓝牙配网 + WiFi OTA + BLE OTA 工程。

## 功能

- BLE 配网（服务 `0xFF00`）
- BLE 状态服务（`0xFF10`：WiFi 连接状态 + IP）
- hello world 计数（每秒 +1）
- WiFi 网页 OTA（美化 UI + 从 README 解析固件链接）
- BLE OTA（`esp_ota_service`，GATT `0x8018`）
- 切换到上一分区（`0xFF20/0xFF21`）

## 📦 最新 OTA 固件

<!-- OTA_FW_URL -->

**最新固件：** [esp32s3_ble_ota.bin](https://github.com/wonderxue/MobileEspBle/releases/latest/download/esp32s3_ble_ota.bin)

**最新固件：** [esp32s3_ble_ota.bin](https://github.com/wonderxue/MobileEspBle/releases/latest/download/esp32s3_ble_ota.bin)

（首次推送后，GitHub Actions 会自动把最新固件链接写到这里）