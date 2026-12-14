#ifndef COMMUNICATE_H
#define COMMUNICATE_H

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"
#include "sensor_types.h"
#include "analysis.h"
#include "battery.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Initialize Wi-Fi Station (using CONFIG_TKADD_WIFI_SSID/PASSWORD)
 *        and start auto-reconnect handling.
 */
esp_err_t communicate_wifi_init(void);

/**
 * @brief Check whether Wi-Fi Station currently has an IP address.
 */
bool communicate_wifi_is_connected(void);

/**
 * @brief Get current AP RSSI in dBm (returns -127 if disconnected).
 */
int8_t communicate_wifi_get_rssi(void);

/**
 * @brief Copy current IPv4 string into buf (e.g. "192.168.1.45").
 */
void communicate_wifi_get_ip(char *buf, size_t buf_len);

/**
 * @brief Get cumulative number of Wi-Fi STA disconnect events since boot.
 */
uint32_t communicate_wifi_get_disconnect_count(void);

/**
 * @brief Get last Wi-Fi STA disconnect reason code (-1 if none).
 */
int communicate_wifi_get_last_disconnect_reason(void);

/**
 * @brief Start embedded HTTP WebServer (GET / and GET /api/data).
 */
esp_err_t communicate_webserver_start(void);

/**
 * @brief Update latest sample & append to WebServer history ring buffer.
 */
void communicate_webserver_update(const env_sample_t *filt,
                                  const analysis_derived_t *derived);

/**
 * @brief Update latest battery status exposed via WebServer /api/data.
 */
void communicate_webserver_update_battery(const battery_status_t *bat);

/**
 * @brief Initialize BLE NimBLE (TX capped at +9 dBm for DIY antenna safety),
 *        broadcast one non-connectable Environmental Sensing (0x181A) burst
 *        for duration_ms, then cleanly deinitialize BLE before deep sleep.
 */
esp_err_t communicate_ble_advertise_once(const env_sample_t *sample,
                                         const battery_status_t *bat,
                                         uint32_t duration_ms);

#ifdef __cplusplus
}
#endif

#endif /* COMMUNICATE_H */
