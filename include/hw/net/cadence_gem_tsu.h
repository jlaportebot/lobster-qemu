/*
 * The IEEE 1588 timer of the Cadence GEM
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef HW_NET_CADENCE_GEM_TSU_H
#define HW_NET_CADENCE_GEM_TSU_H

typedef struct CadenceGEMTSU {
    uint64_t ns;            /* the timer's value ... */
    int64_t since;          /* ... at this virtual time */
    uint32_t incr;          /* nanoseconds added per tick of its clock */
    uint32_t incr_sub;      /* and the fraction, as the register holds it */
} CadenceGEMTSU;

extern const VMStateDescription vmstate_cadence_gem_tsu;

bool cadence_gem_tsu_covers(hwaddr offset);
uint32_t cadence_gem_tsu_read(const CadenceGEMTSU *s, hwaddr offset,
                              uint32_t clk_hz);
void cadence_gem_tsu_write(CadenceGEMTSU *s, hwaddr offset, uint32_t value,
                           uint32_t clk_hz);
void cadence_gem_tsu_stamp(const CadenceGEMTSU *s, uint32_t clk_hz,
                           uint32_t *ts_1, uint32_t *ts_2);

#endif
