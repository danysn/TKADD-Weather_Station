#include <stdio.h>
#include "sdkconfig.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_chip_info.h"
#include "esp_flash.h"
#include "esp_log.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "driver/temperature_sensor.h"

#include "sensor_types.h"
#include "crop_profile.h"
#include "i2c_bus.h"
#include "aht20.h"
#include "bmp280.h"
#include "temperature.h"
#include "humidity.h"
#include "pressure.h"
#include "analysis.h"
#include "battery.h"
#include "power_mgr.h"
#include "communicate.h"
#include "tkadd_ui.h"
#include "st7789.h"
#include "offline_buffer.h"
#include "esp_attr.h"
#include <math.h>
#include <string.h>
#include <stdbool.h>
static const char *TAG = "tkadd_main";

static const char *reset_reason_str(esp_reset_reason_t reason)
{
    switch (reason) {
        case ESP_RST_POWERON:   return "POWERON";
        case ESP_RST_EXT:       return "EXT_PIN";
        case ESP_RST_SW:        return "SW_RESET";
        case ESP_RST_PANIC:     return "PANIC";
        case ESP_RST_INT_WDT:   return "INT_WDT";
        case ESP_RST_TASK_WDT:  return "TASK_WDT";
        case ESP_RST_WDT:       return "OTHER_WDT";
        case ESP_RST_DEEPSLEEP: return "DEEPSLEEP";
        case ESP_RST_BROWNOUT:  return "BROWNOUT";
        case ESP_RST_SDIO:      return "SDIO";
        case ESP_RST_USB:       return "USB";
        case ESP_RST_JTAG:      return "JTAG";
        default:                return "UNKNOWN";
    }
}

static bool init_battery_if_enabled(void)
{
#ifdef CONFIG_TKADD_BAT_ADC_ENABLE
    esp_err_t err = battery_init(CONFIG_TKADD_BAT_ADC_GPIO,
                                 CONFIG_TKADD_BAT_DIVIDER_NUM,
                                 CONFIG_TKADD_BAT_DIVIDER_DEN,
                                 (uint16_t)CONFIG_TKADD_BAT_WARN_MV,
                                 (uint16_t)CONFIG_TKADD_BAT_LOW_MV);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "Battery ADC init failed: %s", esp_err_to_name(err));
        return false;
    }
    return true;
#else
    return false;
#endif
}

static void init_analysis_defaults(void)
{
    analysis_config_t acfg = {
        .ema_alpha_x100 = (uint8_t)CONFIG_TKADD_EMA_ALPHA_X100,
        .p0_pa_x10 = (uint32_t)CONFIG_TKADD_P0_PA_X10,
        .event_temp_delta_x100 = (int16_t)CONFIG_TKADD_EVENT_TEMP_DELTA_X100,
        .event_rh_delta_x100 = (uint16_t)CONFIG_TKADD_EVENT_RH_DELTA_X100,
        .event_press_delta_pa_x10 = (uint32_t)CONFIG_TKADD_EVENT_PRESS_DELTA_PA_X10,
    };
    ESP_ERROR_CHECK(analysis_init(&acfg));
}

/* Last good value per channel. A failed sensor must NOT feed 0 into the median/EMA
 * (it would drag the filtered value down), so the last valid reading is held instead.
 * RTC memory so it also survives LOGGER deep-sleep cycles. */
static RTC_DATA_ATTR struct {
    bool t_valid, rh_valid, p_valid;
    int16_t t_x100;
    uint16_t rh_x100;
    uint32_t p_pa_x10;
} s_last_good;

static void process_sample(env_sample_t *raw, bool t_ok, bool rh_ok, bool p_ok,
                           env_sample_t *filt, analysis_derived_t *derived)
{
    bool missing = false;
    if (t_ok) { s_last_good.t_x100 = raw->temp_c_x100; s_last_good.t_valid = true; }
    else if (s_last_good.t_valid) { raw->temp_c_x100 = s_last_good.t_x100; }
    else { missing = true; }
    if (rh_ok) { s_last_good.rh_x100 = raw->rh_x100; s_last_good.rh_valid = true; }
    else if (s_last_good.rh_valid) { raw->rh_x100 = s_last_good.rh_x100; }
    else { missing = true; }
    if (p_ok) { s_last_good.p_pa_x10 = raw->press_pa_x10; s_last_good.p_valid = true; }
    else if (s_last_good.p_valid) { raw->press_pa_x10 = s_last_good.p_pa_x10; }
    else { missing = true; }

    if (missing) {
        /* No history to hold yet: skip analysis so the EMA is not seeded with 0. */
        ESP_LOGW(TAG, "Sensor error with no previous valid sample; skipping analysis");
        *filt = *raw;
        filt->flags |= ENV_FLAG_ERROR;
        memset(derived, 0, sizeof(*derived));
        return;
    }
    analysis_process(raw, filt, derived);
}

#ifdef CONFIG_TKADD_LOGGER_MQTT_UPLINK

/* ---- Offline buffer <-> telemetry conversion (fixed point, lossless at the 2-decimals payload resolution) ---- */
static offbuf_rec_t offbuf_pack(const env_sample_t *f, const analysis_derived_t *d,
                                const battery_status_t *bat)
{
    offbuf_rec_t r;
    memset(&r, 0, sizeof(r));
    r.t_rel_s = f->t_rel_s;
    r.press_pa_x10 = f->press_pa_x10;
    r.alt_x10 = (int32_t)lroundf(d->altitude_m * 10.0f);
    r.temp_x100 = f->temp_c_x100;
    r.rh_x100 = f->rh_x100;
    r.dew_x100 = (int16_t)lroundf(d->dew_point_c * 100.0f);
    long ah = lroundf(d->abs_humidity_gm3 * 100.0f);
    r.ah_x100 = (uint16_t)(ah < 0 ? 0 : (ah > 65535 ? 65535 : ah));
    r.vbat_mv = bat->vbat_mv;
    r.seq = f->seq;
    r.soc_pct = bat->valid ? bat->soc_pct : 0;
    r.flags = f->flags;
    r.trend = (uint8_t)d->trend_3h;
    r.bat_valid = bat->valid ? 1 : 0;
    return r;
}

static void offbuf_unpack(const offbuf_rec_t *r, env_sample_t *f, analysis_derived_t *d,
                          battery_status_t *bat)
{
    memset(f, 0, sizeof(*f));
    memset(d, 0, sizeof(*d));
    memset(bat, 0, sizeof(*bat));
    f->temp_c_x100 = r->temp_x100;
    f->rh_x100 = r->rh_x100;
    f->press_pa_x10 = r->press_pa_x10;
    f->t_rel_s = r->t_rel_s;
    f->seq = r->seq;
    f->flags = r->flags;
    d->dew_point_c = r->dew_x100 / 100.0f;
    d->abs_humidity_gm3 = r->ah_x100 / 100.0f;
    d->altitude_m = r->alt_x10 / 10.0f;
    d->trend_3h = (press_trend_t)r->trend;
    bat->vbat_mv = r->vbat_mv;
    bat->soc_pct = r->soc_pct;
    bat->valid = (r->bat_valid != 0);
}

typedef struct {
    uint32_t sent;          /* samples PUBACKed in this cycle */
    const char *reason;     /* NULL = full success, otherwise why we went to sleep early */
} uplink_result_t;

static int64_t remaining_ms(int64_t deadline_us)
{
    int64_t r = (deadline_us - esp_timer_get_time()) / 1000LL;
    return r > 0 ? r : 0;
}

static uint32_t clamp_ms(int64_t rem, uint32_t want)
{
    return (uint32_t)((rem < (int64_t)want) ? rem : (int64_t)want);
}

/* One bounded uplink attempt. Always tears MQTT + Wi-Fi down before returning. */
static uplink_result_t logger_uplink(offbuf_t *ob, uint16_t live_seq)
{
    uplink_result_t res = { .sent = 0, .reason = NULL };
    int64_t deadline = esp_timer_get_time() + (int64_t)CONFIG_TKADD_LOGGER_UPLINK_BUDGET_MS * 1000LL;
    bool wifi_started = false;
    bool mqtt_started = false;
    int8_t rssi = 0;
    offbuf_rec_t rec;
    uint32_t heap_before = esp_get_free_heap_size();

    offbuf_mark_attempt(ob); /* count the attempt up-front: a crash/hang must not retry every wake */

    if (communicate_wifi_init() != ESP_OK) {
        res.reason = "wifi_init_failed";
        goto out;
    }
    wifi_started = true;
    if (communicate_wifi_wait_connected(clamp_ms(remaining_ms(deadline),
                                                 CONFIG_TKADD_LOGGER_WIFI_TIMEOUT_MS)) != ESP_OK) {
        res.reason = "wifi_timeout";
        goto out;
    }
    if (communicate_mqtt_init("LOGGER") != ESP_OK) {
        res.reason = "mqtt_init_failed";
        goto out;
    }
    mqtt_started = true;
    if (communicate_mqtt_wait_connected(clamp_ms(remaining_ms(deadline),
                                                 CONFIG_TKADD_LOGGER_MQTT_TIMEOUT_MS)) != ESP_OK) {
        res.reason = "mqtt_connect_timeout";
        goto out;
    }

    rssi = communicate_wifi_get_rssi();
    while (offbuf_peek(ob, 0, &rec)) {
        int64_t rem = remaining_ms(deadline);
        if (rem < 200) {
            res.reason = "uplink_budget_exhausted";
            break;
        }
        env_sample_t f;
        analysis_derived_t d;
        battery_status_t b;
        offbuf_unpack(&rec, &f, &d, &b);

        uint32_t now_s = power_mgr_get_elapsed_s();
        uint32_t age_s = (now_s >= rec.t_rel_s) ? (now_s - rec.t_rel_s) : 0;
        int msg_id = -1;
        if (communicate_mqtt_publish_logger_sample(&f, &d, &b, rssi, age_s,
                                                   rec.seq != live_seq, &msg_id) != ESP_OK) {
            res.reason = "publish_enqueue_failed";
            break;
        }
        esp_err_t ack = communicate_mqtt_wait_puback(msg_id,
                            clamp_ms(remaining_ms(deadline), CONFIG_TKADD_LOGGER_PUBACK_TIMEOUT_MS));
        if (ack != ESP_OK) {
            res.reason = (ack == ESP_ERR_TIMEOUT) ? "puback_timeout" : "mqtt_dropped";
            break;
        }
        offbuf_pop_sent(ob, 1); /* only now is the sample safe to forget */
        res.sent++;
    }

out:
    /* Partial drain that made progress (network is up): retry on the next wake instead of waiting N samples.
     * Pure connect failures (sent==0) keep the N-sample back-off to protect the battery. */
    if (res.sent > 0 && offbuf_count(ob) > 0) {
        offbuf_mark_due(ob);
    }
    /* Clean teardown before deep sleep (no auto-reconnect/retry loops survive this point) */
    if (mqtt_started) {
        communicate_mqtt_deinit();
    }
    if (wifi_started) {
        communicate_wifi_deinit();
    }
    ESP_LOGI(TAG, "Uplink done: sent=%lu left=%u reason=%s | heap free %lu -> %lu, min_heap=%lu",
             (unsigned long)res.sent, (unsigned)offbuf_count(ob),
             res.reason ? res.reason : "ok",
             (unsigned long)heap_before, (unsigned long)esp_get_free_heap_size(),
             (unsigned long)esp_get_minimum_free_heap_size());
    return res;
}

#endif /* CONFIG_TKADD_LOGGER_MQTT_UPLINK */

static void run_logger_cycle(void)
{
    power_profile_t prof = {0};
    prof.wakeup_cause = esp_sleep_get_wakeup_cause();
    prof.wake_count = power_mgr_get_wake_count();
    prof.boot_ms = (uint32_t)(esp_timer_get_time() / 1000ULL);

    /* Phase 1: Sensors + Battery ADC */
    int64_t t_sensor_start = esp_timer_get_time();

    ESP_ERROR_CHECK(i2c_bus_init(CONFIG_TKADD_I2C_SDA_GPIO, CONFIG_TKADD_I2C_SCL_GPIO));
    i2c_master_bus_handle_t bus = i2c_bus_get_handle();
    esp_err_t aht_err = aht20_init(bus);
    esp_err_t bmp_err = bmp280_init(bus);
    if (aht_err != ESP_OK) {
        ESP_LOGE(TAG, "AHT20 init failed: %s", esp_err_to_name(aht_err));
    }
    if (bmp_err != ESP_OK) {
        ESP_LOGE(TAG, "BMP280 init failed: %s", esp_err_to_name(bmp_err));
    }

    bool bat_enabled = init_battery_if_enabled();

    if (aht_err == ESP_OK) {
        aht20_start();
    }
    if (bmp_err == ESP_OK) {
        bmp280_start();
    }

    /* AHT20 requires >= 80 ms; sample battery during wait */
    battery_status_t bat = {0};
    if (bat_enabled) {
        battery_read(&bat);
    }
    vTaskDelay(pdMS_TO_TICKS(85));

    aht20_data_t aht_data = {0};
    bmp280_data_t bmp_data = {0};
    bool aht_ok = (aht_err == ESP_OK) && (aht20_read(&aht_data) == ESP_OK);
    bool bmp_ok = (bmp_err == ESP_OK) && (bmp280_read(&bmp_data) == ESP_OK);

    prof.sensor_ms = (uint32_t)((esp_timer_get_time() - t_sensor_start) / 1000ULL);

    /* Phase 2: Signal processing & derived metrics (RTC EMA retained) */
    int64_t t_analysis_start = esp_timer_get_time();
    init_analysis_defaults();

    uint16_t seq = power_mgr_next_seq();
    env_sample_t raw = {
        .temp_c_x100 = temperature_combine_x100(aht_data.temp_c_x100, aht_ok,
                                                bmp_data.temp_c_x100, bmp_ok),
        .rh_x100 = aht_ok ? humidity_clamp_x100(aht_data.rh_x100) : 0,
        .press_pa_x10 = bmp_ok ? pressure_normalize_pa_x10(bmp_data.press_pa_x10) : 0,
        .t_rel_s = power_mgr_get_elapsed_s(),
        .seq = seq,
        .flags = (!aht_ok || !bmp_ok) ? ENV_FLAG_ERROR : 0,
    };

    env_sample_t filt = {0};
    analysis_derived_t derived = {0};
    process_sample(&raw, aht_ok || bmp_ok, aht_ok, bmp_ok, &filt, &derived);
    prof.analysis_ms = (uint32_t)((esp_timer_get_time() - t_analysis_start) / 1000ULL);

    if (bat.valid) {
        ESP_LOGI(TAG,
                 "[LOGGER #%u t=%lus] T=%.2fC RH=%.2f%% P=%.2fhPa | Td=%.2fC AH=%.2fg/m3 Alt=%.1fm Trend=%s ev=%d | Bat=%umV (%u%%)%s",
                 filt.seq,
                 (unsigned long)filt.t_rel_s,
                 filt.temp_c_x100 / 100.0,
                 filt.rh_x100 / 100.0,
                 filt.press_pa_x10 / 1000.0,
                 derived.dew_point_c,
                 derived.abs_humidity_gm3,
                 derived.altitude_m,
                 analysis_trend_str(derived.trend_3h),
                 (filt.flags & ENV_FLAG_EVENT) ? 1 : 0,
                 bat.vbat_mv,
                 bat.soc_pct,
                 bat.is_low ? " [LOW BAT]" : (bat.is_warn ? " [WARN BAT]" : ""));
    } else {
        ESP_LOGI(TAG,
                 "[LOGGER #%u t=%lus] T=%.2fC RH=%.2f%% P=%.2fhPa | Td=%.2fC AH=%.2fg/m3 Alt=%.1fm Trend=%s ev=%d | Bat=N/A (%umV)",
                 filt.seq,
                 (unsigned long)filt.t_rel_s,
                 filt.temp_c_x100 / 100.0,
                 filt.rh_x100 / 100.0,
                 filt.press_pa_x10 / 1000.0,
                 derived.dew_point_c,
                 derived.abs_humidity_gm3,
                 derived.altitude_m,
                 analysis_trend_str(derived.trend_3h),
                 (filt.flags & ENV_FLAG_EVENT) ? 1 : 0,
                 bat.vbat_mv);
    }

#ifdef CONFIG_TKADD_LOGGER_MQTT_UPLINK
    /* Phase 2b: persist the new sample FIRST (RTC ring buffer) so no failure below can lose it */
    offbuf_t *ob = offbuf_rtc_instance();
    if (!offbuf_validate_or_reset(ob)) {
        ESP_LOGW(TAG, "Offline buffer invalid/uninitialized (reset_reason=%s): cleared",
                 reset_reason_str(esp_reset_reason()));
    }
    offbuf_rec_t new_rec = offbuf_pack(&filt, &derived, &bat);
    if (offbuf_push(ob, &new_rec)) {
        ESP_LOGW(TAG, "Offline buffer FULL: oldest sample overwritten (dropped=%lu)",
                 (unsigned long)offbuf_dropped(ob));
    }
#endif

    /* Phase 3: BLE Advertising burst (0x181A, TX <= +9 dBm) */
    int64_t t_radio_start = esp_timer_get_time();
    esp_err_t ble_err = communicate_ble_advertise_once(&filt, &bat,
                                                       CONFIG_TKADD_BLE_ADV_DURATION_MS);
    if (ble_err != ESP_OK) {
        ESP_LOGW(TAG, "BLE advertise failed: %s", esp_err_to_name(ble_err));
    }
    prof.radio_ms = (uint32_t)((esp_timer_get_time() - t_radio_start) / 1000ULL);

    /* Release peripherals cleanly before deep sleep */
    if (bat_enabled) {
        battery_deinit();
    }
    if (aht_err == ESP_OK) {
        aht20_deinit();
    }
    if (bmp_err == ESP_OK) {
        bmp280_deinit();
    }
    i2c_bus_deinit();

#ifdef CONFIG_TKADD_LOGGER_MQTT_UPLINK
    /* Phase 3b: decide whether to power Wi-Fi/MQTT this wake (batching, low-battery guard) */
    const char *sleep_reason = "batching";
    uint32_t sent_now = 0;
    bool due = (offbuf_since_try(ob) >= CONFIG_TKADD_LOGGER_BATCH_N);
    bool low_bat_skip = false;
#ifdef CONFIG_TKADD_LOGGER_SKIP_UPLINK_LOW_BAT
    low_bat_skip = bat.valid && bat.is_low &&
                   ((uint32_t)offbuf_count(ob) * 4U < (uint32_t)OFFBUF_CAPACITY * 3U);
#endif
    if (!due) {
        sleep_reason = "batching (radio off)";
    } else if (low_bat_skip) {
        sleep_reason = "low_battery (radio off)";
    } else {
        int64_t t_up = esp_timer_get_time();
        uplink_result_t ur = logger_uplink(ob, filt.seq);
        prof.radio_ms += (uint32_t)((esp_timer_get_time() - t_up) / 1000ULL);
        sent_now = ur.sent;
        sleep_reason = ur.reason ? ur.reason : "uplink_ok";
    }
    ESP_LOGI(TAG, "BUFFER buffered=%u/%d sent=%lu (this wake=%lu) dropped=%lu wake_cnt=%lu | sleep_reason=%s",
             (unsigned)offbuf_count(ob), OFFBUF_CAPACITY,
             (unsigned long)offbuf_sent(ob), (unsigned long)sent_now,
             (unsigned long)offbuf_dropped(ob), (unsigned long)prof.wake_count, sleep_reason);
    if (offbuf_count(ob) > 0) {
        ESP_LOGW(TAG, "%u sample(s) kept in RTC buffer for later back-fill", (unsigned)offbuf_count(ob));
    }
#endif

    prof.total_ms = (uint32_t)(esp_timer_get_time() / 1000ULL);
    power_mgr_log_profile(&prof);

#if defined(CONFIG_TKADD_MODE_AUTO) && defined(CONFIG_TKADD_LCD_ENABLE)
    if (CONFIG_TKADD_DISPLAY_DETECT_GPIO >= 0) {
        /* If LCD was plugged in while LOGGER was awake, switch to DEMO immediately */
        if (st7789_display_detect(CONFIG_TKADD_DISPLAY_DETECT_GPIO)) {
            ESP_LOGI(TAG, "Display attached while LOGGER active -> restarting into DEMO");
            fflush(stdout);
            esp_restart();
        }
        power_mgr_enable_display_wakeup(CONFIG_TKADD_DISPLAY_DETECT_GPIO);
    }
#endif

    /* Phase 4: Deep Sleep */
    power_mgr_enter_deep_sleep(CONFIG_TKADD_LOGGER_INTERVAL_S);
}

static bool select_demo_mode(void)
{
#if defined(CONFIG_TKADD_MODE_FORCE_DEMO)
    ESP_LOGI(TAG, "Mode select: DEMO (forced by Kconfig TKADD_MODE_FORCE_DEMO)");
    return true;
#elif defined(CONFIG_TKADD_MODE_FORCE_LOGGER)
    ESP_LOGI(TAG, "Mode select: LOGGER (forced by Kconfig TKADD_MODE_FORCE_LOGGER)");
    return false;
#else
#if !defined(CONFIG_TKADD_LCD_ENABLE)
    ESP_LOGW(TAG, "Mode select: LOGGER (AUTO but TKADD_LCD_ENABLE is off)");
    return false;
#else
    if (CONFIG_TKADD_DISPLAY_DETECT_GPIO < 0) {
        ESP_LOGW(TAG, "Mode select: LOGGER (AUTO but TKADD_DISPLAY_DETECT_GPIO=-1, detection disabled)");
        return false;
    }
    bool present = st7789_display_detect(CONFIG_TKADD_DISPLAY_DETECT_GPIO);
    ESP_LOGI(TAG, "Mode select: %s (AUTO, display_detect GPIO%d -> %s)",
             present ? "DEMO" : "LOGGER", CONFIG_TKADD_DISPLAY_DETECT_GPIO,
             present ? "display present (LOW)" : "no display (HIGH/unstable)");
    return present;
#endif
#endif
}

void app_main(void)
{
    esp_chip_info_t chip_info;
    esp_chip_info(&chip_info);

    uint32_t flash_size = 0;
    esp_flash_get_size(NULL, &flash_size);

    esp_reset_reason_t rst_reason = esp_reset_reason();
    const crop_profile_t *crop = crop_profile_get_active();
    bool demo_mode = select_demo_mode();
    ESP_LOGI(TAG, "TKADD boot OK | id=%s | mode=%s | crop=%s (%s) | reset_reason=%s (%d) | %s (%d cores, flash=%lu MB)",
             CONFIG_TKADD_DEVICE_ID,
             demo_mode ? "DEMO" : "LOGGER",
             crop->key,
             crop->name_lcd,
             reset_reason_str(rst_reason),
             (int)rst_reason,
             CONFIG_IDF_TARGET,
             chip_info.cores,
             (unsigned long)(flash_size / (1024 * 1024)));

    if (!demo_mode) {
        /* LOGGER: no SPI/ST7789 init; tkadd_ui_* are never called (and are no-ops when not ready). */
        if (CONFIG_TKADD_LOGGER_USB_DEBUG_DELAY_MS > 0) {
            vTaskDelay(pdMS_TO_TICKS(CONFIG_TKADD_LOGGER_USB_DEBUG_DELAY_MS));
        }
        power_mgr_init();
        run_logger_cycle();
        return;
    }

    temperature_sensor_handle_t tsens = NULL;
    temperature_sensor_config_t tsens_cfg = TEMPERATURE_SENSOR_CONFIG_DEFAULT(10, 80);
    if (temperature_sensor_install(&tsens_cfg, &tsens) == ESP_OK) {
        if (temperature_sensor_enable(tsens) != ESP_OK) {
            ESP_LOGW(TAG, "Internal temp sensor enable failed");
            tsens = NULL;
        }
    } else {
        ESP_LOGW(TAG, "Internal temp sensor install failed");
        tsens = NULL;
    }

    ESP_ERROR_CHECK(i2c_bus_init(CONFIG_TKADD_I2C_SDA_GPIO, CONFIG_TKADD_I2C_SCL_GPIO));
    ESP_ERROR_CHECK(i2c_bus_scan());

    i2c_master_bus_handle_t bus = i2c_bus_get_handle();
    esp_err_t aht_err = aht20_init(bus);
    esp_err_t bmp_err = bmp280_init(bus);
    if (aht_err != ESP_OK) {
        ESP_LOGE(TAG, "AHT20 init failed: %s", esp_err_to_name(aht_err));
    }
    if (bmp_err != ESP_OK) {
        ESP_LOGE(TAG, "BMP280 init failed: %s", esp_err_to_name(bmp_err));
    }

    bool bat_enabled = init_battery_if_enabled();
    init_analysis_defaults();

    bool lcd_ready = false;
#ifdef CONFIG_TKADD_LCD_ENABLE
    st7789_config_t lcd_cfg = {
        .cs_gpio = CONFIG_TKADD_LCD_CS_GPIO,
        .dc_gpio = CONFIG_TKADD_LCD_DC_GPIO,
        .rst_gpio = CONFIG_TKADD_LCD_RST_GPIO,
        .mosi_gpio = CONFIG_TKADD_LCD_MOSI_GPIO,
        .clk_gpio = CONFIG_TKADD_LCD_CLK_GPIO,
        .spi_clock_hz = CONFIG_TKADD_LCD_SPI_CLOCK_MHZ * 1000000,
    };
    if (tkadd_ui_init(&lcd_cfg) == ESP_OK) {
        lcd_ready = true;
    } else {
        ESP_LOGW(TAG, "ST7789VW LCD init failed; continuing without display");
    }
#endif

    if (communicate_wifi_init() == ESP_OK) {
        ESP_ERROR_CHECK(communicate_webserver_start());
        if (communicate_mqtt_init("DEMO") != ESP_OK) {
            ESP_LOGW(TAG, "MQTT skipped (check CONFIG_TKADD_MQTT_BROKER_URI)");
        }
    } else {
        ESP_LOGW(TAG, "Wi-Fi skipped (check CONFIG_TKADD_WIFI_SSID)");
    }

#ifdef CONFIG_TKADD_CSV_OUTPUT
    printf("seq,t_s,t_raw_c,t_filt_c,rh_raw,rh_filt,p_raw_hpa,p_filt_hpa,dew_c,ah_gm3,alt_m,flags,chip_temp_c,rssi_dbm,i2c_err,wifi_disc,min_heap\n");
    fflush(stdout);
#endif

    uint16_t seq = 0;
    uint32_t i2c_err_cnt = 0;
    int64_t last_mqtt_pub_us = -1;
#if defined(CONFIG_TKADD_MODE_AUTO) && defined(CONFIG_TKADD_LCD_ENABLE)
    uint8_t lcd_absent_streak = 0;
#endif
    TickType_t last_wake = xTaskGetTickCount();
    while (1) {
        int64_t cycle_start_us = esp_timer_get_time();
        if (aht_err == ESP_OK) {
            aht20_start();
        }
        if (bmp_err == ESP_OK) {
            bmp280_start();
        }

        battery_status_t bat = {0};
        if (bat_enabled) {
            battery_read(&bat);
        }

        /* AHT20 requires >= 80 ms; both sensors measure in parallel */
        vTaskDelay(pdMS_TO_TICKS(85));

        aht20_data_t aht_data = {0};
        bmp280_data_t bmp_data = {0};
        bool aht_ok = (aht_err == ESP_OK) && (aht20_read(&aht_data) == ESP_OK);
        bool bmp_ok = (bmp_err == ESP_OK) && (bmp280_read(&bmp_data) == ESP_OK);
        if (!aht_ok || !bmp_ok) {
            i2c_err_cnt++;
        }

        float chip_temp_c = -99.0f;
        if (tsens != NULL) {
            if (temperature_sensor_get_celsius(tsens, &chip_temp_c) != ESP_OK) {
                chip_temp_c = -99.0f;
            }
        }

        int8_t rssi = communicate_wifi_get_rssi();
        uint32_t wifi_disc = communicate_wifi_get_disconnect_count();
        uint32_t min_heap = esp_get_minimum_free_heap_size();

        env_sample_t raw = {
            .temp_c_x100 = temperature_combine_x100(aht_data.temp_c_x100, aht_ok,
                                                    bmp_data.temp_c_x100, bmp_ok),
            .rh_x100 = aht_ok ? humidity_clamp_x100(aht_data.rh_x100) : 0,
            .press_pa_x10 = bmp_ok ? pressure_normalize_pa_x10(bmp_data.press_pa_x10) : 0,
            .t_rel_s = (uint32_t)(esp_timer_get_time() / 1000000ULL),
            .seq = ++seq,
            .flags = (!aht_ok || !bmp_ok) ? ENV_FLAG_ERROR : 0,
        };

        env_sample_t filt = {0};
        analysis_derived_t derived = {0};
        process_sample(&raw, aht_ok || bmp_ok, aht_ok, bmp_ok, &filt, &derived);

        communicate_webserver_update(&filt, &derived);
        communicate_webserver_update_battery(&bat);

        if (communicate_mqtt_is_connected()) {
            int64_t now_us = esp_timer_get_time();
            uint32_t pub_int_ms = communicate_mqtt_get_publish_interval_ms();
            bool force_pub = communicate_mqtt_consume_measure_now();
            if (force_pub || last_mqtt_pub_us < 0 ||
                (now_us - last_mqtt_pub_us) >= ((int64_t)pub_int_ms * 1000LL)) {
                if (communicate_mqtt_publish_telemetry(&filt, &derived, &bat, rssi, "DEMO") == ESP_OK) {
                    last_mqtt_pub_us = now_us;
                }
            }
        }

        char ip_buf[16] = "0.0.0.0";
        communicate_wifi_get_ip(ip_buf, sizeof(ip_buf));

        if (lcd_ready) {
            tkadd_ui_update(&filt, &derived, &bat, ip_buf, rssi, chip_temp_c);
        }

#if defined(CONFIG_TKADD_MODE_AUTO) && defined(CONFIG_TKADD_LCD_ENABLE)
        if (CONFIG_TKADD_DISPLAY_DETECT_GPIO >= 0) {
            bool present = lcd_ready
                               ? st7789_probe_present_idle(CONFIG_TKADD_DISPLAY_DETECT_GPIO)
                               : st7789_display_detect(CONFIG_TKADD_DISPLAY_DETECT_GPIO);
            if (!present) {
                lcd_absent_streak++;
                ESP_LOGW(TAG, "Display detect HIGH (%u/2) on GPIO%d",
                         (unsigned)lcd_absent_streak, CONFIG_TKADD_DISPLAY_DETECT_GPIO);
                if (lcd_absent_streak >= 2) {
                    ESP_LOGW(TAG, "Display detached -> restarting into LOGGER mode");
                    communicate_mqtt_deinit();
                    communicate_wifi_deinit();
                    if (lcd_ready) {
                        st7789_deinit();
                    }
                    if (bat_enabled) {
                        battery_deinit();
                    }
                    if (aht_err == ESP_OK) {
                        aht20_deinit();
                    }
                    if (bmp_err == ESP_OK) {
                        bmp280_deinit();
                    }
                    i2c_bus_deinit();
                    fflush(stdout);
                    esp_restart();
                }
            } else {
                lcd_absent_streak = 0;
            }
        }
#endif

#ifdef CONFIG_TKADD_CSV_OUTPUT
        printf("%u,%lu,%.2f,%.2f,%.2f,%.2f,%.2f,%.2f,%.2f,%.2f,%.1f,0x%02X,%.2f,%d,%lu,%lu,%lu\n",
               filt.seq,
               (unsigned long)filt.t_rel_s,
               raw.temp_c_x100 / 100.0,
               filt.temp_c_x100 / 100.0,
               raw.rh_x100 / 100.0,
               filt.rh_x100 / 100.0,
               raw.press_pa_x10 / 1000.0,
               filt.press_pa_x10 / 1000.0,
               derived.dew_point_c,
               derived.abs_humidity_gm3,
               derived.altitude_m,
               filt.flags,
               chip_temp_c,
               rssi,
               (unsigned long)i2c_err_cnt,
               (unsigned long)wifi_disc,
               (unsigned long)min_heap);
        fflush(stdout);
#else
        const char *rssi_warn = (rssi == -127) ? " [DISCONNECTED]"
                              : (rssi < -80)   ? " [CRIT: WEAK]"
                              : (rssi < -70)   ? " [WARN: LOW]"
                                               : "";
        char bat_buf[36];
        if (bat.valid) {
            snprintf(bat_buf, sizeof(bat_buf), "%umV(%u%%)%s",
                     bat.vbat_mv, bat.soc_pct,
                     bat.is_low ? "[LOW]" : (bat.is_warn ? "[WARN]" : ""));
        } else {
            snprintf(bat_buf, sizeof(bat_buf), "N/A(%umV)", bat.vbat_mv);
        }

        ESP_LOGI(TAG,
                 "[#%u t=%lus] Raw(T=%.2f RH=%.2f P=%.2f) -> Filt(T=%.2f RH=%.2f P=%.2f) | Td=%.2fC AH=%.2fg/m3 Alt=%.1fm Trend=%s ev=%d | WiFi=%s rssi=%d%s | MQTT=%s(%s,pub=%lu,cmd=%lu) | Bat=%s | ChipT=%.1fC i2c_err=%lu wifi_disc=%lu min_heap=%lu",
                 filt.seq,
                 (unsigned long)filt.t_rel_s,
                 raw.temp_c_x100 / 100.0,
                 raw.rh_x100 / 100.0,
                 raw.press_pa_x10 / 1000.0,
                 filt.temp_c_x100 / 100.0,
                 filt.rh_x100 / 100.0,
                 filt.press_pa_x10 / 1000.0,
                 derived.dew_point_c,
                 derived.abs_humidity_gm3,
                 derived.altitude_m,
                 analysis_trend_str(derived.trend_3h),
                 (filt.flags & ENV_FLAG_EVENT) ? 1 : 0,
                 ip_buf,
                 rssi,
                 rssi_warn,
                 communicate_mqtt_is_connected() ? "ON" : "OFF",
                 communicate_mqtt_is_tls() ? "TLS" : "TCP",
                 (unsigned long)communicate_mqtt_get_pub_count(),
                 (unsigned long)communicate_mqtt_get_cmd_count(),
                 bat_buf,
                 chip_temp_c,
                 (unsigned long)i2c_err_cnt,
                 (unsigned long)wifi_disc,
                 (unsigned long)min_heap);
        if (rssi != -127 && rssi < -80) {
            ESP_LOGW(TAG, "RSSI critical (%d dBm): check DIY antenna alignment/connection", rssi);
        }
        if (chip_temp_c > 65.0f) {
            ESP_LOGW(TAG, "Chip die temperature high (%.1f C): inspect thermal/RF load", chip_temp_c);
        }
        if (bat.valid && bat.is_low) {
            ESP_LOGW(TAG, "Li-Po battery ALARM: %u mV (%u%%) <= %d mV",
                     bat.vbat_mv, bat.soc_pct, CONFIG_TKADD_BAT_LOW_MV);
        } else if (bat.valid && bat.is_warn) {
            ESP_LOGW(TAG, "Li-Po battery WARN: %u mV (%u%%) <= %d mV",
                     bat.vbat_mv, bat.soc_pct, CONFIG_TKADD_BAT_WARN_MV);
        }
#endif

        /* Fixed-rate period (no drift): LCD/sampling every DEMO_INTERVAL_MS (2000).
         * MQTT publish is throttled separately above via publish_interval_ms. */
        uint32_t busy_ms = (uint32_t)((esp_timer_get_time() - cycle_start_us) / 1000LL);
        if (busy_ms >= CONFIG_TKADD_DEMO_INTERVAL_MS) {
            ESP_LOGW(TAG, "DEMO cycle overrun: %lu ms >= %d ms",
                     (unsigned long)busy_ms, CONFIG_TKADD_DEMO_INTERVAL_MS);
            last_wake = xTaskGetTickCount(); /* resync: avoid catch-up burst after long Wi-Fi/MQTT block */
        }
        vTaskDelayUntil(&last_wake, pdMS_TO_TICKS(CONFIG_TKADD_DEMO_INTERVAL_MS));
    }
}
