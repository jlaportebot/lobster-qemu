/*
 * BCM2712 HDMI controller (brcm,bcm2712-hdmi0/1)
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef HW_DISPLAY_BCM2712_HDMI_H
#define HW_DISPLAY_BCM2712_HDMI_H

#include "hw/sysbus.h"
#include "qom/object.h"

#define TYPE_BCM2712_HDMI "bcm2712-hdmi"
OBJECT_DECLARE_SIMPLE_TYPE(BCM2712HDMIState, BCM2712_HDMI)

#define BCM2712_HDMI_NUM_RANGES 9
#define BCM2712_HDMI_NUM_IRQS   5
#define BCM2712_HDMI_MAX_REGS   512

struct BCM2712HDMIState {
    SysBusDevice parent_obj;
    MemoryRegion mmio[BCM2712_HDMI_NUM_RANGES];
    qemu_irq irq[BCM2712_HDMI_NUM_IRQS];
    uint32_t regs[BCM2712_HDMI_NUM_RANGES][BCM2712_HDMI_MAX_REGS];
    bool hpd_connected;
};

#endif
