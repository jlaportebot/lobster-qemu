/*
 * Broadcom STB L2 Interrupt Controller
 *
 * Supports both the standard 6-register (brcm,l2-intc / brcm,bcm2711-l2-intc)
 * and compact 4-register (brcm,bcm7271-l2-intc) variants with register
 * offsets supplied as class data.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef HW_INTC_BRCMSTB_L2_H
#define HW_INTC_BRCMSTB_L2_H

#include "hw/sysbus.h"
#include "qom/object.h"

#define TYPE_BRCMSTB_L2 "brcmstb-l2-intc"
#define TYPE_BRCMSTB_L2_7271 "brcmstb-l2-7271-intc"
OBJECT_DECLARE_TYPE(BrcmstbL2State, BrcmstbL2Class, BRCMSTB_L2)

#define BRCMSTB_L2_NUM_IRQS 32
#define BRCMSTB_L2_NO_REG   (-1)

struct BrcmstbL2Offsets {
    int stat;
    int set;
    int clear;
    int mask_status;
    int mask_set;
    int mask_clear;
    uint64_t size;
};

struct BrcmstbL2Class {
    SysBusDeviceClass parent_class;
    struct BrcmstbL2Offsets off;
};

struct BrcmstbL2State {
    SysBusDevice parent_obj;
    MemoryRegion iomem;
    qemu_irq parent_irq;
    uint32_t stat;
    uint32_t mask;
    uint32_t level_in;
};

#endif
