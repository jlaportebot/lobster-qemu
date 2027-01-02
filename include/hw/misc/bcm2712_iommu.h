/*
 * BCM2712 IOMMU and its shared TLB cache
 *
 * Implements register storage and IOMMUMemoryRegion page-table translation
 * matching Linux drivers/iommu/bcm2712-iommu.c (single-level 32-bit PTEs,
 * 4 KiB pages, MMU_PT_ADDR in 4 KiB page units).
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef HW_MISC_BCM2712_IOMMU_H
#define HW_MISC_BCM2712_IOMMU_H

#include "hw/sysbus.h"
#include "exec/memory.h"
#include "exec/address-spaces.h"
#include "qom/object.h"

#define TYPE_BCM2712_IOMMU "bcm2712-iommu"
#define TYPE_BCM2712_IOMMUC "bcm2712-iommuc"
#define TYPE_BCM2712_IOMMU_MR "bcm2712-iommu-memory-region"
OBJECT_DECLARE_SIMPLE_TYPE(BCM2712IOMMUState, BCM2712_IOMMU)

/* bcm2712-rpi-5-b.dtb: reg size of iommu@5100 and of iommuc@5b00 */
#define BCM2712_IOMMU_SIZE 0x80

/* The same state serves both register blocks */
struct BCM2712IOMMUState {
    SysBusDevice parent_obj;
    MemoryRegion iomem;
    IOMMUMemoryRegion iommu_mr;
    MemoryRegion *downstream;
    AddressSpace downstream_as;
    uint32_t regs[BCM2712_IOMMU_SIZE / sizeof(uint32_t)];
};

MemoryRegion *bcm2712_iommu_get_mr(BCM2712IOMMUState *s);

#endif
