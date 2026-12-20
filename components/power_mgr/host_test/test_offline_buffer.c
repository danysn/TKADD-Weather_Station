/* Host unit test for offline_buffer (no ESP-IDF needed).
 *   gcc -DOFFBUF_CAPACITY=4 -Wall -Wextra -I../include test_offline_buffer.c ../offline_buffer.c -o t && ./t
 */
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "offline_buffer.h"

static offbuf_rec_t mk(uint16_t seq)
{
    offbuf_rec_t r;
    memset(&r, 0, sizeof(r));
    r.seq = seq;
    r.t_rel_s = (uint32_t)seq * 600u;
    return r;
}

int main(void)
{
    offbuf_t b;
    offbuf_rec_t r;
    memset(&b, 0xA5, sizeof(b));                     /* garbage like RTC after power-on */
    assert(!offbuf_validate_or_reset(&b));           /* reset */
    assert(offbuf_count(&b) == 0 && offbuf_since_try(&b) == OFFBUF_DUE);
    assert(offbuf_validate_or_reset(&b));            /* now valid, kept */

    assert(!offbuf_peek(&b, 0, &r));                 /* empty */
    r = mk(1); assert(!offbuf_push(&b, &r));
    assert(offbuf_count(&b) == 1);
    assert(offbuf_peek(&b, 0, &r) && r.seq == 1);

    for (uint16_t s = 2; s <= OFFBUF_CAPACITY; s++) { r = mk(s); assert(!offbuf_push(&b, &r)); }
    assert(offbuf_count(&b) == OFFBUF_CAPACITY && offbuf_dropped(&b) == 0);

    r = mk(100); assert(offbuf_push(&b, &r));        /* full -> overwrite oldest */
    assert(offbuf_dropped(&b) == 1 && offbuf_count(&b) == OFFBUF_CAPACITY);
    assert(offbuf_peek(&b, 0, &r) && r.seq == 2);    /* seq 1 lost */
    assert(offbuf_peek(&b, OFFBUF_CAPACITY - 1, &r) && r.seq == 100);

    offbuf_pop_sent(&b, 2);                          /* partial drain */
    assert(offbuf_count(&b) == OFFBUF_CAPACITY - 2 && offbuf_sent(&b) == 2);
    assert(offbuf_peek(&b, 0, &r) && r.seq == 4);

    offbuf_pop_sent(&b, 0xFFFF);                     /* over-pop clamps */
    assert(offbuf_count(&b) == 0 && offbuf_sent(&b) == OFFBUF_CAPACITY);

    offbuf_mark_attempt(&b); assert(offbuf_since_try(&b) == 0);
    r = mk(7); offbuf_push(&b, &r); assert(offbuf_since_try(&b) == 1);

    assert(offbuf_validate_or_reset(&b));            /* intact */
    b.rec[0].seq ^= 1;                               /* corrupt -> CRC fail */
    assert(!offbuf_validate_or_reset(&b));
    assert(offbuf_count(&b) == 0);
    b.magic = 0; assert(!offbuf_validate_or_reset(&b));

    printf("offline_buffer host test: PASS\n");
    return 0;
}
