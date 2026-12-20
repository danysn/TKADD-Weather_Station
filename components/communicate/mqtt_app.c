#include "communicate.h"

#include <ctype.h>
#include <errno.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "sdkconfig.h"
#include "freertos/FreeRTOS.h"
#include "freertos/portmacro.h"
#include "freertos/task.h"
#include "esp_event.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_netif.h"
#include "esp_netif_sntp.h"
#include "esp_timer.h"
#include "crop_profile.h"

#ifdef CONFIG_TKADD_MQTT_ENABLE
#include "esp_crt_bundle.h"
#include "mqtt_client.h"

static const char *TAG = "mqtt_app";

#ifdef CONFIG_TKADD_MQTT_TLS_VERIFY_EMQX_CA
extern const uint8_t emqxsl_ca_pem_start[] asm("_binary_emqxsl_ca_pem_start");
extern const uint8_t emqxsl_ca_pem_end[]   asm("_binary_emqxsl_ca_pem_end");
#endif

#define MQTT_TOPIC_MAX_LEN      96
#define MQTT_CMD_MAX_LEN        256
#define MQTT_INTERVAL_MIN_MS    1000U
#define MQTT_INTERVAL_MAX_MS    60000U

static esp_mqtt_client_handle_t s_client = NULL;
static esp_event_handler_instance_t s_ip_event_inst = NULL;
static volatile bool s_client_started = false;
static volatile bool s_start_task_running = false;
static volatile bool s_mqtt_connected = false;
static bool s_use_tls = false;
static bool s_sntp_initialized = false;
static int64_t s_connect_start_us = 0;

static char s_mode_str[16] = "DEMO";
static char s_client_id[48];
static char s_topic_telemetry[MQTT_TOPIC_MAX_LEN];
static char s_topic_status[MQTT_TOPIC_MAX_LEN];
static char s_topic_cmd[MQTT_TOPIC_MAX_LEN];
static char s_topic_ack[MQTT_TOPIC_MAX_LEN];
static char s_lwt_payload[96];

static portMUX_TYPE s_state_mux = portMUX_INITIALIZER_UNLOCKED;
static uint32_t s_publish_interval_ms = CONFIG_TKADD_MQTT_PUBLISH_INTERVAL_MS;
static bool s_measure_now_pending = false;
static uint32_t s_pub_count = 0;
static uint32_t s_cmd_count = 0;

/* Last PUBACKed QoS1 msg_ids (ring), written by MQTT task, read by communicate_mqtt_wait_puback() */
#define PUBACK_RING_LEN 16
static volatile int s_acked_ids[PUBACK_RING_LEN];
static volatile uint32_t s_acked_head = 0;

/* --------------------------------------------------------------------------
 * Minimal zero-heap flat JSON value extractors for remote cmd payloads
 * -------------------------------------------------------------------------- */

static const char *json_find_value(const char *json, size_t len, const char *key)
{
    size_t key_len = strlen(key);
    const char *p = json;
    const char *end = json + len;

    while (p < end) {
        while (p < end && *p != '"') {
            p++;
        }
        if (p >= end) {
            break;
        }
        const char *q_open = p;
        const char *k_start = p + 1;
        p = k_start;
        while (p < end && *p != '"') {
            if (*p == '\\' && (p + 1) < end) {
                p += 2;
            } else {
                p++;
            }
        }
        if (p >= end) {
            break;
        }
        const char *k_end = p;
        p++; /* skip closing quote */

        /* Verify token is a JSON object key: preceded by '{' or ',' and followed by ':' */
        const char *prev = q_open;
        while (prev > json && isspace((unsigned char)*(prev - 1))) {
            prev--;
        }
        bool valid_prefix = (prev > json && (*(prev - 1) == '{' || *(prev - 1) == ','));

        const char *after = p;
        while (after < end && isspace((unsigned char)*after)) {
            after++;
        }
        bool valid_colon = (after < end && *after == ':');

        if (valid_prefix && valid_colon &&
            (size_t)(k_end - k_start) == key_len &&
            memcmp(k_start, key, key_len) == 0) {
            after++; /* skip ':' */
            while (after < end && isspace((unsigned char)*after)) {
                after++;
            }
            return (after < end) ? after : NULL;
        }
    }
    return NULL;
}

static bool json_get_string(const char *json, size_t len, const char *key,
                            char *out, size_t out_len)
{
    if (out == NULL || out_len == 0) {
        return false;
    }
    const char *end = json + len;
    const char *v = json_find_value(json, len, key);
    if (v == NULL || v >= end) {
        return false;
    }

    if (*v == '"') {
        v++;
        size_t i = 0;
        while (v < end && *v != '"') {
            if (*v == '\\' && (v + 1) < end) {
                v++;
            }
            if (i + 1 < out_len) {
                out[i++] = *v;
            }
            v++;
        }
        if (v >= end || *v != '"') {
            return false;
        }
        out[i] = '\0';
        return true;
    }

    /* Also accept bare number for flexible fields like cmd_id: 1 */
    if (isdigit((unsigned char)*v) || *v == '-') {
        size_t i = 0;
        while (v < end && (isalnum((unsigned char)*v) || *v == '-' || *v == '_')) {
            if (i + 1 < out_len) {
                out[i++] = *v;
            }
            v++;
        }
        out[i] = '\0';
        return (i > 0);
    }

    return false;
}

static bool json_get_int(const char *json, size_t len, const char *key, int32_t *out)
{
    const char *end = json + len;
    const char *v = json_find_value(json, len, key);
    if (v == NULL || v >= end) {
        return false;
    }
    if (!isdigit((unsigned char)*v) && *v != '-') {
        return false;
    }

    char num_buf[24];
    size_t i = 0;
    while (v < end && i + 1 < sizeof(num_buf) &&
           (isdigit((unsigned char)*v) || (i == 0 && *v == '-'))) {
        num_buf[i++] = *v++;
    }
    num_buf[i] = '\0';
    if (v < end && *v != ',' && *v != '}' && !isspace((unsigned char)*v)) {
        return false;
    }

    errno = 0;
    char *parse_end = NULL;
    long parsed = strtol(num_buf, &parse_end, 10);
    if (errno != 0 || parse_end == num_buf || *parse_end != '\0') {
        return false;
    }
    *out = (int32_t)parsed;
    return true;
}

static bool json_get_bool(const char *json, size_t len, const char *key, bool *out)
{
    const char *end = json + len;
    const char *v = json_find_value(json, len, key);
    if (v == NULL || v >= end) {
        return false;
    }
    size_t rem = (size_t)(end - v);
    if (rem >= 4 && memcmp(v, "true", 4) == 0 &&
        (rem == 4 || v[4] == ',' || v[4] == '}' || isspace((unsigned char)v[4]))) {
        *out = true;
        return true;
    }
    if (rem >= 5 && memcmp(v, "false", 5) == 0 &&
        (rem == 5 || v[5] == ',' || v[5] == '}' || isspace((unsigned char)v[5]))) {
        *out = false;
        return true;
    }
    if (*v == '1' && (rem == 1 || v[1] == ',' || v[1] == '}' || isspace((unsigned char)v[1]))) {
        *out = true;
        return true;
    }
    if (*v == '0' && (rem == 1 || v[1] == ',' || v[1] == '}' || isspace((unsigned char)v[1]))) {
        *out = false;
        return true;
    }
    return false;
}

static void publish_ack(const char *cmd_id, bool ok, const char *msg)
{
    if (s_client == NULL || !s_mqtt_connected) {
        return;
    }

    const crop_profile_t *crop = crop_profile_get_active();
    uint32_t interval_ms = communicate_mqtt_get_publish_interval_ms();
    char payload[256];
    int len = snprintf(
        payload, sizeof(payload),
        "{\"id\":\"%s\",\"cmd_id\":\"%s\",\"ok\":%s,\"crop\":\"%s\",\"interval_ms\":%lu,\"msg\":\"%s\"}",
        CONFIG_TKADD_DEVICE_ID,
        (cmd_id != NULL && cmd_id[0] != '\0') ? cmd_id : "none",
        ok ? "true" : "false",
        crop->key,
        (unsigned long)interval_ms,
        (msg != NULL) ? msg : "");
    if (len > 0) {
        /* Non-blocking enqueue avoids stalling the MQTT event loop under rapid command bursts */
        int msg_id = esp_mqtt_client_enqueue(s_client, s_topic_ack, payload, len, 1, 0, true);
        ESP_LOGI(TAG, "MQTT ACK -> %s (msg_id=%d): %s", s_topic_ack, msg_id, payload);
    }
}

static void handle_remote_command(const char *data, int data_len)
{
    /* Empty payload is used to clear retained commands; ignore silently */
    if (data == NULL || data_len <= 0) {
        return;
    }

    portENTER_CRITICAL(&s_state_mux);
    s_cmd_count++;
    portEXIT_CRITICAL(&s_state_mux);

    if (data_len > MQTT_CMD_MAX_LEN) {
        ESP_LOGW(TAG, "Ignoring oversized cmd payload (%d bytes > %d)", data_len, MQTT_CMD_MAX_LEN);
        publish_ack("none", false, "payload_too_large");
        return;
    }

    char buf[MQTT_CMD_MAX_LEN + 1];
    memcpy(buf, data, (size_t)data_len);
    buf[data_len] = '\0';
    ESP_LOGI(TAG, "MQTT CMD <- %s: %s", s_topic_cmd, buf);

    char cmd_id[32] = "none";
    json_get_string(buf, (size_t)data_len, "cmd_id", cmd_id, sizeof(cmd_id));

    bool any_recognized = false;
    bool all_ok = true;
    bool status_changed = false;
    char msg[64] = "applied";

    /* 1. crop: "melon" | "strawberry" | "vanilla" */
    char crop_key[24] = {0};
    if (json_get_string(buf, (size_t)data_len, "crop", crop_key, sizeof(crop_key))) {
        any_recognized = true;
        if (crop_profile_set_by_key(crop_key)) {
            status_changed = true;
            ESP_LOGI(TAG, "Remote CMD: switched active crop -> %s", crop_key);
        } else {
            all_ok = false;
            snprintf(msg, sizeof(msg), "invalid_crop");
            ESP_LOGW(TAG, "Remote CMD: unknown crop '%s'", crop_key);
        }
    }

    /* 2. interval_ms: 1000..60000 */
    int32_t req_interval = 0;
    if (json_get_int(buf, (size_t)data_len, "interval_ms", &req_interval)) {
        any_recognized = true;
        if (req_interval >= (int32_t)MQTT_INTERVAL_MIN_MS &&
            req_interval <= (int32_t)MQTT_INTERVAL_MAX_MS) {
            portENTER_CRITICAL(&s_state_mux);
            s_publish_interval_ms = (uint32_t)req_interval;
            portEXIT_CRITICAL(&s_state_mux);
            status_changed = true;
            ESP_LOGI(TAG, "Remote CMD: publish interval -> %ld ms", (long)req_interval);
        } else {
            all_ok = false;
            snprintf(msg, sizeof(msg), "interval_out_of_range");
            ESP_LOGW(TAG, "Remote CMD: interval_ms=%ld out of range [%u..%u]",
                     (long)req_interval, MQTT_INTERVAL_MIN_MS, MQTT_INTERVAL_MAX_MS);
        }
    }

    /* 3. measure_now: true */
    bool measure_now = false;
    if (json_get_bool(buf, (size_t)data_len, "measure_now", &measure_now)) {
        any_recognized = true;
        if (measure_now) {
            portENTER_CRITICAL(&s_state_mux);
            s_measure_now_pending = true;
            portEXIT_CRITICAL(&s_state_mux);
            ESP_LOGI(TAG, "Remote CMD: immediate telemetry publish scheduled");
        }
    }

    /* 4. ping: true */
    bool ping = false;
    if (json_get_bool(buf, (size_t)data_len, "ping", &ping)) {
        any_recognized = true;
        if (ping) {
            status_changed = true;
            if (all_ok) {
                snprintf(msg, sizeof(msg), "pong");
            }
        }
    }

    if (!any_recognized) {
        all_ok = false;
        snprintf(msg, sizeof(msg), "unknown_or_invalid_cmd");
        ESP_LOGW(TAG, "Remote CMD: no recognized fields in payload");
    }

    publish_ack(cmd_id, all_ok, msg);
    if (status_changed) {
        communicate_mqtt_publish_status(s_mode_str);
    }
}

static const char *tls_mode_str(void)
{
    if (!s_use_tls) {
        return "OFF";
    }
#ifdef CONFIG_TKADD_MQTT_TLS_VERIFY_EMQX_CA
    return "ON/emqx_ca";
#else
    return "ON/crt_bundle";
#endif
}

static void mqtt_event_handler(void *handler_args, esp_event_base_t base,
                               int32_t event_id, void *event_data)
{
    (void)handler_args;
    (void)base;
    esp_mqtt_event_handle_t event = (esp_mqtt_event_handle_t)event_data;

    switch ((esp_mqtt_event_id_t)event_id) {
        case MQTT_EVENT_CONNECTED: {
            s_mqtt_connected = true;
            int64_t hs_ms = (s_connect_start_us > 0)
                                ? ((esp_timer_get_time() - s_connect_start_us) / 1000LL)
                                : 0;
            s_connect_start_us = 0;
            ESP_LOGI(TAG, "MQTT connected to %s (client_id=%s, tls=%s, handshake=%lldms)",
                     CONFIG_TKADD_MQTT_BROKER_URI, s_client_id, tls_mode_str(), (long long)hs_ms);
            int sub_id = esp_mqtt_client_subscribe(s_client, s_topic_cmd, 1);
            ESP_LOGI(TAG, "Subscribed cmd topic '%s' (msg_id=%d)", s_topic_cmd, sub_id);
            communicate_mqtt_publish_status(s_mode_str);
            break;
        }
        case MQTT_EVENT_DISCONNECTED:
            s_mqtt_connected = false;
            ESP_LOGW(TAG, "MQTT disconnected (auto-reconnect enabled)");
            break;
        case MQTT_EVENT_PUBLISHED:
            s_acked_ids[s_acked_head % PUBACK_RING_LEN] = event->msg_id;
            s_acked_head++;
            break;
        case MQTT_EVENT_SUBSCRIBED:
            ESP_LOGI(TAG, "MQTT_EVENT_SUBSCRIBED (msg_id=%d)", event->msg_id);
            break;
        case MQTT_EVENT_DATA:
            if (event->topic != NULL &&
                event->topic_len == (int)strlen(s_topic_cmd) &&
                memcmp(event->topic, s_topic_cmd, (size_t)event->topic_len) == 0) {
                if (event->current_data_offset == 0 &&
                    event->data_len == event->total_data_len) {
                    handle_remote_command(event->data, event->data_len);
                } else {
                    ESP_LOGW(TAG, "Ignoring fragmented cmd message (%d/%d bytes)",
                             event->data_len, event->total_data_len);
                    publish_ack("none", false, "fragmented_unsupported");
                }
            }
            break;
        case MQTT_EVENT_ERROR:
            ESP_LOGW(TAG, "MQTT_EVENT_ERROR (type=%d)",
                     event->error_handle ? (int)event->error_handle->error_type : -1);
            if (event->error_handle &&
                event->error_handle->error_type == MQTT_ERROR_TYPE_TCP_TRANSPORT) {
                ESP_LOGW(TAG, "Transport err: tls=0x%x stack=0x%x cert_flags=0x%x errno=%d (%s)",
                         event->error_handle->esp_tls_last_esp_err,
                         event->error_handle->esp_tls_stack_err,
                         event->error_handle->esp_tls_cert_verify_flags,
                         event->error_handle->esp_transport_sock_errno,
                         strerror(event->error_handle->esp_transport_sock_errno));
            } else if (event->error_handle &&
                       event->error_handle->error_type == MQTT_ERROR_TYPE_CONNECTION_REFUSED) {
                ESP_LOGW(TAG, "Broker refused connection: return_code=0x%x",
                         event->error_handle->connect_return_code);
            }
            break;
        default:
            break;
    }
}

static void start_sntp_if_enabled(bool wait_for_sync)
{
#ifdef CONFIG_TKADD_SNTP_ENABLE
    if (strlen(CONFIG_TKADD_SNTP_SERVER) == 0) {
        return;
    }
    if (!s_sntp_initialized) {
        esp_sntp_config_t sntp_cfg = ESP_NETIF_SNTP_DEFAULT_CONFIG(CONFIG_TKADD_SNTP_SERVER);
        if (esp_netif_sntp_init(&sntp_cfg) == ESP_OK) {
            s_sntp_initialized = true;
            ESP_LOGI(TAG, "SNTP started (server=%s)", CONFIG_TKADD_SNTP_SERVER);
        } else {
            ESP_LOGW(TAG, "SNTP init failed");
            return;
        }
    }

    if (wait_for_sync) {
        time_t now = 0;
        time(&now);
        if (now < 1700000000L) {
            int64_t t0 = esp_timer_get_time();
            esp_err_t err = esp_netif_sntp_sync_wait(pdMS_TO_TICKS(6000));
            time(&now);
            if (err == ESP_OK && now >= 1700000000L) {
                struct tm tm_utc = {0};
                gmtime_r(&now, &tm_utc);
                char tbuf[32];
                strftime(tbuf, sizeof(tbuf), "%Y-%m-%d %H:%M:%S UTC", &tm_utc);
                ESP_LOGI(TAG, "SNTP synced in %lld ms -> %s",
                         (long long)((esp_timer_get_time() - t0) / 1000LL), tbuf);
            } else {
                ESP_LOGW(TAG, "SNTP sync timed out (%s); continuing MQTT startup",
                         esp_err_to_name(err));
            }
        }
    }
#else
    (void)wait_for_sync;
#endif
}

static void mqtt_startup_task(void *arg)
{
    (void)arg;
    /* Sync UTC clock before starting TLS handshake so cert NotBefore/NotAfter checks pass */
    start_sntp_if_enabled(s_use_tls);

    if (s_client != NULL && !s_client_started) {
        s_connect_start_us = esp_timer_get_time();
        esp_err_t err = esp_mqtt_client_start(s_client);
        if (err == ESP_OK) {
            s_client_started = true;
            ESP_LOGI(TAG, "Wi-Fi IP ready -> MQTT client started (tls=%s)", tls_mode_str());
        } else {
            ESP_LOGE(TAG, "esp_mqtt_client_start failed: %s", esp_err_to_name(err));
        }
    }
    s_start_task_running = false;
    vTaskDelete(NULL);
}

static void schedule_mqtt_start(void)
{
    if (s_client == NULL || s_client_started || s_start_task_running) {
        return;
    }
    s_start_task_running = true;
    BaseType_t ok = xTaskCreate(mqtt_startup_task, "mqtt_start", 3072, NULL, 5, NULL);
    if (ok != pdPASS) {
        s_start_task_running = false;
        ESP_LOGW(TAG, "Fallback: starting MQTT client directly");
        s_connect_start_us = esp_timer_get_time();
        if (esp_mqtt_client_start(s_client) == ESP_OK) {
            s_client_started = true;
        }
    }
}

static void on_ip_got_handler(void *arg, esp_event_base_t event_base,
                              int32_t event_id, void *event_data)
{
    (void)arg;
    (void)event_base;
    (void)event_id;
    (void)event_data;

    if (s_client == NULL) {
        return;
    }
    if (!s_client_started) {
        schedule_mqtt_start();
    } else if (!s_mqtt_connected) {
        s_connect_start_us = esp_timer_get_time();
        esp_mqtt_client_reconnect(s_client);
    }
}

esp_err_t communicate_mqtt_init(const char *mode_str)
{
    if (s_client != NULL) {
        return ESP_OK;
    }
    if (strlen(CONFIG_TKADD_MQTT_BROKER_URI) == 0) {
        ESP_LOGW(TAG, "TKADD_MQTT_BROKER_URI is empty; skipping MQTT (set in sdkconfig.defaults.local)");
        return ESP_ERR_INVALID_ARG;
    }

    if (mode_str != NULL && mode_str[0] != '\0') {
        strncpy(s_mode_str, mode_str, sizeof(s_mode_str) - 1);
        s_mode_str[sizeof(s_mode_str) - 1] = '\0';
    }

    /* New client => msg_ids restart at 1: forget PUBACKs of any previous session */
    for (int i = 0; i < PUBACK_RING_LEN; i++) {
        s_acked_ids[i] = 0;
    }
    s_acked_head = 0;

#ifdef CONFIG_TKADD_MQTT_CLIENT_ID_APPEND_MAC
    uint8_t mac[6] = {0};
    esp_efuse_mac_get_default(mac);
    snprintf(s_client_id, sizeof(s_client_id), "%s-%02x%02x%02x",
             CONFIG_TKADD_DEVICE_ID, mac[3], mac[4], mac[5]);
#else
    snprintf(s_client_id, sizeof(s_client_id), "%s", CONFIG_TKADD_DEVICE_ID);
#endif

    snprintf(s_topic_telemetry, sizeof(s_topic_telemetry), "%s/%s/telemetry",
             CONFIG_TKADD_MQTT_TOPIC_PREFIX, CONFIG_TKADD_DEVICE_ID);
    snprintf(s_topic_status, sizeof(s_topic_status), "%s/%s/status",
             CONFIG_TKADD_MQTT_TOPIC_PREFIX, CONFIG_TKADD_DEVICE_ID);
    snprintf(s_topic_cmd, sizeof(s_topic_cmd), "%s/%s/cmd",
             CONFIG_TKADD_MQTT_TOPIC_PREFIX, CONFIG_TKADD_DEVICE_ID);
    snprintf(s_topic_ack, sizeof(s_topic_ack), "%s/%s/ack",
             CONFIG_TKADD_MQTT_TOPIC_PREFIX, CONFIG_TKADD_DEVICE_ID);
    snprintf(s_lwt_payload, sizeof(s_lwt_payload),
             "{\"id\":\"%s\",\"online\":false}", CONFIG_TKADD_DEVICE_ID);

    s_use_tls = (strncmp(CONFIG_TKADD_MQTT_BROKER_URI, "mqtts://", 8) == 0) ||
                (strncmp(CONFIG_TKADD_MQTT_BROKER_URI, "wss://", 6) == 0);

    esp_mqtt_client_config_t cfg = {
        .broker = {
            .address.uri = CONFIG_TKADD_MQTT_BROKER_URI,
        },
        .credentials = {
            .client_id = s_client_id,
            .username = (strlen(CONFIG_TKADD_MQTT_USERNAME) > 0)
                            ? CONFIG_TKADD_MQTT_USERNAME
                            : NULL,
            .authentication.password = (strlen(CONFIG_TKADD_MQTT_PASSWORD) > 0)
                                           ? CONFIG_TKADD_MQTT_PASSWORD
                                           : NULL,
        },
        .session = {
            .keepalive = CONFIG_TKADD_MQTT_KEEPALIVE_S,
            .message_retransmit_timeout = 3000,
            .last_will = {
                .topic = s_topic_status,
                .msg = s_lwt_payload,
                .msg_len = (int)strlen(s_lwt_payload),
                .qos = 1,
                .retain = 1,
            },
        },
        .network = {
            .reconnect_timeout_ms = 3000,
            .timeout_ms = s_use_tls ? 12000 : 10000,
        },
        .task = {
            .stack_size = s_use_tls ? 8192 : 6144,
        },
        .outbox = {
            .limit = 8192,
        },
    };

    if (s_use_tls) {
#ifdef CONFIG_TKADD_MQTT_TLS_VERIFY_EMQX_CA
        cfg.broker.verification.certificate = (const char *)emqxsl_ca_pem_start;
#else
        cfg.broker.verification.crt_bundle_attach = esp_crt_bundle_attach;
#endif
    }

    s_client = esp_mqtt_client_init(&cfg);
    if (s_client == NULL) {
        ESP_LOGE(TAG, "esp_mqtt_client_init failed");
        return ESP_FAIL;
    }

    ESP_ERROR_CHECK(esp_mqtt_client_register_event(
        s_client, ESP_EVENT_ANY_ID, mqtt_event_handler, NULL));

    ESP_ERROR_CHECK(esp_event_handler_instance_register(
        IP_EVENT, IP_EVENT_STA_GOT_IP, &on_ip_got_handler, NULL, &s_ip_event_inst));

    ESP_LOGI(TAG, "MQTT configured | broker=%s | client_id=%s | tls=%s | auth=%s | keepalive=%ds | pub=%lums",
             CONFIG_TKADD_MQTT_BROKER_URI,
             s_client_id,
             tls_mode_str(),
             (strlen(CONFIG_TKADD_MQTT_USERNAME) > 0) ? "USER/PASS" : "ANON",
             CONFIG_TKADD_MQTT_KEEPALIVE_S,
             (unsigned long)communicate_mqtt_get_publish_interval_ms());
    ESP_LOGI(TAG, "MQTT topics | tel=%s | status=%s | cmd=%s | ack=%s",
             s_topic_telemetry, s_topic_status, s_topic_cmd, s_topic_ack);

    if (communicate_wifi_is_connected()) {
        schedule_mqtt_start();
    } else {
        ESP_LOGI(TAG, "Waiting for Wi-Fi IP before starting MQTT connection...");
    }

    return ESP_OK;
}

esp_err_t communicate_mqtt_deinit(void)
{
    if (s_ip_event_inst != NULL) {
        esp_event_handler_instance_unregister(IP_EVENT, IP_EVENT_STA_GOT_IP, s_ip_event_inst);
        s_ip_event_inst = NULL;
    }
    /* mqtt_startup_task (SNTP wait <= 6 s) must finish before the client is destroyed */
    for (int i = 0; i < 80 && s_start_task_running; i++) {
        vTaskDelay(pdMS_TO_TICKS(100));
    }
    if (s_client != NULL) {
        if (s_client_started) {
            esp_mqtt_client_stop(s_client);
            s_client_started = false;
        }
        esp_mqtt_client_destroy(s_client);
        s_client = NULL;
    }
    if (s_sntp_initialized) {
        esp_netif_sntp_deinit();
        s_sntp_initialized = false;
    }
    s_mqtt_connected = false;
    return ESP_OK;
}

bool communicate_mqtt_is_connected(void)
{
    return s_mqtt_connected;
}

bool communicate_mqtt_is_tls(void)
{
    return s_use_tls;
}

esp_err_t communicate_mqtt_publish_status(const char *mode_str)
{
    if (s_client == NULL || !s_mqtt_connected) {
        return ESP_ERR_INVALID_STATE;
    }
    if (mode_str != NULL && mode_str[0] != '\0') {
        strncpy(s_mode_str, mode_str, sizeof(s_mode_str) - 1);
        s_mode_str[sizeof(s_mode_str) - 1] = '\0';
    }

    const crop_profile_t *crop = crop_profile_get_active();
    char ip_buf[16] = "0.0.0.0";
    communicate_wifi_get_ip(ip_buf, sizeof(ip_buf));

    char payload[256];
    int len = snprintf(
        payload, sizeof(payload),
        "{\"id\":\"%s\",\"online\":true,\"mode\":\"%s\",\"crop\":\"%s\","
        "\"interval_ms\":%lu,\"ip\":\"%s\",\"rssi\":%d,\"tls\":%d}",
        CONFIG_TKADD_DEVICE_ID,
        s_mode_str,
        crop->key,
        (unsigned long)communicate_mqtt_get_publish_interval_ms(),
        ip_buf,
        (int)communicate_wifi_get_rssi(),
        s_use_tls ? 1 : 0);
    if (len <= 0) {
        return ESP_FAIL;
    }

    int msg_id = esp_mqtt_client_enqueue(s_client, s_topic_status, payload, len, 1, 1, true);
    if (msg_id < 0) {
        ESP_LOGW(TAG, "Failed to enqueue status to %s (ret=%d)", s_topic_status, msg_id);
        return ESP_FAIL;
    }
    ESP_LOGI(TAG, "MQTT STATUS (retained, msg_id=%d): %s", msg_id, payload);
    return ESP_OK;
}

static esp_err_t publish_telemetry_ex(const env_sample_t *filt,
                                      const analysis_derived_t *derived,
                                      const battery_status_t *bat,
                                      int8_t rssi_dbm,
                                      const char *mode_str,
                                      bool extras, uint32_t age_s, bool backfilled,
                                      int *out_msg_id)
{
    if (filt == NULL || derived == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    if (s_client == NULL || !s_mqtt_connected) {
        return ESP_ERR_INVALID_STATE;
    }

    const crop_profile_t *crop = crop_profile_get_active();
    const char *m = (mode_str != NULL && mode_str[0] != '\0') ? mode_str : s_mode_str;
    uint16_t vbat_mv = (bat != NULL) ? bat->vbat_mv : 0;
    uint8_t soc_pct = (bat != NULL && bat->valid) ? bat->soc_pct : 0;
    int bat_valid = (bat != NULL && bat->valid) ? 1 : 0;

    char payload[384];
    int len = snprintf(
        payload, sizeof(payload),
        "{\"id\":\"%s\",\"mode\":\"%s\",\"seq\":%u,\"t_s\":%lu,"
        "\"t\":%.2f,\"rh\":%.2f,\"p\":%.2f,"
        "\"dew\":%.2f,\"ah\":%.2f,\"alt\":%.1f,\"trend\":\"%s\","
        "\"ev\":%d,\"err\":%d,\"rssi\":%d,"
        "\"vbat_mv\":%u,\"soc\":%u,\"bat_valid\":%d,"
        "\"crop\":\"%s\",\"interval_ms\":%lu}",
        CONFIG_TKADD_DEVICE_ID,
        m,
        (unsigned)filt->seq,
        (unsigned long)filt->t_rel_s,
        filt->temp_c_x100 / 100.0,
        filt->rh_x100 / 100.0,
        filt->press_pa_x10 / 1000.0,
        derived->dew_point_c,
        derived->abs_humidity_gm3,
        derived->altitude_m,
        analysis_trend_str(derived->trend_3h),
        (filt->flags & ENV_FLAG_EVENT) ? 1 : 0,
        (filt->flags & ENV_FLAG_ERROR) ? 1 : 0,
        (int)rssi_dbm,
        (unsigned)vbat_mv,
        (unsigned)soc_pct,
        bat_valid,
        crop->key,
        (unsigned long)communicate_mqtt_get_publish_interval_ms());
    if (len <= 0 || len >= (int)sizeof(payload)) {
        return ESP_ERR_NO_MEM;
    }
    if (extras) {
        /* Append optional fields before the closing brace (backend ignores unknown keys) */
        int add = snprintf(payload + len - 1, sizeof(payload) - (size_t)(len - 1),
                           ",\"age_s\":%lu,\"bf\":%d}", (unsigned long)age_s, backfilled ? 1 : 0);
        if (add <= 0 || (len - 1 + add) >= (int)sizeof(payload)) {
            return ESP_ERR_NO_MEM;
        }
        len = len - 1 + add;
    }

    /* Non-blocking enqueue prevents main loop stalls during brief Wi-Fi hiccups */
    int msg_id = esp_mqtt_client_enqueue(s_client, s_topic_telemetry, payload, len, 1, 0, true);
    if (msg_id < 0) {
        if (msg_id == -2) {
            ESP_LOGW(TAG, "MQTT outbox full; skipping telemetry seq=%u", (unsigned)filt->seq);
        }
        return ESP_FAIL;
    }

    portENTER_CRITICAL(&s_state_mux);
    s_pub_count++;
    portEXIT_CRITICAL(&s_state_mux);
    if (out_msg_id != NULL) {
        *out_msg_id = msg_id;
    }
    return ESP_OK;
}

esp_err_t communicate_mqtt_publish_telemetry(const env_sample_t *filt,
                                             const analysis_derived_t *derived,
                                             const battery_status_t *bat,
                                             int8_t rssi_dbm,
                                             const char *mode_str)
{
    return publish_telemetry_ex(filt, derived, bat, rssi_dbm, mode_str, false, 0, false, NULL);
}

esp_err_t communicate_mqtt_publish_logger_sample(const env_sample_t *filt,
                                                 const analysis_derived_t *derived,
                                                 const battery_status_t *bat,
                                                 int8_t rssi_dbm,
                                                 uint32_t age_s,
                                                 bool backfilled,
                                                 int *out_msg_id)
{
    return publish_telemetry_ex(filt, derived, bat, rssi_dbm, "LOGGER", true, age_s, backfilled,
                                out_msg_id);
}

esp_err_t communicate_mqtt_wait_connected(uint32_t timeout_ms)
{
    int64_t deadline = esp_timer_get_time() + (int64_t)timeout_ms * 1000LL;
    while (!s_mqtt_connected) {
        if (esp_timer_get_time() >= deadline) {
            return ESP_ERR_TIMEOUT;
        }
        vTaskDelay(pdMS_TO_TICKS(50));
    }
    return ESP_OK;
}

esp_err_t communicate_mqtt_wait_puback(int msg_id, uint32_t timeout_ms)
{
    int64_t deadline = esp_timer_get_time() + (int64_t)timeout_ms * 1000LL;
    for (;;) {
        for (int i = 0; i < PUBACK_RING_LEN; i++) {
            if (s_acked_ids[i] == msg_id) {
                return ESP_OK;
            }
        }
        if (!s_mqtt_connected) {
            return ESP_ERR_INVALID_STATE;
        }
        if (esp_timer_get_time() >= deadline) {
            return ESP_ERR_TIMEOUT;
        }
        vTaskDelay(pdMS_TO_TICKS(20));
    }
}

uint32_t communicate_mqtt_get_publish_interval_ms(void)
{
    uint32_t val;
    portENTER_CRITICAL(&s_state_mux);
    val = s_publish_interval_ms;
    portEXIT_CRITICAL(&s_state_mux);
    return val;
}

bool communicate_mqtt_consume_measure_now(void)
{
    bool pending;
    portENTER_CRITICAL(&s_state_mux);
    pending = s_measure_now_pending;
    s_measure_now_pending = false;
    portEXIT_CRITICAL(&s_state_mux);
    return pending;
}

uint32_t communicate_mqtt_get_pub_count(void)
{
    uint32_t val;
    portENTER_CRITICAL(&s_state_mux);
    val = s_pub_count;
    portEXIT_CRITICAL(&s_state_mux);
    return val;
}

uint32_t communicate_mqtt_get_cmd_count(void)
{
    uint32_t val;
    portENTER_CRITICAL(&s_state_mux);
    val = s_cmd_count;
    portEXIT_CRITICAL(&s_state_mux);
    return val;
}

#else /* !CONFIG_TKADD_MQTT_ENABLE */

esp_err_t communicate_mqtt_init(const char *mode_str)
{
    (void)mode_str;
    return ESP_OK;
}

esp_err_t communicate_mqtt_deinit(void)
{
    return ESP_OK;
}

bool communicate_mqtt_is_connected(void)
{
    return false;
}

bool communicate_mqtt_is_tls(void)
{
    return false;
}

esp_err_t communicate_mqtt_publish_telemetry(const env_sample_t *filt,
                                             const analysis_derived_t *derived,
                                             const battery_status_t *bat,
                                             int8_t rssi_dbm,
                                             const char *mode_str)
{
    (void)filt;
    (void)derived;
    (void)bat;
    (void)rssi_dbm;
    (void)mode_str;
    return ESP_OK;
}

esp_err_t communicate_mqtt_publish_status(const char *mode_str)
{
    (void)mode_str;
    return ESP_OK;
}

esp_err_t communicate_mqtt_publish_logger_sample(const env_sample_t *filt,
                                                 const analysis_derived_t *derived,
                                                 const battery_status_t *bat,
                                                 int8_t rssi_dbm,
                                                 uint32_t age_s,
                                                 bool backfilled,
                                                 int *out_msg_id)
{
    (void)filt; (void)derived; (void)bat; (void)rssi_dbm;
    (void)age_s; (void)backfilled; (void)out_msg_id;
    return ESP_ERR_NOT_SUPPORTED;
}

esp_err_t communicate_mqtt_wait_connected(uint32_t timeout_ms)
{
    (void)timeout_ms;
    return ESP_ERR_NOT_SUPPORTED;
}

esp_err_t communicate_mqtt_wait_puback(int msg_id, uint32_t timeout_ms)
{
    (void)msg_id; (void)timeout_ms;
    return ESP_ERR_NOT_SUPPORTED;
}

uint32_t communicate_mqtt_get_publish_interval_ms(void)
{
    return 2000U;
}

bool communicate_mqtt_consume_measure_now(void)
{
    return false;
}

uint32_t communicate_mqtt_get_pub_count(void)
{
    return 0;
}

uint32_t communicate_mqtt_get_cmd_count(void)
{
    return 0;
}

#endif /* CONFIG_TKADD_MQTT_ENABLE */
