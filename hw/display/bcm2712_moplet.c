/*
 * BCM2712 MOPLET writeback registers
 *
 * Truthful register storage with reset and vmstate. No active writeback DMA.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/module.h"
#include "hw/sysbus.h"
#include "migration/vmstate.h"

#define TYPE_BCM2712_MOPLET "bcm2712-moplet"
#define BCM2712_MOPLET_SIZE 0x20
#define BCM2712_MOPLET_REGS (BCM2712_MOPLET_SIZE / 4)

OBJECT_DECLARE_SIMPLE_TYPE(BCM2712MOPLETState, BCM2712_MOPLET)

struct BCM2712MOPLETState {
    SysBusDevice parent_obj;
    MemoryRegion mmio;
    qemu_irq irq;
    uint32_t regs[BCM2712_MOPLET_REGS];
};

static uint64_t bcm2712_moplet_read(void *opaque, hwaddr offset, unsigned size)
{
    BCM2712MOPLETState *s = opaque;

    if (offset >= BCM2712_MOPLET_SIZE) {
        return 0;
    }
    return s->regs[offset / 4];
}

static void bcm2712_moplet_write(void *opaque, hwaddr offset, uint64_t val,
                                 unsigned size)
{
    BCM2712MOPLETState *s = opaque;

    if (offset >= BCM2712_MOPLET_SIZE) {
        return;
    }
    s->regs[offset / 4] = val;
}

static const MemoryRegionOps bcm2712_moplet_ops = {
    .read = bcm2712_moplet_read,
    .write = bcm2712_moplet_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 4, .max_access_size = 4 },
};

static void bcm2712_moplet_reset(DeviceState *dev)
{
    BCM2712MOPLETState *s = BCM2712_MOPLET(dev);

    memset(s->regs, 0, sizeof(s->regs));
}

static void bcm2712_moplet_realize(DeviceState *dev, Error **errp)
{
    BCM2712MOPLETState *s = BCM2712_MOPLET(dev);

    memory_region_init_io(&s->mmio, OBJECT(s), &bcm2712_moplet_ops,
                          s, TYPE_BCM2712_MOPLET, BCM2712_MOPLET_SIZE);
    sysbus_init_mmio(SYS_BUS_DEVICE(s), &s->mmio);
    sysbus_init_irq(SYS_BUS_DEVICE(s), &s->irq);
}

static const VMStateDescription vmstate_bcm2712_moplet = {
    .name = TYPE_BCM2712_MOPLET,
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32_ARRAY(regs, BCM2712MOPLETState, BCM2712_MOPLET_REGS),
        VMSTATE_END_OF_LIST()
    }
};

static void bcm2712_moplet_class_init(ObjectClass *oc, void *data)
{
    DeviceClass *dc = DEVICE_CLASS(oc);

    dc->realize = bcm2712_moplet_realize;
    dc->vmsd = &vmstate_bcm2712_moplet;
    device_class_set_legacy_reset(dc, bcm2712_moplet_reset);
}

static const TypeInfo bcm2712_moplet_type_info = {
    .name = TYPE_BCM2712_MOPLET,
    .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(BCM2712MOPLETState),
    .class_init = bcm2712_moplet_class_init,
};

static void bcm2712_moplet_register_types(void)
{
    type_register_static(&bcm2712_moplet_type_info);
}

type_init(bcm2712_moplet_register_types);
