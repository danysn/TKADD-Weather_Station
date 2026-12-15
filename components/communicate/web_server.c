#include <stdio.h>
#include <string.h>
#include "sdkconfig.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "esp_http_server.h"
#include "esp_log.h"
#include "communicate.h"
#include "crop_profile.h"
#include "web_ui.h"

static const char *TAG = "web_server";

typedef struct {
    uint16_t seq;
    int16_t  temp_c_x100;
    uint16_t rh_x100;
    uint32_t press_pa_x10;
} hist_point_t;

static httpd_handle_t s_server = NULL;
static SemaphoreHandle_t s_mutex = NULL;

static env_sample_t s_latest_filt = {0};
static analysis_derived_t s_latest_derived = {0};
static battery_status_t s_latest_bat = {0};
static bool s_has_data = false;

static hist_point_t s_hist[CONFIG_TKADD_WEB_HISTORY_LEN];
static size_t s_hist_head = 0;
static size_t s_hist_count = 0;

void communicate_webserver_update(const env_sample_t *filt,
                                  const analysis_derived_t *derived)
{
    if (filt == NULL || derived == NULL || s_mutex == NULL) {
        return;
    }

    if (xSemaphoreTake(s_mutex, pdMS_TO_TICKS(50)) == pdTRUE) {
        s_latest_filt = *filt;
        s_latest_derived = *derived;
        s_has_data = true;

        s_hist[s_hist_head] = (hist_point_t){
            .seq = filt->seq,
            .temp_c_x100 = filt->temp_c_x100,
            .rh_x100 = filt->rh_x100,
            .press_pa_x10 = filt->press_pa_x10,
        };
        s_hist_head = (s_hist_head + 1) % CONFIG_TKADD_WEB_HISTORY_LEN;
        if (s_hist_count < CONFIG_TKADD_WEB_HISTORY_LEN) {
            s_hist_count++;
        }
        xSemaphoreGive(s_mutex);
    }
}

void communicate_webserver_update_battery(const battery_status_t *bat)
{
    if (bat == NULL || s_mutex == NULL) {
        return;
    }
    if (xSemaphoreTake(s_mutex, pdMS_TO_TICKS(50)) == pdTRUE) {
        s_latest_bat = *bat;
        xSemaphoreGive(s_mutex);
    }
}

static esp_err_t index_get_handler(httpd_req_t *req)
{
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    return httpd_resp_send(req, WEB_INDEX_HTML, HTTPD_RESP_USE_STRLEN);
}

static esp_err_t api_data_get_handler(httpd_req_t *req)
{
    env_sample_t filt = {0};
    analysis_derived_t derived = {0};
    battery_status_t bat = {0};
    hist_point_t hist_copy[CONFIG_TKADD_WEB_HISTORY_LEN];
    size_t count = 0;
    bool has_data = false;

    if (s_mutex != NULL && xSemaphoreTake(s_mutex, pdMS_TO_TICKS(100)) == pdTRUE) {
        has_data = s_has_data;
        bat = s_latest_bat;
        if (has_data) {
            filt = s_latest_filt;
            derived = s_latest_derived;
            count = s_hist_count;
            size_t start = (s_hist_head + CONFIG_TKADD_WEB_HISTORY_LEN - count) %
                           CONFIG_TKADD_WEB_HISTORY_LEN;
            for (size_t i = 0; i < count; i++) {
                hist_copy[i] = s_hist[(start + i) % CONFIG_TKADD_WEB_HISTORY_LEN];
            }
        }
        xSemaphoreGive(s_mutex);
    }

    httpd_resp_set_type(req, "application/json; charset=utf-8");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");

    if (!has_data) {
        return httpd_resp_sendstr(req, "{\"seq\":0,\"history\":[]}");
    }

    const crop_profile_t *crop = crop_profile_get_active();
    char chunk[640];
    int len = snprintf(
        chunk, sizeof(chunk),
        "{\"id\":\"%s\",\"seq\":%u,\"t\":%.2f,\"rh\":%.2f,\"p\":%.2f,"
        "\"dew\":%.2f,\"ah\":%.2f,\"alt\":%.1f,\"trend\":\"%s\","
        "\"ev\":%d,\"err\":%d,\"rssi\":%d,\"vbat_mv\":%u,\"soc\":%u,\"bat_warn\":%d,\"bat_low\":%d,\"bat_valid\":%d,"
        "\"crop\":{\"key\":\"%s\",\"name\":\"%s\",\"compat\":\"%s\","
        "\"t\":[%.1f,%.1f,%.1f,%.1f],\"rh\":[%.1f,%.1f,%.1f,%.1f],"
        "\"p\":[%.1f,%.1f,%.1f,%.1f],\"dew\":[%.1f,%.1f],\"ah\":[%.1f,%.1f,%.1f,%.1f]},"
        "\"history\":[",
        CONFIG_TKADD_DEVICE_ID,
        filt.seq,
        filt.temp_c_x100 / 100.0,
        filt.rh_x100 / 100.0,
        filt.press_pa_x10 / 1000.0,
        derived.dew_point_c,
        derived.abs_humidity_gm3,
        derived.altitude_m,
        analysis_trend_str(derived.trend_3h),
        (filt.flags & ENV_FLAG_EVENT) ? 1 : 0,
        (filt.flags & ENV_FLAG_ERROR) ? 1 : 0,
        communicate_wifi_get_rssi(),
        bat.vbat_mv,
        bat.soc_pct,
        bat.is_warn ? 1 : 0,
        bat.is_low ? 1 : 0,
        bat.valid ? 1 : 0,
        crop->key,
        crop->name_vi,
        crop->compat_vi,
        crop->t_opt_min, crop->t_opt_max, crop->t_warn_min, crop->t_warn_max,
        crop->rh_opt_min, crop->rh_opt_max, crop->rh_warn_min, crop->rh_warn_max,
        crop->p_opt_min, crop->p_opt_max, crop->p_warn_min, crop->p_warn_max,
        crop->dew_ok_dt, crop->dew_warn_dt,
        crop->ah_opt_min, crop->ah_opt_max, crop->ah_warn_min, crop->ah_warn_max);
    if (len < 0 || httpd_resp_send_chunk(req, chunk, len) != ESP_OK) {
        return ESP_FAIL;
    }

    for (size_t i = 0; i < count; i++) {
        len = snprintf(
            chunk, sizeof(chunk),
            "%s{\"seq\":%u,\"t\":%.2f,\"rh\":%.2f,\"p\":%.2f}",
            (i == 0) ? "" : ",",
            hist_copy[i].seq,
            hist_copy[i].temp_c_x100 / 100.0,
            hist_copy[i].rh_x100 / 100.0,
            hist_copy[i].press_pa_x10 / 1000.0);
        if (len < 0 || httpd_resp_send_chunk(req, chunk, len) != ESP_OK) {
            return ESP_FAIL;
        }
    }

    if (httpd_resp_send_chunk(req, "]}", 2) != ESP_OK) {
        return ESP_FAIL;
    }
    return httpd_resp_send_chunk(req, NULL, 0);
}

esp_err_t communicate_webserver_start(void)
{
    if (s_server != NULL) {
        return ESP_OK;
    }
    if (s_mutex == NULL) {
        s_mutex = xSemaphoreCreateMutex();
        if (s_mutex == NULL) {
            return ESP_ERR_NO_MEM;
        }
    }

    httpd_config_t config = HTTPD_DEFAULT_CONFIG();
    config.lru_purge_enable = true;

    esp_err_t err = httpd_start(&s_server, &config);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "httpd_start failed: %s", esp_err_to_name(err));
        return err;
    }

    static const httpd_uri_t uri_index = {
        .uri = "/",
        .method = HTTP_GET,
        .handler = index_get_handler,
    };
    static const httpd_uri_t uri_api = {
        .uri = "/api/data",
        .method = HTTP_GET,
        .handler = api_data_get_handler,
    };

    httpd_register_uri_handler(s_server, &uri_index);
    httpd_register_uri_handler(s_server, &uri_api);

    ESP_LOGI(TAG, "HTTP WebServer started (GET /, GET /api/data)");
    return ESP_OK;
}
