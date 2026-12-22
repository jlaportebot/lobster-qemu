/*
 * Broadcom RNG200 random number generator (rng@7d208000 of the BCM2712)
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef HW_MISC_BCM2712_RNG200_H
#define HW_MISC_BCM2712_RNG200_H

#include "hw/sysbus.h"
#include "qom/object.h"

#define TYPE_BCM2712_RNG200 "bcm2712-rng200"
OBJECT_DECLARE_SIMPLE_TYPE(BCM2712Rng200State, BCM2712_RNG200)

/* bcm2712-rpi-5-b.dtb: rng@7d208000 reg size */
#define BCM2712_RNG200_SIZE 0x28

struct BCM2712Rng200State {
    SysBusDevice parent_obj;
    MemoryRegion iomem;
    uint32_t regs[BCM2712_RNG200_SIZE / sizeof(uint32_t)];
};

#endif
