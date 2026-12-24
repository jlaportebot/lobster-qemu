/*
 * BCM2712 AVS monitor: the temperature sensor (brcm,bcm2711-thermal)
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef HW_MISC_BCM2712_AVS_H
#define HW_MISC_BCM2712_AVS_H

#include "hw/sysbus.h"
#include "qom/object.h"

#define TYPE_BCM2712_AVS "bcm2712-avs"
OBJECT_DECLARE_SIMPLE_TYPE(BCM2712AvsState, BCM2712_AVS)

/* bcm2712-rpi-5-b.dtb: avs-monitor@7d542000 reg size */
#define BCM2712_AVS_SIZE 0xf00

struct BCM2712AvsState {
    SysBusDevice parent_obj;
    MemoryRegion iomem;
};

#endif
