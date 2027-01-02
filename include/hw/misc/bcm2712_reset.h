/*
 * BCM2712 software reset controller (brcm,brcmstb-reset)
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef HW_MISC_BCM2712_RESET_H
#define HW_MISC_BCM2712_RESET_H

#include "hw/sysbus.h"
#include "qom/object.h"

#define TYPE_BCM2712_RESET "bcm2712-reset"
OBJECT_DECLARE_SIMPLE_TYPE(BCM2712ResetState, BCM2712_RESET)

#define BCM2712_RESET_BANKS 2
#define BCM2712_RESET_BANK_SIZE 0x18
#define BCM2712_RESET_LINES (BCM2712_RESET_BANKS * 32)

struct BCM2712ResetState {
    SysBusDevice parent_obj;

    MemoryRegion iomem;
    qemu_irq lines[BCM2712_RESET_LINES];
    uint32_t asserted[BCM2712_RESET_BANKS];
};

#endif
