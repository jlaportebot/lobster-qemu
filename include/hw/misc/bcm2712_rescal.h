/*
 * Broadcom PCIe/SATA PHY rescal block (brcm,bcm7216-pcie-sata-rescal)
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef HW_MISC_BCM2712_RESCAL_H
#define HW_MISC_BCM2712_RESCAL_H

#include "hw/sysbus.h"
#include "qom/object.h"

#define TYPE_BCM2712_RESCAL "bcm2712-rescal"
OBJECT_DECLARE_SIMPLE_TYPE(BCM2712RescalState, BCM2712_RESCAL)

/* bcm2712-rpi-5-b.dtb: reset-controller@119500 reg size */
#define BCM2712_RESCAL_SIZE 0x10

struct BCM2712RescalState {
    SysBusDevice parent_obj;
    MemoryRegion iomem;
    uint32_t regs[BCM2712_RESCAL_SIZE / sizeof(uint32_t)];
};

#endif
