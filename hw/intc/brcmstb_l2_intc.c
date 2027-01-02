/*
 * Broadcom STB Level 2 interrupt controller (brcm,bcm7271-l2-intc)
 *
 * Register layout matches Linux drivers/irqchip/irq-brcmstb-l2.c
 * (l2_lvl_intc_init).
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/module.h"
#include "hw/intc/brcmstb_l2_intc.h"
#include "hw/irq.h"
#include "migration/vmstate.h"

#define REG_CPU_STATUS      0x00
#define REG_CPU_MASK_STATUS 0x04
#define REG_CPU_MASK_SET    0x08
#define REG_CPU_MASK_CLEAR  0x0c

static void brcmstb_l2_intc_update(BrcmstbL2IntcState *s)
{
    qemu_set_irq(s->out_irq, !!(s->status & ~s->mask));
}

static void brcmstb_l2_intc_set_irq(void *opaque, int irq, int level)
{
    BrcmstbL2IntcState *s = opaque;
    uint32_t bit = 1u << irq;

    if (level) {
        s->status |= bit;
    } else {
        s->status &= ~bit;
    }
    brcmstb_l2_intc_update(s);
}

static uint64_t brcmstb_l2_intc_read(void *opaque, hwaddr offset, unsigned size)
{
    BrcmstbL2IntcState *s = opaque;

    switch (offset) {
    case REG_CPU_STATUS:
        return s->status & ~s->mask;
    case REG_CPU_MASK_STATUS:
        return s->mask;
    default:
        return 0;
    }
}

static void brcmstb_l2_intc_write(void *opaque, hwaddr offset, uint64_t value,
                                  unsigned size)
{
    BrcmstbL2IntcState *s = opaque;

    switch (offset) {
    case REG_CPU_MASK_SET:
        s->mask |= (uint32_t)value;
        break;
    case REG_CPU_MASK_CLEAR:
        s->mask &= ~(uint32_t)value;
        break;
    default:
        return;
    }
    brcmstb_l2_intc_update(s);
}

static const MemoryRegionOps brcmstb_l2_intc_ops = {
    .read = brcmstb_l2_intc_read,
    .write = brcmstb_l2_intc_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 4, .max_access_size = 4 },
};

static void brcmstb_l2_intc_reset(DeviceState *dev)
{
    BrcmstbL2IntcState *s = BRCMSTB_L2_INTC(dev);

    s->status = 0;
    s->mask = UINT32_MAX;
    qemu_set_irq(s->out_irq, 0);
}

static void brcmstb_l2_intc_init(Object *obj)
{
    BrcmstbL2IntcState *s = BRCMSTB_L2_INTC(obj);
    DeviceState *dev = DEVICE(obj);

    memory_region_init_io(&s->iomem, obj, &brcmstb_l2_intc_ops, s,
                          TYPE_BRCMSTB_L2_INTC, BRCMSTB_L2_INTC_SIZE);
    sysbus_init_mmio(SYS_BUS_DEVICE(obj), &s->iomem);
    sysbus_init_irq(SYS_BUS_DEVICE(obj), &s->out_irq);
    qdev_init_gpio_in(dev, brcmstb_l2_intc_set_irq, BRCMSTB_L2_INTC_IRQS);
}

static const VMStateDescription vmstate_brcmstb_l2_intc = {
    .name = TYPE_BRCMSTB_L2_INTC,
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32(status, BrcmstbL2IntcState),
        VMSTATE_UINT32(mask, BrcmstbL2IntcState),
        VMSTATE_END_OF_LIST()
    }
};

static void brcmstb_l2_intc_class_init(ObjectClass *oc, void *data)
{
    DeviceClass *dc = DEVICE_CLASS(oc);

    dc->vmsd = &vmstate_brcmstb_l2_intc;
    device_class_set_legacy_reset(dc, brcmstb_l2_intc_reset);
}

static const TypeInfo brcmstb_l2_intc_types[] = {
    {
        .name          = TYPE_BRCMSTB_L2_INTC,
        .parent        = TYPE_SYS_BUS_DEVICE,
        .instance_size = sizeof(BrcmstbL2IntcState),
        .instance_init = brcmstb_l2_intc_init,
        .class_init    = brcmstb_l2_intc_class_init,
    },
};

DEFINE_TYPES(brcmstb_l2_intc_types)
