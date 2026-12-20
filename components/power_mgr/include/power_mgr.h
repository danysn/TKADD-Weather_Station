#ifndef POWER_MGR_H
#define POWER_MGR_H

#include <stdint.h>
#include "esp_sleep.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    uint32_t boot_ms;     /**< Time from boot to start of sensor phase */
    uint32_t sensor_ms;   /**< Sensor measurement + battery ADC duration */
    uint32_t analysis_ms; /**< Signal processing & derived quantities duration */
    uint32_t radio_ms;    /**< BLE init + advertising + deinit duration */
    uint32_t total_ms;    /**< Total active time before deep sleep */
    uint32_t wake_count;  /**< Cumulative wake counter retained in RTC memory */
    esp_sleep_wakeup_cause_t wakeup_cause;
} power_profile_t;

/**
 * @brief Initialize power manager at boot, increment RTC wake counter, and record wakeup cause.
 */
void power_mgr_init(void);

/**
 * @brief Increment and return the persistent sample sequence counter (retained across deep sleep).
 */
uint16_t power_mgr_next_seq(void);

/**
 * @brief Get cumulative wake count retained in RTC memory.
 */
uint32_t power_mgr_get_wake_count(void);

/**
 * @brief Get persistent relative elapsed time in seconds across deep sleep cycles.
 */
uint32_t power_mgr_get_elapsed_s(void);

/**
 * @brief Get human-readable wakeup cause string.
 */
const char *power_mgr_wakeup_cause_str(esp_sleep_wakeup_cause_t cause);

/**
 * @brief Log wake phase timing breakdown (for Phase 6 energy estimation).
 */
void power_mgr_log_profile(const power_profile_t *prof);

/**
 * @brief Enable deep-sleep wakeup when gpio_num is pulled LOW (e.g. LCD attached on GPIO5).
 *        No-op if gpio_num < 0 or not a deep-sleep wakeable pin on this target.
 */
void power_mgr_enable_display_wakeup(int gpio_num);

/**
 * @brief Configure timer wakeup and enter deep sleep for sleep_seconds.
 *        Does not return.
 */
void power_mgr_enter_deep_sleep(uint32_t sleep_seconds);

#ifdef __cplusplus
}
#endif

#endif /* POWER_MGR_H */
