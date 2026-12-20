#include "offline_buffer.h"

#include <stddef.h>
#include <string.h>

#ifdef ESP_PLATFORM
#include "esp_attr.h"
#else
#define RTC_DATA_ATTR
#endif

static uint32_t crc32_update(uint32_t crc, const uint8_t *p, size_t n)
{
    while (n--) {
        crc ^= *p++;
        for (int k = 0; k < 8; k++) {
            crc = (crc >> 1) ^ (0xEDB88320u & (0u - (crc & 1u)));
        }
    }
    return crc;
}

static uint32_t compute_crc(const offbuf_t *b)
{
    uint32_t crc = 0xFFFFFFFFu;
    crc = crc32_update(crc, (const uint8_t *)b, offsetof(offbuf_t, crc));
    crc = crc32_update(crc, (const uint8_t *)b->rec, sizeof(b->rec));
    return ~crc;
}

static void seal(offbuf_t *b)
{
    b->crc = compute_crc(b);
}

static void reset(offbuf_t *b)
{
    memset(b, 0, sizeof(*b));
    b->magic = OFFBUF_MAGIC;
    b->version = OFFBUF_VERSION;
    b->capacity = OFFBUF_CAPACITY;
    b->since_try = OFFBUF_DUE; /* first wake after reset tries an uplink */
    seal(b);
}

bool offbuf_validate_or_reset(offbuf_t *b)
{
    bool ok = (b->magic == OFFBUF_MAGIC) &&
              (b->version == OFFBUF_VERSION) &&
              (b->capacity == OFFBUF_CAPACITY) &&
              (b->head < OFFBUF_CAPACITY) &&
              (b->count <= OFFBUF_CAPACITY) &&
              (b->crc == compute_crc(b));
    if (!ok) {
        reset(b);
    }
    return ok;
}

bool offbuf_push(offbuf_t *b, const offbuf_rec_t *r)
{
    bool dropped = false;
    uint16_t tail = (uint16_t)((b->head + b->count) % OFFBUF_CAPACITY);
    b->rec[tail] = *r;
    if (b->count == OFFBUF_CAPACITY) {
        /* Full: tail == head, so we just overwrote the oldest. Advance head. */
        b->head = (uint16_t)((b->head + 1) % OFFBUF_CAPACITY);
        b->dropped_cnt++;
        dropped = true;
    } else {
        b->count++;
    }
    if (b->since_try < OFFBUF_DUE) {
        b->since_try++;
    }
    seal(b);
    return dropped;
}

bool offbuf_peek(const offbuf_t *b, uint16_t i, offbuf_rec_t *out)
{
    if (i >= b->count) {
        return false;
    }
    *out = b->rec[(b->head + i) % OFFBUF_CAPACITY];
    return true;
}

void offbuf_pop_sent(offbuf_t *b, uint16_t n)
{
    if (n > b->count) {
        n = b->count;
    }
    b->head = (uint16_t)((b->head + n) % OFFBUF_CAPACITY);
    b->count = (uint16_t)(b->count - n);
    b->sent_cnt += n;
    if (b->count == 0) {
        b->head = 0; /* canonical empty state */
    }
    seal(b);
}

void offbuf_mark_attempt(offbuf_t *b)
{
    b->since_try = 0;
    seal(b);
}

void offbuf_mark_due(offbuf_t *b)
{
    b->since_try = OFFBUF_DUE;
    seal(b);
}

uint16_t offbuf_count(const offbuf_t *b)     { return b->count; }
uint32_t offbuf_dropped(const offbuf_t *b)   { return b->dropped_cnt; }
uint32_t offbuf_sent(const offbuf_t *b)      { return b->sent_cnt; }
uint16_t offbuf_since_try(const offbuf_t *b) { return b->since_try; }

static RTC_DATA_ATTR offbuf_t s_offbuf;

offbuf_t *offbuf_rtc_instance(void)
{
    return &s_offbuf;
}
