/*
 * BCM2712 MOP (Memory Output Port) writeback registers
 *
 * Truthful register storage with reset and vmstate. No active writeback DMA.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/module.h"
#include "hw/sysbus.h"
#include "migration/vmstate.h"

#define TYPE_BCM2712_MOP "bcm2712-mop"
#define BCM2712_MOP_SIZE 0x28
#define BCM2712_MOP_REGS (BCM2712_MOP_SIZE / 4)

OBJECT_DECLARE_SIMPLE_TYPE(BCM2712MOPState, BCM2712_MOP)

struct BCM2712MOPState {
    SysBusDevice parent_obj;
    MemoryRegion mmio;
    qemu_irq irq;
    uint32_t regs[BCM2712_MOP_REGS];
};

static uint64_t bcm2712_mop_read(void *opaque, hwaddr offset, unsigned size)
{
    BCM2712MOPState *s = opaque;

    if (offset >= BCM2712_MOP_SIZE) {
        return 0;
    }
    return s->regs[offset / 4];
}

static void bcm2712_mop_write(void *opaque, hwaddr offset, uint64_t val,
                              unsigned size)
{
    BCM2712MOPState *s = opaque;

    if (offset >= BCM2712_MOP_SIZE) {
        return;
    }
    s->regs[offset / 4] = val;
}

static const MemoryRegionOps bcm2712_mop_ops = {
    .read = bcm2712_mop_read,
    .write = bcm2712_mop_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 4, .max_access_size = 4 },
};

static void bcm2712_mop_reset(DeviceState *dev)
{
    BCM2712MOPState *s = BCM2712_MOP(dev);

    memset(s->regs, 0, sizeof(s->regs));
}

static void bcm2712_mop_realize(DeviceState *dev, Error **errp)
{
    BCM2712MOPState *s = BCM2712_MOP(dev);

    memory_region_init_io(&s->mmio, OBJECT(s), &bcm2712_mop_ops,
                          s, TYPE_BCM2712_MOP, BCM2712_MOP_SIZE);
    sysbus_init_mmio(SYS_BUS_DEVICE(s), &s->mmio);
    sysbus_init_irq(SYS_BUS_DEVICE(s), &s->irq);
}

static const VMStateDescription vmstate_bcm2712_mop = {
    .name = TYPE_BCM2712_MOP,
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32_ARRAY(regs, BCM2712MOPState, BCM2712_MOP_REGS),
        VMSTATE_END_OF_LIST()
    }
};

static void bcm2712_mop_class_init(ObjectClass *oc, void *data)
{
    DeviceClass *dc = DEVICE_CLASS(oc);

    dc->realize = bcm2712_mop_realize;
    dc->vmsd = &vmstate_bcm2712_mop;
    device_class_set_legacy_reset(dc, bcm2712_mop_reset);
}

static const TypeInfo bcm2712_mop_type_info = {
    .name = TYPE_BCM2712_MOP,
    .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(BCM2712MOPState),
    .class_init = bcm2712_mop_class_init,
};

static void bcm2712_mop_register_types(void)
{
    type_register_static(&bcm2712_mop_type_info);
}

type_init(bcm2712_mop_register_types);
