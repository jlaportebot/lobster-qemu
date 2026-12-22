/*
 * Broadcom PCIe/SATA PHY rescal block (brcm,bcm7216-pcie-sata-rescal)
 *
 * Software sets START, waits for STATUS and clears START again
 * (Linux drivers/reset/reset-brcmstb-rescal.c).  There is no analogue PHY to
 * calibrate, so a calibration completes as soon as it is started.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/module.h"
#include "hw/misc/bcm2712_rescal.h"
#include "migration/vmstate.h"

#define R_START  (0x0 / 4)
#define R_STATUS (0x8 / 4)
#define RESCAL_START_BIT  1u
#define RESCAL_STATUS_BIT 1u

static uint64_t bcm2712_rescal_read(void *opaque, hwaddr offset, unsigned size)
{
    BCM2712RescalState *s = opaque;

    return s->regs[offset / 4];
}

static void bcm2712_rescal_write(void *opaque, hwaddr offset, uint64_t value,
                                 unsigned size)
{
    BCM2712RescalState *s = opaque;

    if (offset / 4 == R_STATUS) {
        return; /* read only */
    }
    s->regs[offset / 4] = value;
    if (offset / 4 == R_START && (value & RESCAL_START_BIT)) {
        s->regs[R_STATUS] |= RESCAL_STATUS_BIT;
    }
}

static const MemoryRegionOps bcm2712_rescal_ops = {
    .read = bcm2712_rescal_read,
    .write = bcm2712_rescal_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 4, .max_access_size = 4 },
};

static void bcm2712_rescal_reset(DeviceState *dev)
{
    BCM2712RescalState *s = BCM2712_RESCAL(dev);

    memset(s->regs, 0, sizeof(s->regs));
}

static void bcm2712_rescal_init(Object *obj)
{
    BCM2712RescalState *s = BCM2712_RESCAL(obj);

    memory_region_init_io(&s->iomem, obj, &bcm2712_rescal_ops, s,
                          TYPE_BCM2712_RESCAL, BCM2712_RESCAL_SIZE);
    sysbus_init_mmio(SYS_BUS_DEVICE(obj), &s->iomem);
}

static const VMStateDescription vmstate_bcm2712_rescal = {
    .name = TYPE_BCM2712_RESCAL,
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32_ARRAY(regs, BCM2712RescalState,
                             BCM2712_RESCAL_SIZE / sizeof(uint32_t)),
        VMSTATE_END_OF_LIST()
    }
};

static void bcm2712_rescal_class_init(ObjectClass *oc, void *data)
{
    DeviceClass *dc = DEVICE_CLASS(oc);

    dc->vmsd = &vmstate_bcm2712_rescal;
    device_class_set_legacy_reset(dc, bcm2712_rescal_reset);
}

static const TypeInfo bcm2712_rescal_types[] = {
    {
        .name          = TYPE_BCM2712_RESCAL,
        .parent        = TYPE_SYS_BUS_DEVICE,
        .instance_size = sizeof(BCM2712RescalState),
        .instance_init = bcm2712_rescal_init,
        .class_init    = bcm2712_rescal_class_init,
    },
};

DEFINE_TYPES(bcm2712_rescal_types)
