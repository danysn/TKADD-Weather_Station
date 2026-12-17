#include "tkadd_ui.h"
#include "crop_profile.h"

#include <stdio.h>
#include <string.h>
#include "esp_timer.h"
#include "sdkconfig.h"

#define HEADER_TITLE_MAX_CHARS 11  /* 11 * 12px = 132px (x=8..140, cleanly before x=148) */
#define SCROLL_CYCLE_MS        6000ULL
#define SCROLL_REST_MS         2000ULL
#define SCROLL_RUN_MS          4000ULL

typedef enum {
    LV_NONE = 0,
    LV_OK,
    LV_WARN,
    LV_CRIT,
} alert_lv_t;

/* Dark Slate palette matching WebServer (web_ui.h) */
static uint16_t COL_BG;
static uint16_t COL_CARD;
static uint16_t COL_BORDER;
static uint16_t COL_TEXT;
static uint16_t COL_MUTED;
static uint16_t COL_OK;
static uint16_t COL_WARN;
static uint16_t COL_CRIT;
static uint16_t COL_ACCENT;

static bool s_ui_ready = false;
static crop_id_t s_last_crop_id = CROP_COUNT;

/* Cached strings & colors for zero-flicker partial redraw */
typedef struct {
    char text[28];
    uint16_t fg;
} text_cache_t;

static text_cache_t s_c_title;
static text_cache_t s_c_wifi;
static text_cache_t s_c_bat;
static text_cache_t s_c_t;
static text_cache_t s_c_rh;
static text_cache_t s_c_p;
static text_cache_t s_c_trend;
static text_cache_t s_c_dew;
static text_cache_t s_c_dtd;
static text_cache_t s_c_ah;
static text_cache_t s_c_alt;
static text_cache_t s_c_evtxt;
static text_cache_t s_c_ip;
static text_cache_t s_c_meta;

static alert_lv_t s_lv_t = LV_NONE;
static alert_lv_t s_lv_rh = LV_NONE;
static alert_lv_t s_lv_p = LV_NONE;
static alert_lv_t s_lv_dew = LV_NONE;
static alert_lv_t s_lv_ah = LV_NONE;
static alert_lv_t s_lv_ev = LV_NONE;

static void init_palette(void)
{
    COL_BG     = st7789_rgb565(0x0B, 0x12, 0x20);
    COL_CARD   = st7789_rgb565(0x13, 0x1C, 0x2E);
    COL_BORDER = st7789_rgb565(0x24, 0x32, 0x4D);
    COL_TEXT   = st7789_rgb565(0xE2, 0xE8, 0xF0);
    COL_MUTED  = st7789_rgb565(0x94, 0xA3, 0xB8);
    COL_OK     = st7789_rgb565(0x22, 0xC5, 0x5E);
    COL_WARN   = st7789_rgb565(0xEA, 0xB3, 0x08);
    COL_CRIT   = st7789_rgb565(0xEF, 0x44, 0x44);
    COL_ACCENT = st7789_rgb565(0x38, 0xBD, 0xF8);
}

static uint16_t level_color(alert_lv_t lv)
{
    switch (lv) {
        case LV_OK:   return COL_OK;
        case LV_WARN: return COL_WARN;
        case LV_CRIT: return COL_CRIT;
        default:      return COL_BORDER;
    }
}

static const char *level_badge(alert_lv_t lv)
{
    switch (lv) {
        case LV_OK:   return "OK ";
        case LV_WARN: return "WRN";
        case LV_CRIT: return "CRT";
        default:      return "---";
    }
}

static alert_lv_t eval_range(float v, float o1, float o2, float w1, float w2)
{
    if (v >= o1 && v <= o2) {
        return LV_OK;
    }
    if (v >= w1 && v <= w2) {
        return LV_WARN;
    }
    return LV_CRIT;
}

static void draw_card_frame(int x, int y, int w, int h, const char *title)
{
    st7789_fill_rect(x, y, w, h, COL_CARD);
    st7789_draw_rect_border(x, y, w, h, 2, COL_BORDER);
    if (title != NULL && title[0] != '\0') {
        st7789_draw_text(x + 8, y + 6, title, COL_MUTED, COL_CARD, 1);
    }
}

static void update_card_level(int x, int y, int w, int h,
                              alert_lv_t new_lv, alert_lv_t *cache_lv,
                              bool draw_badge)
{
    if (new_lv == *cache_lv) {
        return;
    }
    *cache_lv = new_lv;
    uint16_t col = level_color(new_lv);
    st7789_draw_rect_border(x, y, w, h, 2, col);
    if (draw_badge) {
        st7789_draw_text(x + w - 24, y + 6, level_badge(new_lv), col, COL_CARD, 1);
    }
}

static void draw_if_changed(int x, int y, const char *next, text_cache_t *cache,
                            uint16_t fg, uint16_t bg, uint8_t scale)
{
    if (cache->fg == fg && strcmp(next, cache->text) == 0) {
        return;
    }
    strncpy(cache->text, next, sizeof(cache->text) - 1);
    cache->text[sizeof(cache->text) - 1] = '\0';
    cache->fg = fg;
    st7789_draw_text(x, y, next, fg, bg, scale);
}

/*
 * Format crop title into a fixed HEADER_TITLE_MAX_CHARS window.
 * If strlen(name) > HEADER_TITLE_MAX_CHARS, scrolls smoothly on a 6-second cycle:
 *   - 2 s rest at start (offset 0) for easy reading
 *   - 4 s scroll through the full title + 3-space gap back to start
 */
static void format_header_title(const char *name, char out[HEADER_TITLE_MAX_CHARS + 1])
{
    size_t len = (name != NULL) ? strlen(name) : 0;
    if (len == 0) {
        snprintf(out, HEADER_TITLE_MAX_CHARS + 1, "%-*s", HEADER_TITLE_MAX_CHARS, "TKADD");
        return;
    }

    if (len <= HEADER_TITLE_MAX_CHARS) {
        snprintf(out, HEADER_TITLE_MAX_CHARS + 1, "%-*s", HEADER_TITLE_MAX_CHARS, name);
        return;
    }

    uint64_t now_ms = (uint64_t)(esp_timer_get_time() / 1000ULL);
    uint64_t phase_ms = now_ms % SCROLL_CYCLE_MS;
    size_t cycle_chars = len + 3; /* 3 spaces between repetitions */
    size_t offset = 0;

    if (phase_ms >= SCROLL_REST_MS) {
        uint64_t run_ms = phase_ms - SCROLL_REST_MS;
        offset = (size_t)((run_ms * cycle_chars) / SCROLL_RUN_MS);
        if (offset >= cycle_chars) {
            offset = 0;
        }
    }

    for (size_t i = 0; i < HEADER_TITLE_MAX_CHARS; i++) {
        size_t pos = (offset + i) % cycle_chars;
        out[i] = (pos < len) ? name[pos] : ' ';
    }
    out[HEADER_TITLE_MAX_CHARS] = '\0';
}

static void draw_crop_labels(const crop_profile_t *crop)
{
    char lbl_t[32];
    snprintf(lbl_t, sizeof(lbl_t), "TEMP (%.0f-%.0f`C)    ", crop->t_opt_min, crop->t_opt_max);
    st7789_draw_text(14, 44, lbl_t, COL_MUTED, COL_CARD, 1);

    char lbl_rh[32];
    snprintf(lbl_rh, sizeof(lbl_rh), "HUMID (%.0f-%.0f%%RH)  ", crop->rh_opt_min, crop->rh_opt_max);
    st7789_draw_text(14, 104, lbl_rh, COL_MUTED, COL_CARD, 1);

    char lbl_ah_raw[20];
    snprintf(lbl_ah_raw, sizeof(lbl_ah_raw), "g/m3 (%.0f-%.0f)", crop->ah_opt_min, crop->ah_opt_max);
    char lbl_ah[20];
    snprintf(lbl_ah, sizeof(lbl_ah), "%-15s", lbl_ah_raw);
    st7789_draw_text(129, 249, lbl_ah, COL_MUTED, COL_CARD, 1);
}

esp_err_t tkadd_ui_init(const st7789_config_t *lcd_cfg)
{
    esp_err_t err = st7789_init(lcd_cfg);
    if (err != ESP_OK) {
        return err;
    }

    init_palette();

    /* Reset caches */
    memset(&s_c_title, 0, sizeof(s_c_title));
    memset(&s_c_wifi, 0, sizeof(s_c_wifi));
    memset(&s_c_bat, 0, sizeof(s_c_bat));
    memset(&s_c_t, 0, sizeof(s_c_t));
    memset(&s_c_rh, 0, sizeof(s_c_rh));
    memset(&s_c_p, 0, sizeof(s_c_p));
    memset(&s_c_trend, 0, sizeof(s_c_trend));
    memset(&s_c_dew, 0, sizeof(s_c_dew));
    memset(&s_c_dtd, 0, sizeof(s_c_dtd));
    memset(&s_c_ah, 0, sizeof(s_c_ah));
    memset(&s_c_alt, 0, sizeof(s_c_alt));
    memset(&s_c_evtxt, 0, sizeof(s_c_evtxt));
    memset(&s_c_ip, 0, sizeof(s_c_ip));
    memset(&s_c_meta, 0, sizeof(s_c_meta));
    s_lv_t = s_lv_rh = s_lv_p = s_lv_dew = s_lv_ah = s_lv_ev = LV_NONE;

    const crop_profile_t *crop = crop_profile_get_active();

    /* Clear Portrait 240x320 background */
    st7789_fill_rect(0, 0, ST7789_H_RES, ST7789_V_RES, COL_BG);

    /* Header bar (y=0..31) with active crop name */
    st7789_fill_rect(0, 0, ST7789_H_RES, 32, COL_CARD);
    st7789_fill_rect(0, 32, ST7789_H_RES, 1, COL_BORDER);
    char title_buf[HEADER_TITLE_MAX_CHARS + 1];
    format_header_title(crop->name_lcd, title_buf);
    draw_if_changed(8, 9, title_buf, &s_c_title, COL_ACCENT, COL_CARD, 2);

    /* Card 1: Temperature (dynamic crop range label) */
    draw_card_frame(6, 38, 228, 54, NULL);

    /* Card 2: Humidity (dynamic crop range label) */
    draw_card_frame(6, 98, 228, 54, NULL);

    /* Card 3: Pressure + 3h Trend (full width) */
    draw_card_frame(6, 158, 228, 48, "PRESSURE & 3H TREND");

    /* Row 4: Dew Point (left) + Absolute Humidity (right) */
    draw_card_frame(6, 212, 111, 50, "DEW PT");
    draw_card_frame(123, 212, 111, 50, "ABS HUM");
    draw_crop_labels(crop);
    s_last_crop_id = crop->id;

    /* Row 5: Altitude + Event status strip */
    draw_card_frame(6, 268, 228, 23, NULL);

    /* Footer bar (y=296..319) */
    st7789_fill_rect(0, 295, ST7789_H_RES, 1, COL_BORDER);
    st7789_fill_rect(0, 296, ST7789_H_RES, 24, COL_CARD);

    /* Initial placeholders */
    st7789_draw_text(16, 62, " --.- `C", COL_MUTED, COL_CARD, 3);
    st7789_draw_text(16, 122, " --.- %RH", COL_MUTED, COL_CARD, 3);
    st7789_draw_text(14, 180, "----.- hPa", COL_MUTED, COL_CARD, 2);
    st7789_draw_text(12, 230, " --.-`C", COL_MUTED, COL_CARD, 2);
    st7789_draw_text(129, 230, " --.-  ", COL_MUTED, COL_CARD, 2);

    s_ui_ready = true;
    return ESP_OK;
}

esp_err_t tkadd_ui_update(const env_sample_t *filt,
                          const analysis_derived_t *derived,
                          const battery_status_t *bat,
                          const char *ip_str,
                          int8_t rssi_dbm,
                          float chip_temp_c)
{
    if (!s_ui_ready || filt == NULL || derived == NULL) {
        return ESP_ERR_INVALID_STATE;
    }

    const crop_profile_t *crop = crop_profile_get_active();
    if (crop->id != s_last_crop_id) {
        draw_crop_labels(crop);
        s_lv_t = s_lv_rh = s_lv_p = s_lv_dew = s_lv_ah = LV_NONE;
        s_last_crop_id = crop->id;
    }

    float t_c = filt->temp_c_x100 / 100.0f;
    float rh  = filt->rh_x100 / 100.0f;
    float p_hpa = filt->press_pa_x10 / 1000.0f;
    float td_c = derived->dew_point_c;
    float dt_dew = t_c - td_c;
    float ah = derived->abs_humidity_gm3;
    float alt = derived->altitude_m;

    /* 0. Header left: Crop title (auto-scrolls 6s cycle if longer than 11 chars) */
    char title_buf[HEADER_TITLE_MAX_CHARS + 1];
    format_header_title(crop->name_lcd, title_buf);
    draw_if_changed(8, 9, title_buf, &s_c_title, COL_ACCENT, COL_CARD, 2);

    /* 1. Header right line 1: Li-Po Battery */
    char bat_buf[20];
    uint16_t bat_col = COL_OK;
    if (bat != NULL && bat->valid) {
        snprintf(bat_buf, sizeof(bat_buf), "BAT:%3u%% %.2fV",
                 (unsigned)bat->soc_pct, bat->vbat_mv / 1000.0f);
        bat_col = bat->is_low ? COL_CRIT : (bat->is_warn ? COL_WARN : COL_OK);
    } else {
        snprintf(bat_buf, sizeof(bat_buf), "BAT: USB / N/A");
        bat_col = COL_MUTED;
    }
    draw_if_changed(148, 5, bat_buf, &s_c_bat, bat_col, COL_CARD, 1);

    /* 2. Header right line 2: Wi-Fi RSSI */
    char wifi_buf[20];
    uint16_t wifi_col = COL_OK;
    if (rssi_dbm == -127) {
        snprintf(wifi_buf, sizeof(wifi_buf), "WiFi: OFFLINE ");
        wifi_col = COL_CRIT;
    } else {
        snprintf(wifi_buf, sizeof(wifi_buf), "WiFi: %4d dBm", (int)rssi_dbm);
        wifi_col = (rssi_dbm < -80) ? COL_CRIT : (rssi_dbm < -70) ? COL_WARN : COL_OK;
    }
    draw_if_changed(148, 19, wifi_buf, &s_c_wifi, wifi_col, COL_CARD, 1);

    /* 3. Card 1: Temperature (thresholds from active crop profile) */
    alert_lv_t lv_t = eval_range(t_c, crop->t_opt_min, crop->t_opt_max,
                                 crop->t_warn_min, crop->t_warn_max);
    update_card_level(6, 38, 228, 54, lv_t, &s_lv_t, true);
    char t_buf[16];
    snprintf(t_buf, sizeof(t_buf), "%5.1f `C", t_c);
    draw_if_changed(16, 62, t_buf, &s_c_t, COL_TEXT, COL_CARD, 3);

    /* 4. Card 2: Humidity (thresholds from active crop profile) */
    alert_lv_t lv_rh = eval_range(rh, crop->rh_opt_min, crop->rh_opt_max,
                                  crop->rh_warn_min, crop->rh_warn_max);
    update_card_level(6, 98, 228, 54, lv_rh, &s_lv_rh, true);
    char rh_buf[16];
    snprintf(rh_buf, sizeof(rh_buf), "%5.1f %%RH", rh);
    draw_if_changed(16, 122, rh_buf, &s_c_rh, COL_TEXT, COL_CARD, 3);

    /* 5. Card 3: Pressure & 3h Trend */
    alert_lv_t lv_p = eval_range(p_hpa, crop->p_opt_min, crop->p_opt_max,
                                 crop->p_warn_min, crop->p_warn_max);
    update_card_level(6, 158, 228, 48, lv_p, &s_lv_p, true);
    char p_buf[16];
    snprintf(p_buf, sizeof(p_buf), "%6.1f hPa", p_hpa);
    draw_if_changed(14, 180, p_buf, &s_c_p, COL_TEXT, COL_CARD, 2);

    char tr_buf[16];
    snprintf(tr_buf, sizeof(tr_buf), "TR:%-9s", analysis_trend_str(derived->trend_3h));
    draw_if_changed(146, 184, tr_buf, &s_c_trend, COL_MUTED, COL_CARD, 1);

    /* 6. Card 4: Dew Point (thresholds from active crop profile) */
    alert_lv_t lv_dew = (dt_dew >= crop->dew_ok_dt)   ? LV_OK
                      : (dt_dew >= crop->dew_warn_dt) ? LV_WARN
                                                      : LV_CRIT;
    update_card_level(6, 212, 111, 50, lv_dew, &s_lv_dew, true);
    char dew_buf[12];
    snprintf(dew_buf, sizeof(dew_buf), "%5.1f`C", td_c);
    draw_if_changed(12, 230, dew_buf, &s_c_dew, COL_TEXT, COL_CARD, 2);

    char dtd_buf[18];
    snprintf(dtd_buf, sizeof(dtd_buf), "dT:%4.1f`C %-3s",
             dt_dew, (lv_dew == LV_OK) ? "OK " : (lv_dew == LV_WARN) ? "WRN" : "DEW");
    draw_if_changed(12, 249, dtd_buf, &s_c_dtd, level_color(lv_dew), COL_CARD, 1);

    /* 7. Card 5: Absolute Humidity (thresholds from active crop profile) */
    alert_lv_t lv_ah = eval_range(ah, crop->ah_opt_min, crop->ah_opt_max,
                                  crop->ah_warn_min, crop->ah_warn_max);
    update_card_level(123, 212, 111, 50, lv_ah, &s_lv_ah, true);
    char ah_buf[12];
    snprintf(ah_buf, sizeof(ah_buf), "%5.1f  ", ah);
    draw_if_changed(129, 230, ah_buf, &s_c_ah, COL_TEXT, COL_CARD, 2);

    /* 8. Card 6: Altitude + Event / Error status strip */
    bool has_err = (filt->flags & ENV_FLAG_ERROR) != 0;
    bool has_ev  = (filt->flags & ENV_FLAG_EVENT) != 0;
    alert_lv_t lv_ev = has_err ? LV_CRIT : (has_ev ? LV_WARN : LV_OK);
    update_card_level(6, 268, 228, 23, lv_ev, &s_lv_ev, false);

    char alt_buf[18];
    snprintf(alt_buf, sizeof(alt_buf), "ALT:%6.1f m", alt);
    draw_if_changed(14, 276, alt_buf, &s_c_alt, COL_TEXT, COL_CARD, 1);

    char ev_buf[20];
    snprintf(ev_buf, sizeof(ev_buf), "STATUS: %-9s",
             has_err ? "I2C ERR!" : (has_ev ? "EVENT!" : "NORMAL"));
    draw_if_changed(114, 276, ev_buf, &s_c_evtxt, level_color(lv_ev), COL_CARD, 1);

    /* 9. Footer: IP address & Sequence + Die temperature */
    char ip_buf[22];
    if (ip_str != NULL && strcmp(ip_str, "0.0.0.0") != 0) {
        snprintf(ip_buf, sizeof(ip_buf), "IP:%-15s", ip_str);
    } else {
        snprintf(ip_buf, sizeof(ip_buf), "IP:Connecting...  ");
    }
    draw_if_changed(6, 304, ip_buf, &s_c_ip, COL_TEXT, COL_CARD, 1);

    char meta_buf[24];
    snprintf(meta_buf, sizeof(meta_buf), "#%-5u Die:%4.1f`C", (unsigned)filt->seq, chip_temp_c);
    uint16_t die_col = (chip_temp_c > 65.0f) ? COL_CRIT : COL_MUTED;
    draw_if_changed(126, 304, meta_buf, &s_c_meta, die_col, COL_CARD, 1);

    return ESP_OK;
}

esp_err_t tkadd_ui_deinit(void)
{
    s_ui_ready = false;
    return st7789_deinit();
}
