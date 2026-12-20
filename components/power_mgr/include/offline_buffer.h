#ifndef OFFLINE_BUFFER_H
#define OFFLINE_BUFFER_H

/**
 * Offline sample ring buffer for LOGGER mode (survives deep sleep in RTC slow memory).
 *
 * Pure C, no ESP-IDF calls: the core (offbuf_*) operates on a caller-supplied
 * offbuf_t so it can be unit-tested on a host compiler (see host_test/).
 * Integrity: magic + version + capacity + CRC32 over header and all records.
 * Any mismatch (power-on reset => RTC RAM is garbage, Kconfig capacity change,
 * corruption) => offbuf_validate_or_reset() clears the buffer.
 *
 * Fixed-point record: raw values stored are the FILTERED sample + derived metrics,
 * exactly what the live telemetry would have carried.
 */

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#ifndef OFFBUF_CAPACITY
#  ifdef CONFIG_TKADD_OFFBUF_CAPACITY
#    define OFFBUF_CAPACITY CONFIG_TKADD_OFFBUF_CAPACITY
#  else
#    define OFFBUF_CAPACITY 48
#  endif
#endif

#define OFFBUF_MAGIC    0x4F464246u /* 'OFBF' */
#define OFFBUF_VERSION  1u
#define OFFBUF_DUE      0xFFFFu     /* since_try value meaning "uplink is due now" */

/** 28 bytes, naturally aligned (no padding). */
typedef struct {
    uint32_t t_rel_s;       /**< Original t_s (elapsed seconds since first boot, RTC-based) */
    uint32_t press_pa_x10;  /**< 0.1 Pa */
    int32_t  alt_x10;       /**< altitude, 0.1 m */
    int16_t  temp_x100;     /**< 0.01 degC */
    uint16_t rh_x100;       /**< 0.01 %RH */
    int16_t  dew_x100;      /**< dew point, 0.01 degC */
    uint16_t ah_x100;       /**< absolute humidity, 0.01 g/m3 */
    uint16_t vbat_mv;
    uint16_t seq;           /**< Original sample seq (power_mgr RTC counter) */
    uint8_t  soc_pct;
    uint8_t  flags;         /**< ENV_FLAG_* bits of the sample */
    uint8_t  trend;         /**< press_trend_t */
    uint8_t  bat_valid;     /**< 0/1 */
} offbuf_rec_t;

typedef struct {
    uint32_t magic;
    uint16_t version;
    uint16_t capacity;      /**< OFFBUF_CAPACITY at the time of writing */
    uint16_t head;          /**< index of OLDEST record */
    uint16_t count;         /**< valid records, 0..capacity */
    uint16_t since_try;     /**< samples pushed since last uplink attempt (saturating); OFFBUF_DUE after reset */
    uint16_t reserved;
    uint32_t dropped_cnt;   /**< lifetime count of overwritten (lost) samples */
    uint32_t sent_cnt;      /**< lifetime count of samples popped after PUBACK */
    uint32_t crc;           /**< CRC32 of all bytes preceding this field + records[] */
    offbuf_rec_t rec[OFFBUF_CAPACITY];
} offbuf_t;

/** Returns true if existing content was valid and kept; false if it was invalid and has been reset. */
bool offbuf_validate_or_reset(offbuf_t *b);

/** Append a record. If full, overwrites the oldest one and increments dropped_cnt.
 *  Returns true if an old record was dropped. */
bool offbuf_push(offbuf_t *b, const offbuf_rec_t *r);

/** Copy i-th record (0 = oldest). Returns false if i >= count. */
bool offbuf_peek(const offbuf_t *b, uint16_t i, offbuf_rec_t *out);

/** Remove n oldest records (n is clamped to count) and add them to sent_cnt. */
void offbuf_pop_sent(offbuf_t *b, uint16_t n);

/** Mark that an uplink attempt has just started (resets since_try). */
void offbuf_mark_attempt(offbuf_t *b);

/** Make the next wake attempt an uplink (used after a partial drain that made progress). */
void offbuf_mark_due(offbuf_t *b);

uint16_t offbuf_count(const offbuf_t *b);
uint32_t offbuf_dropped(const offbuf_t *b);
uint32_t offbuf_sent(const offbuf_t *b);
uint16_t offbuf_since_try(const offbuf_t *b);

/** Access the single RTC_DATA_ATTR instance used by firmware (ESP builds); on host returns a static one. */
offbuf_t *offbuf_rtc_instance(void);

#ifdef __cplusplus
}
#endif

#endif /* OFFLINE_BUFFER_H */
