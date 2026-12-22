/*
 * Broadcom STB GPIO block (brcm,brcmstb-gpio)
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef HW_GPIO_BRCMSTB_GPIO_H
#define HW_GPIO_BRCMSTB_GPIO_H

#include "hw/sysbus.h"
#include "qom/object.h"

#define TYPE_BRCMSTB_GPIO "brcmstb-gpio"
OBJECT_DECLARE_SIMPLE_TYPE(BrcmstbGPIOState, BRCMSTB_GPIO)

/* Each bank: ODEN, DATA, IODIR, EC, EI, MASK, LEVEL, STAT */
#define BRCMSTB_GPIO_BANK_REGS  8
#define BRCMSTB_GPIO_BANKS      2
#define BRCMSTB_GPIO_BANK_LINES 32
#define BRCMSTB_GPIO_LINES      (BRCMSTB_GPIO_BANKS * BRCMSTB_GPIO_BANK_LINES)

struct BrcmstbGPIOState {
    SysBusDevice parent_obj;

    MemoryRegion iomem;
    qemu_irq irq;
    /* Line bank * 32 + bit, as Linux numbers them */
    qemu_irq out[BRCMSTB_GPIO_LINES];

    uint32_t regs[BRCMSTB_GPIO_BANKS][BRCMSTB_GPIO_BANK_REGS];
    /* Levels the board drives onto the lines: not cleared by reset */
    uint32_t ext[BRCMSTB_GPIO_BANKS];
};

#endif
