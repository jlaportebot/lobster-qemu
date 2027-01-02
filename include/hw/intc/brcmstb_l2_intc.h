/*
 * Broadcom STB Level 2 interrupt controller (brcm,bcm7271-l2-intc)
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef HW_INTC_BRCMSTB_L2_INTC_H
#define HW_INTC_BRCMSTB_L2_INTC_H

#include "hw/sysbus.h"
#include "qom/object.h"

#define TYPE_BRCMSTB_L2_INTC "brcmstb-l2-intc"
OBJECT_DECLARE_SIMPLE_TYPE(BrcmstbL2IntcState, BRCMSTB_L2_INTC)

#define BRCMSTB_L2_INTC_IRQS 32
#define BRCMSTB_L2_INTC_SIZE 0x10

struct BrcmstbL2IntcState {
    SysBusDevice parent_obj;

    MemoryRegion iomem;
    qemu_irq out_irq;

    uint32_t status;
    uint32_t mask;
};

#endif
