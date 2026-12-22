/*
 * BCM2712 IOMMU and its shared TLB cache: registers only, no translation
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef HW_MISC_BCM2712_IOMMU_H
#define HW_MISC_BCM2712_IOMMU_H

#include "hw/sysbus.h"
#include "qom/object.h"

#define TYPE_BCM2712_IOMMU "bcm2712-iommu"
#define TYPE_BCM2712_IOMMUC "bcm2712-iommuc"
OBJECT_DECLARE_SIMPLE_TYPE(BCM2712IOMMUState, BCM2712_IOMMU)

/* bcm2712-rpi-5-b.dtb: reg size of iommu@5100 and of iommuc@5b00 */
#define BCM2712_IOMMU_SIZE 0x80

/* The same state serves both register blocks */
struct BCM2712IOMMUState {
    SysBusDevice parent_obj;
    MemoryRegion iomem;
    uint32_t regs[BCM2712_IOMMU_SIZE / sizeof(uint32_t)];
};

#endif
