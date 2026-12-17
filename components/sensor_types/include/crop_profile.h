#ifndef CROP_PROFILE_H
#define CROP_PROFILE_H

#include <stdbool.h>
#include <stddef.h>
#include "sdkconfig.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    CROP_MELON = 0,      /**< Dua luoi: high compatibility with Saigon tropical climate (default) */
    CROP_STRAWBERRY = 1, /**< Dau tay: weak compatibility, cool temperate crop */
    CROP_VANILLA = 2,    /**< Vani: poor ambient compatibility, ultra-high humidity 85-95% */
    CROP_COUNT
} crop_id_t;

typedef struct {
    crop_id_t   id;
    const char *key;       /**< Stable machine key ("melon", "strawberry", "vanilla") */
    const char *name_vi;   /**< UTF-8 Vietnamese name for WebServer */
    const char *compat_vi; /**< Compatibility note for WebServer */
    const char *name_lcd;  /**< ASCII uppercase name for ST7789 LCD header */

    float t_opt_min,  t_opt_max;
    float t_warn_min, t_warn_max;

    float rh_opt_min,  rh_opt_max;
    float rh_warn_min, rh_warn_max;

    float p_opt_min,  p_opt_max;
    float p_warn_min, p_warn_max;

    float dew_ok_dt;       /**< Safe T - Td threshold (degC) */
    float dew_warn_dt;     /**< Warning T - Td threshold (degC) */

    float ah_opt_min,  ah_opt_max;
    float ah_warn_min, ah_warn_max;
} crop_profile_t;

static const crop_profile_t CROP_PROFILES[CROP_COUNT] = {
    [CROP_MELON] = {
        .id = CROP_MELON,
        .key = "melon",
        .name_vi = "D\u01b0a l\u01b0\u1edbi",
        .compat_vi = "T\u01b0\u01a1ng th\u00edch: Cao (Nhi\u1ec7t \u0111\u1edbi)",
        .name_lcd = "DUA LUOI",
        .t_opt_min = 24.0f,  .t_opt_max = 34.0f,
        .t_warn_min = 20.0f, .t_warn_max = 38.0f,
        .rh_opt_min = 60.0f,  .rh_opt_max = 85.0f,
        .rh_warn_min = 50.0f, .rh_warn_max = 92.0f,
        .p_opt_min = 1000.0f,  .p_opt_max = 1025.0f,
        .p_warn_min = 990.0f,  .p_warn_max = 1035.0f,
        .dew_ok_dt = 2.5f,   .dew_warn_dt = 1.5f,
        .ah_opt_min = 14.0f,  .ah_opt_max = 32.0f,
        .ah_warn_min = 10.0f, .ah_warn_max = 36.0f,
    },
    [CROP_STRAWBERRY] = {
        .id = CROP_STRAWBERRY,
        .key = "strawberry",
        .name_vi = "D\u00e2u t\u00e2y",
        .compat_vi = "T\u01b0\u01a1ng th\u00edch: Y\u1ebfu (\u00d4n \u0111\u1edbi)",
        .name_lcd = "DAU TAY",
        .t_opt_min = 16.0f,  .t_opt_max = 24.0f,
        .t_warn_min = 12.0f, .t_warn_max = 28.0f,
        .rh_opt_min = 60.0f,  .rh_opt_max = 75.0f,
        .rh_warn_min = 50.0f, .rh_warn_max = 85.0f,
        .p_opt_min = 1000.0f,  .p_opt_max = 1025.0f,
        .p_warn_min = 990.0f,  .p_warn_max = 1035.0f,
        .dew_ok_dt = 4.0f,   .dew_warn_dt = 2.0f,
        .ah_opt_min = 8.0f,  .ah_opt_max = 16.0f,
        .ah_warn_min = 6.0f, .ah_warn_max = 20.0f,
    },
    [CROP_VANILLA] = {
        .id = CROP_VANILLA,
        .key = "vanilla",
        .name_vi = "Vani",
        .compat_vi = "T\u01b0\u01a1ng th\u00edch: K\u00e9m (Si\u00eau \u1ea9m)",
        .name_lcd = "VANI",
        .t_opt_min = 24.0f,  .t_opt_max = 35.0f,
        .t_warn_min = 20.0f, .t_warn_max = 38.0f,
        .rh_opt_min = 85.0f,  .rh_opt_max = 95.0f,
        .rh_warn_min = 75.0f, .rh_warn_max = 98.0f,
        .p_opt_min = 1000.0f,  .p_opt_max = 1025.0f,
        .p_warn_min = 990.0f,  .p_warn_max = 1035.0f,
        .dew_ok_dt = 1.0f,   .dew_warn_dt = 0.5f,
        .ah_opt_min = 26.0f,  .ah_opt_max = 38.0f,
        .ah_warn_min = 20.0f, .ah_warn_max = 42.0f,
    },
};

static inline crop_id_t crop_profile_default_id(void)
{
#if defined(CONFIG_TKADD_CROP_STRAWBERRY)
    return CROP_STRAWBERRY;
#elif defined(CONFIG_TKADD_CROP_VANILLA)
    return CROP_VANILLA;
#else
    return CROP_MELON;
#endif
}

static inline const crop_profile_t *crop_profile_get(crop_id_t id)
{
    if ((unsigned)id >= CROP_COUNT) {
        return &CROP_PROFILES[CROP_MELON];
    }
    return &CROP_PROFILES[id];
}

/**
 * @brief Return currently active greenhouse crop profile (runtime-switchable via MQTT).
 */
const crop_profile_t *crop_profile_get_active(void);

/**
 * @brief Switch active crop profile by enum ID.
 */
bool crop_profile_set_active(crop_id_t id);

/**
 * @brief Switch active crop profile by machine key ("melon", "strawberry", "vanilla").
 */
bool crop_profile_set_by_key(const char *key);

#ifdef __cplusplus
}
#endif

#endif /* CROP_PROFILE_H */
