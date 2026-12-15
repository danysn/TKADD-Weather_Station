#ifndef BATTERY_H
#define BATTERY_H

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    uint16_t vbat_mv; /**< Estimated Li-Po battery voltage in mV */
    uint8_t  soc_pct; /**< Estimated state-of-charge (0..100 %, mapped across 3400..3900 mV) */
    bool     is_warn; /**< True if valid battery is at/below yellow warning threshold (3500 mV) */
    bool     is_low;  /**< True if valid battery is at/below red alarm threshold (3400 mV) */
    bool     valid;   /**< True if voltage is within plausible Li-Po range (>= 2500 mV) */
} battery_status_t;

/**
 * @brief Initialize ADC oneshot & calibration for Li-Po voltage divider monitoring.
 *
 * @param gpio_num GPIO connected to voltage divider midpoint (e.g. GPIO2 / D0 on XIAO ESP32-C3).
 * @param div_num  Voltage divider numerator (e.g. 202 for calibrated 211.3k/208.8k divider).
 * @param div_den  Voltage divider denominator (e.g. 100 for calibrated 211.3k/208.8k divider).
 * @param warn_mv  Yellow warning threshold in mV (e.g. 3500).
 * @param low_mv   Red alarm / low-battery cutoff threshold in mV (e.g. 3400).
 */
esp_err_t battery_init(int gpio_num, uint32_t div_num, uint32_t div_den,
                       uint16_t warn_mv, uint16_t low_mv);

/**
 * @brief Sample averaged battery voltage and compute Li-Po SoC & low-battery flag.
 */
esp_err_t battery_read(battery_status_t *out);

/**
 * @brief Release ADC handles cleanly before entering deep sleep.
 */
esp_err_t battery_deinit(void);

#ifdef __cplusplus
}
#endif

#endif /* BATTERY_H */
