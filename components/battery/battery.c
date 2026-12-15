#include "battery.h"
#include "esp_adc/adc_oneshot.h"
#include "esp_adc/adc_cali.h"
#include "esp_adc/adc_cali_scheme.h"
#include "esp_log.h"

static const char *TAG = "battery";

#define BAT_ADC_SAMPLES 16

static adc_oneshot_unit_handle_t s_adc_handle = NULL;
static adc_cali_handle_t s_cali_handle = NULL;
static adc_channel_t s_channel = ADC_CHANNEL_0;
static uint32_t s_div_num = 2;
static uint32_t s_div_den = 1;
static uint16_t s_warn_mv = 3500;
static uint16_t s_low_mv = 3400;
static bool s_initialized = false;

/*
 * 21-point nonlinear 1S Li-Po operating discharge curve across 3.40V..3.90V (0.50V optimal span).
 * - 3900 mV (100%): settled full operating voltage after unplugging charger (4.20V is charge voltage;
 *                   readings > 3900 mV while charging clamp cleanly to 100%).
 * - 3500 mV ( 10%): lower-knee yellow warning threshold (s_warn_mv).
 * - 3400 mV (  0%): red alarm / stability cutoff threshold (s_low_mv).
 * Shape preserves Li-Po discharge physics: steep lower knee (3400..3535 mV),
 * flat mid-discharge plateau (3560..3765 mV), and upper slope (3788..3900 mV).
 */
static const struct {
    uint16_t mv;
    uint8_t  pct;
} s_lipo_lut[] = {
    { 3400,   0 },
    { 3460,   5 },
    { 3500,  10 },
    { 3535,  15 },
    { 3560,  20 },
    { 3580,  25 },
    { 3600,  30 },
    { 3618,  35 },
    { 3635,  40 },
    { 3652,  45 },
    { 3670,  50 },
    { 3688,  55 },
    { 3706,  60 },
    { 3725,  65 },
    { 3745,  70 },
    { 3765,  75 },
    { 3788,  80 },
    { 3813,  85 },
    { 3840,  90 },
    { 3869,  95 },
    { 3900, 100 },
};

static uint8_t lipo_mv_to_soc(uint16_t mv)
{
    const size_t n = sizeof(s_lipo_lut) / sizeof(s_lipo_lut[0]);
    if (mv <= s_lipo_lut[0].mv) {
        return 0;
    }
    if (mv >= s_lipo_lut[n - 1].mv) {
        return 100;
    }
    for (size_t i = 0; i + 1 < n; i++) {
        uint16_t v0 = s_lipo_lut[i].mv;
        uint16_t v1 = s_lipo_lut[i + 1].mv;
        if (mv >= v0 && mv <= v1) {
            uint8_t p0 = s_lipo_lut[i].pct;
            uint8_t p1 = s_lipo_lut[i + 1].pct;
            uint32_t span = (uint32_t)(v1 - v0);
            return (uint8_t)(p0 + (((uint32_t)(mv - v0) * (p1 - p0) + span / 2U) / span));
        }
    }
    return 0;
}

esp_err_t battery_init(int gpio_num, uint32_t div_num, uint32_t div_den,
                       uint16_t warn_mv, uint16_t low_mv)
{
    if (s_initialized) {
        return ESP_OK;
    }
    if (div_num == 0 || div_den == 0) {
        return ESP_ERR_INVALID_ARG;
    }
    if (warn_mv < low_mv) {
        warn_mv = low_mv;
    }

    adc_unit_t unit = ADC_UNIT_1;
    esp_err_t err = adc_oneshot_io_to_channel(gpio_num, &unit, &s_channel);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "GPIO %d is not a valid ADC pin: %s", gpio_num, esp_err_to_name(err));
        return err;
    }
    if (unit != ADC_UNIT_1) {
        ESP_LOGW(TAG, "GPIO %d is on ADC2 (may conflict with Wi-Fi); ADC1 recommended", gpio_num);
    }

    adc_oneshot_unit_init_cfg_t unit_cfg = {
        .unit_id = unit,
        .ulp_mode = ADC_ULP_MODE_DISABLE,
    };
    err = adc_oneshot_new_unit(&unit_cfg, &s_adc_handle);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "adc_oneshot_new_unit failed: %s", esp_err_to_name(err));
        return err;
    }

    adc_oneshot_chan_cfg_t chan_cfg = {
        .bitwidth = ADC_BITWIDTH_DEFAULT,
        .atten = ADC_ATTEN_DB_12,
    };
    err = adc_oneshot_config_channel(s_adc_handle, s_channel, &chan_cfg);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "adc_oneshot_config_channel failed: %s", esp_err_to_name(err));
        adc_oneshot_del_unit(s_adc_handle);
        s_adc_handle = NULL;
        return err;
    }

#if ADC_CALI_SCHEME_CURVE_FITTING_SUPPORTED
    adc_cali_curve_fitting_config_t cali_cfg = {
        .unit_id = unit,
        .chan = s_channel,
        .atten = ADC_ATTEN_DB_12,
        .bitwidth = ADC_BITWIDTH_DEFAULT,
    };
    if (adc_cali_create_scheme_curve_fitting(&cali_cfg, &s_cali_handle) != ESP_OK) {
        ESP_LOGW(TAG, "ADC curve-fitting calibration unavailable; using raw approximation");
        s_cali_handle = NULL;
    }
#endif

    s_div_num = div_num;
    s_div_den = div_den;
    s_warn_mv = warn_mv;
    s_low_mv = low_mv;
    s_initialized = true;

    ESP_LOGI(TAG, "Battery ADC ready | GPIO%d (unit=%d ch=%d) ratio=%lu/%lu warn=%umV low=%umV cali=%s",
             gpio_num, (int)unit + 1, (int)s_channel,
             (unsigned long)s_div_num, (unsigned long)s_div_den,
             s_warn_mv, s_low_mv, s_cali_handle ? "curve" : "raw");
    return ESP_OK;
}

esp_err_t battery_read(battery_status_t *out)
{
    if (out == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    *out = (battery_status_t){0};

    if (!s_initialized || s_adc_handle == NULL) {
        return ESP_ERR_INVALID_STATE;
    }

    int32_t raw_sum = 0;
    int valid_reads = 0;
    for (int i = 0; i < BAT_ADC_SAMPLES; i++) {
        int raw = 0;
        if (adc_oneshot_read(s_adc_handle, s_channel, &raw) == ESP_OK) {
            raw_sum += raw;
            valid_reads++;
        }
    }
    if (valid_reads == 0) {
        return ESP_FAIL;
    }

    int raw_avg = (int)(raw_sum / valid_reads);
    int pin_mv = 0;
    if (s_cali_handle != NULL) {
        esp_err_t err = adc_cali_raw_to_voltage(s_cali_handle, raw_avg, &pin_mv);
        if (err != ESP_OK) {
            pin_mv = (raw_avg * 2500) / 4095;
        }
    } else {
        pin_mv = (raw_avg * 2500) / 4095;
    }

    uint32_t vbat_mv = ((uint32_t)pin_mv * s_div_num) / s_div_den;
    if (vbat_mv > 6000) {
        vbat_mv = 6000;
    }

    out->vbat_mv = (uint16_t)vbat_mv;
    out->valid = (vbat_mv >= 2500);
    if (out->valid) {
        out->soc_pct = lipo_mv_to_soc(out->vbat_mv);
        out->is_low = (out->vbat_mv <= s_low_mv);
        out->is_warn = (!out->is_low) && (out->vbat_mv <= s_warn_mv);
    } else {
        out->soc_pct = 0;
        out->is_warn = false;
        out->is_low = false;
    }

    return ESP_OK;
}

esp_err_t battery_deinit(void)
{
    if (!s_initialized) {
        return ESP_OK;
    }
#if ADC_CALI_SCHEME_CURVE_FITTING_SUPPORTED
    if (s_cali_handle != NULL) {
        adc_cali_delete_scheme_curve_fitting(s_cali_handle);
        s_cali_handle = NULL;
    }
#endif
    if (s_adc_handle != NULL) {
        adc_oneshot_del_unit(s_adc_handle);
        s_adc_handle = NULL;
    }
    s_initialized = false;
    return ESP_OK;
}
