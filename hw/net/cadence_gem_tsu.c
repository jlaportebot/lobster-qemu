/*
 * The IEEE 1588 timer of the Cadence GEM, as drivers/net/ethernet/cadence/
 * macb_ptp.c uses it
 *
 * The timer counts virtual time, scaled by the increment the guest programs
 * relative to the frequency of the clock that would drive it.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/bitops.h"
#include "qemu/host-utils.h"
#include "qemu/timer.h"
#include "exec/hwaddr.h"
#include "hw/net/cadence_gem_tsu.h"
#include "migration/vmstate.h"

#define TSU_TISUBN      0x1bc
#define TSU_TSH         0x1c0
#define TSU_TSL         0x1d0
#define TSU_TN          0x1d4
#define TSU_TA          0x1d8
#define TSU_TI          0x1dc
#define TSU_TA_SUBTRACT (1u << 31)
#define SUBNS_BITS      24

bool cadence_gem_tsu_covers(hwaddr offset)
{
    return offset == TSU_TISUBN || offset == TSU_TSH ||
           (offset >= TSU_TSL && offset <= TSU_TI);
}

static uint64_t tsu_now(const CadenceGEMTSU *s, uint32_t clk_hz)
{
    uint64_t elapsed = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) - s->since;
    /* SUBNS_BITS fraction; the register holds bits 23:8 below bits 7:0 */
    uint64_t per_tick = (uint64_t)(s->incr & 0xff) << SUBNS_BITS |
                        (s->incr_sub & 0xffff) << 8 |
                        extract32(s->incr_sub, 24, 8);
    /* timer nanoseconds per nanosecond, with the same fraction */
    uint64_t rate = muldiv64(per_tick, clk_hz, NANOSECONDS_PER_SECOND);
    uint64_t low, high;

    mulu64(&low, &high, elapsed, rate);
    return s->ns + (low >> SUBNS_BITS | high << (64 - SUBNS_BITS));
}

static void tsu_set(CadenceGEMTSU *s, uint64_t ns)
{
    s->ns = ns;
    s->since = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
}

uint32_t cadence_gem_tsu_read(const CadenceGEMTSU *s, hwaddr offset,
                              uint32_t clk_hz)
{
    uint64_t now = tsu_now(s, clk_hz);
    uint64_t seconds = now / NANOSECONDS_PER_SECOND;

    switch (offset) {
    case TSU_TN:
        return now % NANOSECONDS_PER_SECOND;
    case TSU_TSL:
        return seconds;
    case TSU_TSH:
        return extract64(seconds, 32, 16);
    case TSU_TI:
        return s->incr;
    case TSU_TISUBN:
        return s->incr_sub;
    default:
        return 0;
    }
}

void cadence_gem_tsu_write(CadenceGEMTSU *s, hwaddr offset, uint32_t value,
                           uint32_t clk_hz)
{
    uint64_t now = tsu_now(s, clk_hz);
    uint64_t seconds = now / NANOSECONDS_PER_SECOND;
    uint64_t nanos = now % NANOSECONDS_PER_SECOND;
    uint64_t step = value & ~TSU_TA_SUBTRACT;

    switch (offset) {
    case TSU_TN:
        nanos = value;
        break;
    case TSU_TSL:
        seconds = deposit64(seconds, 0, 32, value);
        break;
    case TSU_TSH:
        seconds = deposit64(seconds, 32, 16, value);
        break;
    default:
        break;
    }
    now = seconds * NANOSECONDS_PER_SECOND + nanos;
    if (offset == TSU_TA) {
        now = value & TSU_TA_SUBTRACT ? now - step : now + step;
    }
    tsu_set(s, now);
    /* the new rate counts from here */
    if (offset == TSU_TI) {
        s->incr = value;
    } else if (offset == TSU_TISUBN) {
        s->incr_sub = value;
    }
}

/* The two timestamp words of an extended buffer descriptor */
void cadence_gem_tsu_stamp(const CadenceGEMTSU *s, uint32_t clk_hz,
                           uint32_t *ts_1, uint32_t *ts_2)
{
    uint64_t now = tsu_now(s, clk_hz);
    uint64_t seconds = now / NANOSECONDS_PER_SECOND;

    *ts_1 = now % NANOSECONDS_PER_SECOND | extract64(seconds, 0, 2) << 30;
    *ts_2 = extract64(seconds, 2, 4);
}

const VMStateDescription vmstate_cadence_gem_tsu = {
    .name = "cadence-gem-tsu",
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT64(ns, CadenceGEMTSU),
        VMSTATE_INT64(since, CadenceGEMTSU),
        VMSTATE_UINT32(incr, CadenceGEMTSU),
        VMSTATE_UINT32(incr_sub, CadenceGEMTSU),
        VMSTATE_END_OF_LIST()
    }
};
