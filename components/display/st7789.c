#include "st7789.h"
#include "font5x7.h"

#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "driver/spi_master.h"
#include "esp_heap_caps.h"
#include "esp_lcd_panel_dev.h"
#include "esp_lcd_panel_io.h"
#include "esp_lcd_panel_ops.h"
#include "esp_lcd_panel_st7789.h"
#include "driver/gpio.h"
#include "esp_private/gpio.h"
#include "soc/spi_periph.h"
#include "esp_log.h"
#include "esp_rom_sys.h"

static const char *TAG = "st7789";

#define DETECT_SETTLE_US   5000  /* RC settle after reconfiguring pin as input */
#define DETECT_SAMPLE_GAP_US 2000
#define DETECT_SAMPLES     8

bool st7789_display_detect(int detect_gpio)
{
    if (detect_gpio < 0 || !GPIO_IS_VALID_GPIO(detect_gpio)) {
        ESP_LOGW(TAG, "display_detect: invalid GPIO %d -> treated as NO display", detect_gpio);
        return false;
    }

    /* Release any deep-sleep GPIO hold left over from ESP_SLEEP_WAKEUP_GPIO */
    (void)gpio_hold_dis((gpio_num_t)detect_gpio);

    /* Plain high-Z input. Internal pull-up (~45k) would be in parallel with the
     * external 100k pull-up and lift the 'display present' level to ~0.8 V. */
    gpio_config_t io = {
        .pin_bit_mask = 1ULL << detect_gpio,
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    if (gpio_config(&io) != ESP_OK) {
        ESP_LOGW(TAG, "display_detect: gpio_config(%d) failed -> NO display", detect_gpio);
        return false;
    }

    esp_rom_delay_us(DETECT_SETTLE_US);

    int low = 0;
    for (int i = 0; i < DETECT_SAMPLES; i++) {
        if (gpio_get_level((gpio_num_t)detect_gpio) == 0) {
            low++;
        }
        if (i + 1 < DETECT_SAMPLES) {
            esp_rom_delay_us(DETECT_SAMPLE_GAP_US);
        }
    }

    /* Only a fully stable LOW means display attached (CS pulled to ~0.3 V). */
    bool present = (low == DETECT_SAMPLES);
    if (low != 0 && low != DETECT_SAMPLES) {
        ESP_LOGW(TAG, "display_detect: unstable level on GPIO%d (%d/%d LOW) -> NO display",
                 detect_gpio, low, DETECT_SAMPLES);
    }
    ESP_LOGI(TAG, "display_detect: GPIO%d LOW samples=%d/%d -> %s",
             detect_gpio, low, DETECT_SAMPLES, present ? "DISPLAY PRESENT" : "no display");
    return present;
}

#define LCD_HOST SPI2_HOST
/* 240 x 24 pixels x 2B = 11,520 B (covers full-width scale=3 text line in 1 DMA transfer) */
#define DMA_BUF_LINES 24
#define DMA_BUF_PIXELS (ST7789_H_RES * DMA_BUF_LINES)

static esp_lcd_panel_io_handle_t s_io_handle = NULL;
static esp_lcd_panel_handle_t s_panel_handle = NULL;
static uint16_t *s_dma_buf = NULL;
static SemaphoreHandle_t s_trans_done_sem = NULL;
static bool s_bus_initialized = false;
static int s_cs_gpio = -1;

static void restore_spi_cs_pin(int cs_gpio)
{
    if (cs_gpio < 0 || !GPIO_IS_VALID_OUTPUT_GPIO(cs_gpio)) {
        return;
    }
    if (cs_gpio == spi_periph_signal[LCD_HOST].spics0_iomux_pin) {
        gpio_iomux_output((gpio_num_t)cs_gpio, spi_periph_signal[LCD_HOST].func);
    } else {
        gpio_matrix_output((gpio_num_t)cs_gpio, spi_periph_signal[LCD_HOST].spics_out[0], false, false);
        gpio_func_sel((gpio_num_t)cs_gpio, PIN_FUNC_GPIO);
    }
}

bool st7789_probe_present_idle(int detect_gpio)
{
    if (detect_gpio < 0 || !GPIO_IS_VALID_GPIO(detect_gpio)) {
        return false;
    }
    bool restore_cs = s_bus_initialized && (detect_gpio == s_cs_gpio);

    gpio_config_t io = {
        .pin_bit_mask = 1ULL << detect_gpio,
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    if (gpio_config(&io) != ESP_OK) {
        if (restore_cs) {
            restore_spi_cs_pin(s_cs_gpio);
        }
        return true;
    }

    /* Fast Hi-Z settle while SPI CLK is idle; 4x500us probes complete in ~3 ms */
    esp_rom_delay_us(1500);
    int low = 0;
    for (int i = 0; i < 4; i++) {
        if (gpio_get_level((gpio_num_t)detect_gpio) == 0) {
            low++;
        }
        if (i + 1 < 4) {
            esp_rom_delay_us(500);
        }
    }

    if (restore_cs) {
        restore_spi_cs_pin(s_cs_gpio);
    }
    return (low > 0);
}

static bool IRAM_ATTR on_color_trans_done(esp_lcd_panel_io_handle_t panel_io,
                                          esp_lcd_panel_io_event_data_t *edata,
                                          void *user_ctx)
{
    (void)panel_io;
    (void)edata;
    (void)user_ctx;
    BaseType_t hp_task_woken = pdFALSE;
    if (s_trans_done_sem != NULL) {
        xSemaphoreGiveFromISR(s_trans_done_sem, &hp_task_woken);
    }
    return hp_task_woken == pdTRUE;
}

static esp_err_t flush_bitmap_sync(int x1, int y1, int x2, int y2, const void *color_data)
{
    esp_err_t err = esp_lcd_panel_draw_bitmap(s_panel_handle, x1, y1, x2, y2, color_data);
    if (err != ESP_OK) {
        return err;
    }
    /* Wait until SPI DMA finishes reading s_dma_buf before CPU modifies it again */
    if (xSemaphoreTake(s_trans_done_sem, pdMS_TO_TICKS(1000)) != pdTRUE) {
        ESP_LOGE(TAG, "Timeout waiting for LCD SPI DMA completion");
        return ESP_ERR_TIMEOUT;
    }
    return ESP_OK;
}

esp_err_t st7789_init(const st7789_config_t *cfg)
{
    if (cfg == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    if (s_panel_handle != NULL) {
        return ESP_OK;
    }

    int pclk_hz = (cfg->spi_clock_hz > 0) ? cfg->spi_clock_hz : (20 * 1000 * 1000);

    ESP_LOGI(TAG, "Initializing ST7789VW Portrait %dx%d (CS=%d DC=%d RST=%d MOSI=%d CLK=%d @ %d MHz)",
             ST7789_H_RES, ST7789_V_RES,
             cfg->cs_gpio, cfg->dc_gpio, cfg->rst_gpio,
             cfg->mosi_gpio, cfg->clk_gpio, pclk_hz / 1000000);

    s_trans_done_sem = xSemaphoreCreateBinary();
    if (s_trans_done_sem == NULL) {
        return ESP_ERR_NO_MEM;
    }

    s_dma_buf = heap_caps_malloc(DMA_BUF_PIXELS * sizeof(uint16_t), MALLOC_CAP_DMA);
    if (s_dma_buf == NULL) {
        ESP_LOGE(TAG, "Failed to allocate DMA draw buffer (%u bytes)",
                 (unsigned)(DMA_BUF_PIXELS * sizeof(uint16_t)));
        st7789_deinit();
        return ESP_ERR_NO_MEM;
    }

    spi_bus_config_t buscfg = {
        .sclk_io_num = cfg->clk_gpio,
        .mosi_io_num = cfg->mosi_gpio,
        .miso_io_num = -1,
        .quadwp_io_num = -1,
        .quadhd_io_num = -1,
        .max_transfer_sz = DMA_BUF_PIXELS * sizeof(uint16_t),
    };
    esp_err_t err = spi_bus_initialize(LCD_HOST, &buscfg, SPI_DMA_CH_AUTO);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "spi_bus_initialize failed: %s", esp_err_to_name(err));
        goto fail;
    }
    s_bus_initialized = true;
    s_cs_gpio = cfg->cs_gpio;

    esp_lcd_panel_io_spi_config_t io_config = {
        .cs_gpio_num = cfg->cs_gpio,
        .dc_gpio_num = cfg->dc_gpio,
        .spi_mode = 0,
        .pclk_hz = (unsigned int)pclk_hz,
        .trans_queue_depth = 4,
        .on_color_trans_done = on_color_trans_done,
        .user_ctx = NULL,
        .lcd_cmd_bits = 8,
        .lcd_param_bits = 8,
    };
    err = esp_lcd_new_panel_io_spi((esp_lcd_spi_bus_handle_t)LCD_HOST, &io_config, &s_io_handle);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "esp_lcd_new_panel_io_spi failed: %s", esp_err_to_name(err));
        goto fail;
    }

    esp_lcd_panel_dev_config_t panel_config = {
        .reset_gpio_num = cfg->rst_gpio,
        .rgb_ele_order = LCD_RGB_ELEMENT_ORDER_RGB,
        .bits_per_pixel = 16,
    };
    err = esp_lcd_new_panel_st7789(s_io_handle, &panel_config, &s_panel_handle);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "esp_lcd_new_panel_st7789 failed: %s", esp_err_to_name(err));
        goto fail;
    }

    /* Native Portrait QVGA (240x320): X left->right, Y top (header pins) -> bottom (FPC) */
    ESP_ERROR_CHECK(esp_lcd_panel_reset(s_panel_handle));
    ESP_ERROR_CHECK(esp_lcd_panel_init(s_panel_handle));
    ESP_ERROR_CHECK(esp_lcd_panel_invert_color(s_panel_handle, true));
    ESP_ERROR_CHECK(esp_lcd_panel_swap_xy(s_panel_handle, false));
    ESP_ERROR_CHECK(esp_lcd_panel_mirror(s_panel_handle, false, false));
    ESP_ERROR_CHECK(esp_lcd_panel_set_gap(s_panel_handle, 0, 0));
    ESP_ERROR_CHECK(esp_lcd_panel_disp_on_off(s_panel_handle, true));

    ESP_LOGI(TAG, "ST7789VW ready (%dx%d portrait, DMA-synced)", ST7789_H_RES, ST7789_V_RES);
    return ESP_OK;

fail:
    st7789_deinit();
    return err;
}

esp_err_t st7789_deinit(void)
{
    if (s_panel_handle != NULL) {
        esp_lcd_panel_disp_on_off(s_panel_handle, false);
        esp_lcd_panel_del(s_panel_handle);
        s_panel_handle = NULL;
    }
    if (s_io_handle != NULL) {
        esp_lcd_panel_io_del(s_io_handle);
        s_io_handle = NULL;
    }
    if (s_bus_initialized) {
        spi_bus_free(LCD_HOST);
        s_bus_initialized = false;
    }
    s_cs_gpio = -1;
    if (s_dma_buf != NULL) {
        heap_caps_free(s_dma_buf);
        s_dma_buf = NULL;
    }
    if (s_trans_done_sem != NULL) {
        vSemaphoreDelete(s_trans_done_sem);
        s_trans_done_sem = NULL;
    }
    return ESP_OK;
}

esp_err_t st7789_fill_rect(int x, int y, int w, int h, uint16_t color_be)
{
    if (s_panel_handle == NULL || s_dma_buf == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    if (w <= 0 || h <= 0) {
        return ESP_OK;
    }
    if (x < 0) { w += x; x = 0; }
    if (y < 0) { h += y; y = 0; }
    if (x + w > ST7789_H_RES) { w = ST7789_H_RES - x; }
    if (y + h > ST7789_V_RES) { h = ST7789_V_RES - y; }
    if (w <= 0 || h <= 0) {
        return ESP_OK;
    }

    int max_rows = DMA_BUF_PIXELS / w;
    if (max_rows < 1) {
        max_rows = 1;
    }

    int fill_rows = (h < max_rows) ? h : max_rows;
    int total_px = w * fill_rows;
    for (int i = 0; i < total_px; i++) {
        s_dma_buf[i] = color_be;
    }

    int cy = y;
    int rem = h;
    while (rem > 0) {
        int chunk_h = (rem < fill_rows) ? rem : fill_rows;
        esp_err_t err = flush_bitmap_sync(x, cy, x + w, cy + chunk_h, s_dma_buf);
        if (err != ESP_OK) {
            return err;
        }
        cy += chunk_h;
        rem -= chunk_h;
    }
    return ESP_OK;
}

esp_err_t st7789_draw_rect_border(int x, int y, int w, int h, int thickness, uint16_t color_be)
{
    if (thickness <= 0 || w <= 0 || h <= 0) {
        return ESP_OK;
    }
    st7789_fill_rect(x, y, w, thickness, color_be);
    st7789_fill_rect(x, y + h - thickness, w, thickness, color_be);
    st7789_fill_rect(x, y, thickness, h, color_be);
    st7789_fill_rect(x + w - thickness, y, thickness, h, color_be);
    return ESP_OK;
}

esp_err_t st7789_draw_text(int x, int y, const char *text,
                           uint16_t fg_be, uint16_t bg_be, uint8_t scale)
{
    if (s_panel_handle == NULL || s_dma_buf == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    if (text == NULL || text[0] == '\0') {
        return ESP_OK;
    }
    if (scale < 1) {
        scale = 1;
    }
    if (scale > 3) {
        scale = 3;
    }

    int char_w = 6 * scale; /* 5 px glyph + 1 px spacing */
    int char_h = 7 * scale;
    if (y < 0 || y + char_h > ST7789_V_RES) {
        return ESP_OK;
    }

    size_t len = strlen(text);
    int max_chars = (ST7789_H_RES - x) / char_w;
    if (max_chars <= 0) {
        return ESP_OK;
    }
    if ((int)len > max_chars) {
        len = (size_t)max_chars;
    }

    int total_w = (int)len * char_w;
    if (total_w * char_h > DMA_BUF_PIXELS) {
        return ESP_ERR_INVALID_SIZE;
    }

    /* Fill line buffer with background first */
    int total_px = total_w * char_h;
    for (int i = 0; i < total_px; i++) {
        s_dma_buf[i] = bg_be;
    }

    /* Rasterize each 5x7 glyph scaled into s_dma_buf */
    for (size_t ci = 0; ci < len; ci++) {
        unsigned char ch = (unsigned char)text[ci];
        int base_x = (int)ci * char_w;

        /* Special shorthand: '`' draws a clean degree symbol (o) */
        if (ch == '`') {
            static const uint8_t deg_glyph[5] = {0x00, 0x06, 0x09, 0x06, 0x00};
            for (int col = 0; col < 5; col++) {
                uint8_t bits = deg_glyph[col];
                for (int row = 0; row < 7; row++) {
                    if (bits & (1U << row)) {
                        for (int sy = 0; sy < scale; sy++) {
                            int py = row * scale + sy;
                            uint16_t *dst = &s_dma_buf[py * total_w + base_x + col * scale];
                            for (int sx = 0; sx < scale; sx++) {
                                dst[sx] = fg_be;
                            }
                        }
                    }
                }
            }
            continue;
        }

        if (ch < 0x20 || ch > 0x7E) {
            ch = '?';
        }
        const uint8_t *glyph = FONT5X7[ch - 0x20];
        for (int col = 0; col < 5; col++) {
            uint8_t bits = glyph[col];
            for (int row = 0; row < 7; row++) {
                if (bits & (1U << row)) {
                    for (int sy = 0; sy < scale; sy++) {
                        int py = row * scale + sy;
                        uint16_t *dst = &s_dma_buf[py * total_w + base_x + col * scale];
                        for (int sx = 0; sx < scale; sx++) {
                            dst[sx] = fg_be;
                        }
                    }
                }
            }
        }
    }

    return flush_bitmap_sync(x, y, x + total_w, y + char_h, s_dma_buf);
}
