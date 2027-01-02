/*
 * BCM2712 PixelValve display timing controller
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef HW_DISPLAY_BCM2712_PIXELVALVE_H
#define HW_DISPLAY_BCM2712_PIXELVALVE_H

#include "hw/sysbus.h"
#include "qemu/timer.h"
#include "qom/object.h"

#define TYPE_BCM2712_PIXELVALVE "bcm2712-pixelvalve"
OBJECT_DECLARE_SIMPLE_TYPE(BCM2712PixelValveState, BCM2712_PIXELVALVE)

#define BCM2712_PV_SIZE 0x100
#define BCM2712_PV_REGS (BCM2712_PV_SIZE / 4)

struct BCM2712PixelValveState {
    SysBusDevice parent_obj;
    MemoryRegion mmio;
    qemu_irq irq;
    QEMUTimer *vblank_timer;
    uint32_t regs[BCM2712_PV_REGS];
    uint32_t frame_count;
    int64_t start_ns;
    int64_t frame_period_ns;
};

#endif
