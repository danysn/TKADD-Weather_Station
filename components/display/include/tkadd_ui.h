#ifndef TKADD_UI_H
#define TKADD_UI_H

#include <stdint.h>
#include "esp_err.h"
#include "st7789.h"
#include "sensor_types.h"
#include "analysis.h"
#include "battery.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Initialize ST7789VW panel and draw static Dark Slate dashboard frame.
 */
esp_err_t tkadd_ui_init(const st7789_config_t *lcd_cfg);

/**
 * @brief Update dashboard values with zero-flicker partial redraws.
 */
esp_err_t tkadd_ui_update(const env_sample_t *filt,
                          const analysis_derived_t *derived,
                          const battery_status_t *bat,
                          const char *ip_str,
                          int8_t rssi_dbm,
                          float chip_temp_c);

/**
 * @brief Deinitialize LCD panel & free DMA buffer.
 */
esp_err_t tkadd_ui_deinit(void);

#ifdef __cplusplus
}
#endif

#endif /* TKADD_UI_H */
