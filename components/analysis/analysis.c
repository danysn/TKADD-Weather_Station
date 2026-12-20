#include "analysis.h"
#include <math.h>
#include <stdbool.h>
#include <stdlib.h>
#include "esp_attr.h"

#define MEDIAN_WIN_SIZE 5
/* 18 samples: LOGGER (10 min/sample) = 3 h window. DEMO (2 s/sample) = only 36 s,
 * so "3h trend" on the LCD/web is NOT a real 3-hour trend in DEMO mode (demo only). */
#define PRESS_HIST_SIZE 18

/* Retained across deep sleep in RTC memory */
RTC_DATA_ATTR static bool     s_rtc_initialized = false;
RTC_DATA_ATTR static int32_t  s_ema_temp_x100 = 0;
RTC_DATA_ATTR static uint32_t s_ema_rh_x100 = 0;
RTC_DATA_ATTR static uint32_t s_ema_press_pa_x10 = 0;
RTC_DATA_ATTR static int16_t  s_prev_temp_x100 = 0;
RTC_DATA_ATTR static uint16_t s_prev_rh_x100 = 0;
RTC_DATA_ATTR static uint32_t s_prev_press_pa_x10 = 0;
RTC_DATA_ATTR static uint32_t s_press_hist[PRESS_HIST_SIZE] = {0};
RTC_DATA_ATTR static uint8_t  s_press_hist_idx = 0;
RTC_DATA_ATTR static uint8_t  s_press_hist_cnt = 0;

/* Short-window median buffers (in-RAM for continuous sampling) */
static int16_t  s_win_temp[MEDIAN_WIN_SIZE] = {0};
static uint16_t s_win_rh[MEDIAN_WIN_SIZE] = {0};
static uint32_t s_win_press[MEDIAN_WIN_SIZE] = {0};
static uint8_t  s_win_cnt = 0;
static uint8_t  s_win_idx = 0;

static analysis_config_t s_cfg = {
    .ema_alpha_x100 = 30,
    .p0_pa_x10 = 1013250,
    .event_temp_delta_x100 = 150,
    .event_rh_delta_x100 = 500,
    .event_press_delta_pa_x10 = 2000,
};

static int cmp_i32(const void *a, const void *b)
{
    int32_t va = *(const int32_t *)a;
    int32_t vb = *(const int32_t *)b;
    return (va > vb) - (va < vb);
}

static int32_t median_i32(const int32_t *vals, uint8_t n)
{
    int32_t tmp[MEDIAN_WIN_SIZE];
    for (uint8_t i = 0; i < n; i++) {
        tmp[i] = vals[i];
    }
    qsort(tmp, n, sizeof(int32_t), cmp_i32);
    return tmp[n / 2];
}

esp_err_t analysis_init(const analysis_config_t *cfg)
{
    if (cfg != NULL) {
        s_cfg = *cfg;
        if (s_cfg.ema_alpha_x100 == 0 || s_cfg.ema_alpha_x100 > 100) {
            s_cfg.ema_alpha_x100 = 30;
        }
    }
    return ESP_OK;
}

esp_err_t analysis_process(const env_sample_t *raw_in,
                           env_sample_t *filtered_out,
                           analysis_derived_t *derived_out)
{
    if (raw_in == NULL || filtered_out == NULL || derived_out == NULL) {
        return ESP_ERR_INVALID_ARG;
    }

    *filtered_out = *raw_in;

    /* 1. Median filter over short window to reject spikes */
    s_win_temp[s_win_idx] = raw_in->temp_c_x100;
    s_win_rh[s_win_idx] = raw_in->rh_x100;
    s_win_press[s_win_idx] = raw_in->press_pa_x10;
    s_win_idx = (uint8_t)((s_win_idx + 1U) % MEDIAN_WIN_SIZE);
    if (s_win_cnt < MEDIAN_WIN_SIZE) {
        s_win_cnt++;
    }

    int32_t t_buf[MEDIAN_WIN_SIZE], rh_buf[MEDIAN_WIN_SIZE], p_buf[MEDIAN_WIN_SIZE];
    for (uint8_t i = 0; i < s_win_cnt; i++) {
        t_buf[i] = s_win_temp[i];
        rh_buf[i] = (int32_t)s_win_rh[i];
        p_buf[i] = (int32_t)s_win_press[i];
    }
    int32_t med_t = median_i32(t_buf, s_win_cnt);
    uint32_t med_rh = (uint32_t)median_i32(rh_buf, s_win_cnt);
    uint32_t med_p = (uint32_t)median_i32(p_buf, s_win_cnt);

    /* 2. Exponential Moving Average (EMA) */
    uint32_t a = s_cfg.ema_alpha_x100;
    if (!s_rtc_initialized) {
        s_ema_temp_x100 = med_t;
        s_ema_rh_x100 = med_rh;
        s_ema_press_pa_x10 = med_p;
        s_prev_temp_x100 = (int16_t)med_t;
        s_prev_rh_x100 = (uint16_t)med_rh;
        s_prev_press_pa_x10 = med_p;
        s_rtc_initialized = true;
    } else {
        s_ema_temp_x100 = (int32_t)((a * med_t + (100U - a) * s_ema_temp_x100) / 100U);
        s_ema_rh_x100 = (a * med_rh + (100U - a) * s_ema_rh_x100) / 100U;
        s_ema_press_pa_x10 = (a * med_p + (100U - a) * s_ema_press_pa_x10) / 100U;
    }

    filtered_out->temp_c_x100 = (int16_t)s_ema_temp_x100;
    filtered_out->rh_x100 = (uint16_t)s_ema_rh_x100;
    filtered_out->press_pa_x10 = s_ema_press_pa_x10;

    /* 3. Event detection */
    int32_t dt = abs((int32_t)filtered_out->temp_c_x100 - (int32_t)s_prev_temp_x100);
    int32_t drh = abs((int32_t)filtered_out->rh_x100 - (int32_t)s_prev_rh_x100);
    int32_t dp = abs((int32_t)filtered_out->press_pa_x10 - (int32_t)s_prev_press_pa_x10);

    if ((raw_in->flags & ENV_FLAG_ERROR) ||
        dt >= s_cfg.event_temp_delta_x100 ||
        drh >= (int32_t)s_cfg.event_rh_delta_x100 ||
        dp >= (int32_t)s_cfg.event_press_delta_pa_x10) {
        filtered_out->flags |= ENV_FLAG_EVENT;
    }

    s_prev_temp_x100 = filtered_out->temp_c_x100;
    s_prev_rh_x100 = filtered_out->rh_x100;
    s_prev_press_pa_x10 = filtered_out->press_pa_x10;

    /* 4. Derived quantities */
    float t_c = filtered_out->temp_c_x100 / 100.0f;
    float rh = filtered_out->rh_x100 / 100.0f;
    float p_hpa = filtered_out->press_pa_x10 / 1000.0f;
    float p0_hpa = s_cfg.p0_pa_x10 / 1000.0f;

    if (rh < 0.1f) {
        rh = 0.1f;
    }

    /* Magnus dew point */
    const float mag_a = 17.62f;
    const float mag_b = 243.12f;
    float gamma = logf(rh / 100.0f) + (mag_a * t_c) / (mag_b + t_c);
    derived_out->dew_point_c = (mag_b * gamma) / (mag_a - gamma);

    /* Absolute humidity (g/m^3) */
    derived_out->abs_humidity_gm3 =
        6.112f * expf((17.67f * t_c) / (t_c + 243.5f)) * rh * 2.1674f / (273.15f + t_c);

    /* Estimated altitude (m) */
    if (p_hpa > 0.0f && p0_hpa > 0.0f) {
        derived_out->altitude_m = 44330.0f * (1.0f - powf(p_hpa / p0_hpa, 1.0f / 5.255f));
    } else {
        derived_out->altitude_m = 0.0f;
    }

    /* 5. 3-hour pressure trend */
    s_press_hist[s_press_hist_idx] = filtered_out->press_pa_x10;
    s_press_hist_idx = (uint8_t)((s_press_hist_idx + 1U) % PRESS_HIST_SIZE);
    if (s_press_hist_cnt < PRESS_HIST_SIZE) {
        s_press_hist_cnt++;
        derived_out->trend_3h = PRESS_TREND_UNKNOWN;
    } else {
        uint32_t oldest = s_press_hist[s_press_hist_idx];
        int32_t diff_pa_x10 = (int32_t)filtered_out->press_pa_x10 - (int32_t)oldest;
        if (diff_pa_x10 >= 1500) {        /* >= +1.5 hPa */
            derived_out->trend_3h = PRESS_TREND_RISING_FAST;
        } else if (diff_pa_x10 <= -1500) { /* <= -1.5 hPa */
            derived_out->trend_3h = PRESS_TREND_FALLING_FAST;
        } else {
            derived_out->trend_3h = PRESS_TREND_STEADY;
        }
    }

    return ESP_OK;
}

const char *analysis_trend_str(press_trend_t trend)
{
    switch (trend) {
    case PRESS_TREND_STEADY:       return "STEADY";
    case PRESS_TREND_RISING_FAST:  return "RISING_FAST";
    case PRESS_TREND_FALLING_FAST: return "FALLING_FAST";
    default:                       return "UNKNOWN";
    }
}
