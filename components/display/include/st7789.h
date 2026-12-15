#ifndef ST7789_H
#define ST7789_H

#include <stdint.h>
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
