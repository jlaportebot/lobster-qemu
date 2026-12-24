/*
 * BCM2712 MIP, the MSI-X interrupt peripheral (brcm,bcm2712-mip)
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef HW_INTC_BCM2712_MIP_H
#define HW_INTC_BCM2712_MIP_H

#include "hw/sysbus.h"
#include "qom/object.h"

#define TYPE_BCM2712_MIP "bcm2712-mip"
OBJECT_DECLARE_SIMPLE_TYPE(BCM2712MIPState, BCM2712_MIP)

#define BCM2712_MIP_REGS_SIZE 0xc0
#define BCM2712_MIP_VECTORS 64

struct BCM2712MIPState {
    SysBusDevice parent_obj;

    MemoryRegion iomem;
    qemu_irq out[BCM2712_MIP_VECTORS]; /* one per vector, edge */
    uint32_t first_vector;
    uint32_t num_vectors;
    uint64_t pending;                  /* raised while masked */
    uint64_t mask;
    uint32_t regs[BCM2712_MIP_REGS_SIZE / 4];
};

#endif
