#include "crop_profile.h"
#include <string.h>

static volatile int s_active_crop_id = -1;

static crop_id_t get_initialized_id(void)
{
    int id = s_active_crop_id;
    if (id < 0 || id >= (int)CROP_COUNT) {
        id = (int)crop_profile_default_id();
        s_active_crop_id = id;
    }
    return (crop_id_t)id;
}

const crop_profile_t *crop_profile_get_active(void)
{
    return crop_profile_get(get_initialized_id());
}

bool crop_profile_set_active(crop_id_t id)
{
    if ((unsigned)id >= (unsigned)CROP_COUNT) {
        return false;
    }
    s_active_crop_id = (int)id;
    return true;
}

bool crop_profile_set_by_key(const char *key)
{
    if (key == NULL || key[0] == '\0') {
        return false;
    }
    for (unsigned i = 0; i < (unsigned)CROP_COUNT; i++) {
        if (strcmp(CROP_PROFILES[i].key, key) == 0) {
            s_active_crop_id = (int)i;
            return true;
        }
    }
    return false;
}
