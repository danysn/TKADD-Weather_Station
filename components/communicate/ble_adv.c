#include <string.h>
#include "sdkconfig.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "esp_log.h"
#include "nvs_flash.h"
#include "communicate.h"

static const char *TAG = "ble_adv";

#ifdef CONFIG_BT_NIMBLE_ENABLED

#include "esp_bt.h"
#include "nimble/nimble_port.h"
#include "nimble/nimble_port_freertos.h"
#include "host/ble_hs.h"
#include "host/util/util.h"

static SemaphoreHandle_t s_ble_sync_sem = NULL;
static uint8_t s_own_addr_type = BLE_OWN_ADDR_PUBLIC;

static void ble_on_sync(void)
{
    int rc = ble_hs_id_infer_auto(0, &s_own_addr_type);
    if (rc != 0) {
        ESP_LOGW(TAG, "ble_hs_id_infer_auto failed rc=%d; fallback PUBLIC", rc);
        s_own_addr_type = BLE_OWN_ADDR_PUBLIC;
    }
    if (s_ble_sync_sem != NULL) {
        xSemaphoreGive(s_ble_sync_sem);
    }
}

static void ble_on_reset(int reason)
{
    ESP_LOGW(TAG, "NimBLE host reset (reason=%d)", reason);
}

static void ble_host_task(void *param)
{
    (void)param;
    nimble_port_run();
    nimble_port_freertos_deinit();
}

/*
 * Build 31-byte max non-connectable BLE advertising packet:
 *   [Flags: 3B]
 *   [Complete Local Name: 2 + name_len (max 11B)]
 *   [Service Data 16-bit UUID 0x181A: 2 + 2 + 11 = 15B]
 * Total <= 3 + 13 + 15 = 31 bytes.
 *
 * 11-byte 0x181A payload layout (little-endian):
 *   [0..1] int16_t  temp_c_x100   (0.01 degC)
 *   [2..3] uint16_t rh_x100       (0.01 %RH)
 *   [4..7] uint32_t press_pa_x10  (0.1 Pa)
 *   [8..9] uint16_t seq           (sample sequence number)
 *   [10]   uint8_t  bat_status    (0..100 = SoC %, bit7 = event/low-bat alert, 0x7F = N/A)
 */
static size_t build_adv_packet(uint8_t *buf, size_t max_len,
                               const env_sample_t *sample,
                               const battery_status_t *bat)
{
    size_t idx = 0;

    /* 1. Flags (LE General Discoverable, BR/EDR Not Supported) */
    if (idx + 3 > max_len) {
        return 0;
    }
    buf[idx++] = 0x02;
    buf[idx++] = 0x01;
    buf[idx++] = 0x06;

    /* 2. Complete Local Name (clamped to 11 chars to guarantee <= 31B total) */
    const char *name = CONFIG_TKADD_DEVICE_ID;
    size_t name_len = strlen(name);
    if (name_len > 11) {
        name_len = 11;
    }
    if (idx + 2 + name_len <= max_len) {
        buf[idx++] = (uint8_t)(1 + name_len);
        buf[idx++] = 0x09; /* Complete Local Name */
        memcpy(&buf[idx], name, name_len);
        idx += name_len;
    }

    /* 3. Service Data - 16-bit UUID 0x181A (Environmental Sensing) */
    uint8_t payload[11];
    int16_t  t_val = sample->temp_c_x100;
    uint16_t h_val = sample->rh_x100;
    uint32_t p_val = sample->press_pa_x10;
    uint16_t s_val = sample->seq;

    payload[0] = (uint8_t)(t_val & 0xFF);
    payload[1] = (uint8_t)((t_val >> 8) & 0xFF);
    payload[2] = (uint8_t)(h_val & 0xFF);
    payload[3] = (uint8_t)((h_val >> 8) & 0xFF);
    payload[4] = (uint8_t)(p_val & 0xFF);
    payload[5] = (uint8_t)((p_val >> 8) & 0xFF);
    payload[6] = (uint8_t)((p_val >> 16) & 0xFF);
    payload[7] = (uint8_t)((p_val >> 24) & 0xFF);
    payload[8] = (uint8_t)(s_val & 0xFF);
    payload[9] = (uint8_t)((s_val >> 8) & 0xFF);

    uint8_t bat_byte = 0x7F; /* N/A when battery not connected */
    if (bat != NULL && bat->valid) {
        bat_byte = (bat->soc_pct > 100) ? 100 : bat->soc_pct;
        if (bat->is_low) {
            bat_byte |= 0x80;
        }
    }
    if (sample->flags & ENV_FLAG_EVENT) {
        bat_byte |= 0x80;
    }
    payload[10] = bat_byte;

    if (idx + 4 + sizeof(payload) <= max_len) {
        buf[idx++] = (uint8_t)(1 + 2 + sizeof(payload));
        buf[idx++] = 0x16; /* Service Data - 16-bit UUID */
        buf[idx++] = 0x1A; /* 0x181A little-endian */
        buf[idx++] = 0x18;
        memcpy(&buf[idx], payload, sizeof(payload));
        idx += sizeof(payload);
    }

    return idx;
}

esp_err_t communicate_ble_advertise_once(const env_sample_t *sample,
                                         const battery_status_t *bat,
                                         uint32_t duration_ms)
{
    if (sample == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    if (duration_ms < 200) {
        duration_ms = 200;
    }

    esp_err_t ret = nvs_flash_init();
    if (ret == ESP_ERR_NVS_NO_FREE_PAGES || ret == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        ret = nvs_flash_init();
    }
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "nvs_flash_init failed: %s", esp_err_to_name(ret));
        return ret;
    }

    s_ble_sync_sem = xSemaphoreCreateBinary();
    if (s_ble_sync_sem == NULL) {
        return ESP_ERR_NO_MEM;
    }

    ret = nimble_port_init();
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "nimble_port_init failed: %s", esp_err_to_name(ret));
        vSemaphoreDelete(s_ble_sync_sem);
        s_ble_sync_sem = NULL;
        return ret;
    }

    /* Cap BLE TX power to +9 dBm (~8 mW) for DIY antenna safety */
    esp_err_t pwr_adv = esp_ble_tx_power_set(ESP_BLE_PWR_TYPE_ADV, ESP_PWR_LVL_P9);
    esp_err_t pwr_def = esp_ble_tx_power_set(ESP_BLE_PWR_TYPE_DEFAULT, ESP_PWR_LVL_P9);
    ESP_LOGI(TAG, "BLE TX power capped to +9 dBm (adv=%s, def=%s)",
             esp_err_to_name(pwr_adv), esp_err_to_name(pwr_def));

    ble_hs_cfg.sync_cb = ble_on_sync;
    ble_hs_cfg.reset_cb = ble_on_reset;

    nimble_port_freertos_init(ble_host_task);

    if (xSemaphoreTake(s_ble_sync_sem, pdMS_TO_TICKS(2000)) != pdTRUE) {
        ESP_LOGE(TAG, "Timed out waiting for NimBLE host sync");
        nimble_port_stop();
        nimble_port_deinit();
        vSemaphoreDelete(s_ble_sync_sem);
        s_ble_sync_sem = NULL;
        return ESP_ERR_TIMEOUT;
    }

    uint8_t adv_data[31];
    size_t adv_len = build_adv_packet(adv_data, sizeof(adv_data), sample, bat);
    int rc = ble_gap_adv_set_data(adv_data, (uint8_t)adv_len);
    if (rc != 0) {
        ESP_LOGE(TAG, "ble_gap_adv_set_data failed rc=%d (len=%u)", rc, (unsigned)adv_len);
    } else {
        struct ble_gap_adv_params adv_params;
        memset(&adv_params, 0, sizeof(adv_params));
        adv_params.conn_mode = BLE_GAP_CONN_MODE_NON;
        adv_params.disc_mode = BLE_GAP_DISC_MODE_GEN;
        adv_params.itvl_min = 0x00A0; /* 100 ms (units of 0.625 ms) */
        adv_params.itvl_max = 0x00C0; /* 120 ms */

        rc = ble_gap_adv_start(s_own_addr_type, NULL, (int32_t)duration_ms, &adv_params, NULL, NULL);
        if (rc != 0) {
            ESP_LOGE(TAG, "ble_gap_adv_start failed rc=%d", rc);
        } else {
            ESP_LOGI(TAG, "BLE adv started | name=%s uuid=0x181A len=%uB dur=%lums seq=%u",
                     CONFIG_TKADD_DEVICE_ID, (unsigned)adv_len, (unsigned long)duration_ms, sample->seq);
            vTaskDelay(pdMS_TO_TICKS(duration_ms + 50));
            ble_gap_adv_stop();
        }
    }

    int stop_rc = nimble_port_stop();
    if (stop_rc == 0) {
        nimble_port_deinit();
    } else {
        ESP_LOGW(TAG, "nimble_port_stop returned %d", stop_rc);
    }

    vSemaphoreDelete(s_ble_sync_sem);
    s_ble_sync_sem = NULL;
    return (rc == 0) ? ESP_OK : ESP_FAIL;
}

#else /* !CONFIG_BT_NIMBLE_ENABLED */

esp_err_t communicate_ble_advertise_once(const env_sample_t *sample,
                                         const battery_status_t *bat,
                                         uint32_t duration_ms)
{
    (void)sample;
    (void)bat;
    (void)duration_ms;
    ESP_LOGW(TAG, "BLE NimBLE is disabled in sdkconfig; skipping BLE advertisement");
    return ESP_ERR_NOT_SUPPORTED;
}

#endif
