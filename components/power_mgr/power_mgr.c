#include "power_mgr.h"
#include <stdio.h>
#include "sdkconfig.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_attr.h"
#include "esp_log.h"
#include "esp_timer.h"

static const char *TAG = "power_mgr";

RTC_DATA_ATTR static uint16_t s_rtc_seq = 0;
RTC_DATA_ATTR static uint32_t s_rtc_wake_count = 0;
RTC_DATA_ATTR static uint32_t s_rtc_elapsed_s = 0;

static esp_sleep_wakeup_cause_t s_wakeup_cause = ESP_SLEEP_WAKEUP_UNDEFINED;

void power_mgr_init(void)
{
    s_wakeup_cause = esp_sleep_get_wakeup_cause();
    s_rtc_wake_count++;
    ESP_LOGI(TAG, "PowerMgr init | wake_count=%lu | wakeup_cause=%s (%d) | rtc_seq=%u",
             (unsigned long)s_rtc_wake_count,
             power_mgr_wakeup_cause_str(s_wakeup_cause),
             (int)s_wakeup_cause,
             s_rtc_seq);
}

uint16_t power_mgr_next_seq(void)
{
    return ++s_rtc_seq;
}

uint32_t power_mgr_get_wake_count(void)
{
    return s_rtc_wake_count;
}

uint32_t power_mgr_get_elapsed_s(void)
{
    return s_rtc_elapsed_s + (uint32_t)(esp_timer_get_time() / 1000000ULL);
}

const char *power_mgr_wakeup_cause_str(esp_sleep_wakeup_cause_t cause)
{
    switch (cause) {
        case ESP_SLEEP_WAKEUP_UNDEFINED: return "COLD_BOOT";
        case ESP_SLEEP_WAKEUP_TIMER:     return "TIMER";
        case ESP_SLEEP_WAKEUP_GPIO:      return "GPIO";
        case ESP_SLEEP_WAKEUP_UART:      return "UART";
        default:                         return "OTHER";
    }
}

void power_mgr_log_profile(const power_profile_t *prof)
{
    if (prof == NULL) {
        return;
    }
    ESP_LOGI(TAG,
             "ACTIVE PROFILE | wake=#%lu (%s) | boot=%lums sensor=%lums analysis=%lums radio=%lums | TOTAL=%lums",
             (unsigned long)prof->wake_count,
             power_mgr_wakeup_cause_str(prof->wakeup_cause),
             (unsigned long)prof->boot_ms,
             (unsigned long)prof->sensor_ms,
             (unsigned long)prof->analysis_ms,
             (unsigned long)prof->radio_ms,
             (unsigned long)prof->total_ms);
}

void power_mgr_enter_deep_sleep(uint32_t sleep_seconds)
{
    if (sleep_seconds == 0) {
        sleep_seconds = 1;
    }
    uint32_t active_s = (uint32_t)(esp_timer_get_time() / 1000000ULL);
    s_rtc_elapsed_s += active_s + sleep_seconds;

    ESP_LOGI(TAG, "Entering deep sleep for %lu s...", (unsigned long)sleep_seconds);
    fflush(stdout);
    if (CONFIG_TKADD_LOGGER_USB_DEBUG_DELAY_MS > 0) {
        vTaskDelay(pdMS_TO_TICKS(50));
    }

    esp_sleep_enable_timer_wakeup((uint64_t)sleep_seconds * 1000000ULL);
    esp_deep_sleep_start();
}
