#include <string.h>
#include "sdkconfig.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/event_groups.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "esp_event.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "nvs_flash.h"
#include "communicate.h"

static const char *TAG = "wifi_sta";

static esp_netif_t *s_sta_netif = NULL;
static bool s_connected = false;
static char s_ip_str[16] = "0.0.0.0";
static uint32_t s_disconnect_count = 0;
static int s_last_disconnect_reason = -1;
static volatile bool s_stopping = false;
static esp_event_handler_instance_t s_wifi_evt_inst = NULL;
static esp_event_handler_instance_t s_ip_evt_inst = NULL;
static bool s_wifi_inited = false;

static void wifi_event_handler(void *arg, esp_event_base_t event_base,
                               int32_t event_id, void *event_data)
{
    if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_START) {
        /* Cap TX power to 10 dBm (~10 mW, unit = 0.25 dBm) for DIY antenna safety */
        esp_err_t pwr_err = esp_wifi_set_max_tx_power(40);
        int8_t actual_pwr = 0;
        esp_wifi_get_max_tx_power(&actual_pwr);
        ESP_LOGI(TAG, "Wi-Fi STA started (max TX=%.2f dBm, set=%s), connecting to '%s'...",
                 actual_pwr * 0.25f, esp_err_to_name(pwr_err), CONFIG_TKADD_WIFI_SSID);
        if (!s_stopping) {
            esp_wifi_connect();
        }
    } else if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_DISCONNECTED) {
        wifi_event_sta_disconnected_t *disc = (wifi_event_sta_disconnected_t *)event_data;
        s_connected = false;
        s_disconnect_count++;
        s_last_disconnect_reason = disc ? (int)disc->reason : -1;
        snprintf(s_ip_str, sizeof(s_ip_str), "0.0.0.0");
        if (s_stopping) {
            return;
        }
        ESP_LOGW(TAG, "Wi-Fi disconnected (count=%lu, reason=%d), retrying...",
                 (unsigned long)s_disconnect_count, s_last_disconnect_reason);
        esp_wifi_connect();
    } else if (event_base == IP_EVENT && event_id == IP_EVENT_STA_GOT_IP) {
        ip_event_got_ip_t *event = (ip_event_got_ip_t *)event_data;
        s_connected = true;
        snprintf(s_ip_str, sizeof(s_ip_str), IPSTR, IP2STR(&event->ip_info.ip));
        int8_t rssi = communicate_wifi_get_rssi();
        ESP_LOGI(TAG, "Wi-Fi connected | IP=%s | RSSI=%d dBm", s_ip_str, rssi);
        if (rssi < -80) {
            ESP_LOGW(TAG, "RSSI very weak (%d dBm < -80): check DIY antenna!", rssi);
        } else if (rssi < -70) {
            ESP_LOGW(TAG, "RSSI weak (%d dBm < -70): signal degraded", rssi);
        }
    }
}

esp_err_t communicate_wifi_init(void)
{
    if (strlen(CONFIG_TKADD_WIFI_SSID) == 0) {
        ESP_LOGW(TAG, "TKADD_WIFI_SSID is empty; configure it in sdkconfig.defaults.local");
        return ESP_ERR_INVALID_ARG;
    }

    esp_err_t ret = nvs_flash_init();
    if (ret == ESP_ERR_NVS_NO_FREE_PAGES || ret == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        ret = nvs_flash_init();
    }
    ESP_ERROR_CHECK(ret);

    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    s_sta_netif = esp_netif_create_default_wifi_sta();

    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&cfg));

    ESP_ERROR_CHECK(esp_event_handler_instance_register(
        WIFI_EVENT, ESP_EVENT_ANY_ID, &wifi_event_handler, NULL, &s_wifi_evt_inst));
    ESP_ERROR_CHECK(esp_event_handler_instance_register(
        IP_EVENT, IP_EVENT_STA_GOT_IP, &wifi_event_handler, NULL, &s_ip_evt_inst));

    wifi_config_t wifi_config = {0};
    strncpy((char *)wifi_config.sta.ssid, CONFIG_TKADD_WIFI_SSID, sizeof(wifi_config.sta.ssid) - 1);
    strncpy((char *)wifi_config.sta.password, CONFIG_TKADD_WIFI_PASSWORD, sizeof(wifi_config.sta.password) - 1);
    wifi_config.sta.threshold.authmode = (strlen(CONFIG_TKADD_WIFI_PASSWORD) > 0)
                                             ? WIFI_AUTH_WPA2_PSK
                                             : WIFI_AUTH_OPEN;

    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &wifi_config));
    ESP_ERROR_CHECK(esp_wifi_start());
    /* Disable Wi-Fi modem-sleep in DEMO mode for low-latency stable TCP/MQTT/HTTP */
    ESP_ERROR_CHECK(esp_wifi_set_ps(WIFI_PS_NONE));

    s_wifi_inited = true;
    return ESP_OK;
}

esp_err_t communicate_wifi_wait_connected(uint32_t timeout_ms)
{
    int64_t deadline = esp_timer_get_time() + (int64_t)timeout_ms * 1000LL;
    while (!s_connected) {
        if (esp_timer_get_time() >= deadline) {
            return ESP_ERR_TIMEOUT;
        }
        vTaskDelay(pdMS_TO_TICKS(50));
    }
    return ESP_OK;
}

void communicate_wifi_deinit(void)
{
    if (!s_wifi_inited) {
        return;
    }
    s_stopping = true; /* handler must not call esp_wifi_connect() any more */
    esp_wifi_disconnect();
    esp_wifi_stop();
    if (s_wifi_evt_inst != NULL) {
        esp_event_handler_instance_unregister(WIFI_EVENT, ESP_EVENT_ANY_ID, s_wifi_evt_inst);
        s_wifi_evt_inst = NULL;
    }
    if (s_ip_evt_inst != NULL) {
        esp_event_handler_instance_unregister(IP_EVENT, IP_EVENT_STA_GOT_IP, s_ip_evt_inst);
        s_ip_evt_inst = NULL;
    }
    esp_wifi_deinit();
    if (s_sta_netif != NULL) {
        esp_netif_destroy_default_wifi(s_sta_netif);
        s_sta_netif = NULL;
    }
    s_connected = false;
    s_wifi_inited = false;
    s_stopping = false;
    ESP_LOGI(TAG, "Wi-Fi stopped & deinitialized");
}

bool communicate_wifi_is_connected(void)
{
    return s_connected;
}

int8_t communicate_wifi_get_rssi(void)
{
    if (!s_connected) {
        return -127;
    }
    wifi_ap_record_t ap_info = {0};
    if (esp_wifi_sta_get_ap_info(&ap_info) == ESP_OK) {
        return ap_info.rssi;
    }
    return -127;
}

void communicate_wifi_get_ip(char *buf, size_t buf_len)
{
    if (buf == NULL || buf_len == 0) {
        return;
    }
    strncpy(buf, s_ip_str, buf_len - 1);
    buf[buf_len - 1] = '\0';
}

uint32_t communicate_wifi_get_disconnect_count(void)
{
    return s_disconnect_count;
}

int communicate_wifi_get_last_disconnect_reason(void)
{
    return s_last_disconnect_reason;
}
