#ifndef ST7789_H
#define ST7789_H

#include <stdint.h>
#include <stdbool.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

#define ST7789_H_RES 240
#define ST7789_V_RES 320

typedef struct {
    int cs_gpio;
    int dc_gpio;
    int rst_gpio;
    int mosi_gpio;
    int clk_gpio;
    int spi_clock_hz;
} st7789_config_t;

/**
 * @brief Convert 8-bit R,G,B to byte-swapped RGB565 (big-endian for SPI ST7789).
 */
static inline uint16_t st7789_rgb565(uint8_t r, uint8_t g, uint8_t b)
{
    uint16_t c = (uint16_t)(((uint16_t)(r & 0xF8) << 8) |
                            ((uint16_t)(g & 0xFC) << 3) |
                            ((uint16_t)b >> 3));
    return (uint16_t)((c >> 8) | (c << 8));
}

/**
 * @brief Detect an attached ST7789 module via the CS divider (100k pull-up on the
 *        main board, 10k pull-down to GND on the display module).
 *        MUST be called BEFORE st7789_init(). Configures the pin as plain INPUT with
 *        internal pull-up/pull-down DISABLED, settles 5 ms, then samples 8x (2 ms apart).
 * @return true only if all samples are LOW (display present -> DEMO);
 *         false if HIGH, unstable/mixed, or detect_gpio < 0 / invalid (-> LOGGER).
 */
bool st7789_display_detect(int detect_gpio);

/**
 * @brief Lightweight presence check safe to call while st7789_init() is active in DEMO mode.
 *        If detect_gpio shares the SPI CS pin, briefly switches it to Hi-Z input (~3.5 ms)
 *        when the SPI bus is idle, samples 4x, then restores the SPI CS output signal.
 * @return true if any sample is LOW (display still attached or bouncing);
 *         false only if all 4 samples are HIGH (display clearly detached).
 */
bool st7789_probe_present_idle(int detect_gpio);

esp_err_t st7789_init(const st7789_config_t *cfg);
esp_err_t st7789_deinit(void);

esp_err_t st7789_fill_rect(int x, int y, int w, int h, uint16_t color_be);
esp_err_t st7789_draw_rect_border(int x, int y, int w, int h, int thickness, uint16_t color_be);

/**
 * @brief Render an ASCII string using 5x7 font at integer scale (1..3) directly into
 *        a DMA line buffer and flush in one transfer (zero flicker).
 *        Supports '^' as degree symbol (small 2x2 ring) if needed via custom handling,
 *        or standard ASCII 0x20..0x7E.
 */
esp_err_t st7789_draw_text(int x, int y, const char *text,
                           uint16_t fg_be, uint16_t bg_be, uint8_t scale);

#ifdef __cplusplus
}
#endif

#endif /* ST7789_H */
