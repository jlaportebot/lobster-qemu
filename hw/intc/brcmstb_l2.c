/*
 * Broadcom STB L2 Interrupt Controller
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/module.h"
#include "qemu/log.h"
#include "hw/irq.h"
#include "hw/intc/brcmstb_l2.h"
#include "migration/vmstate.h"

static void brcmstb_l2_update(BrcmstbL2State *s)
{
    uint32_t pending = (s->stat | s->level_in) & ~s->mask;

    qemu_set_irq(s->parent_irq, pending != 0);
}

static void brcmstb_l2_set_irq(void *opaque, int irq, int level)
{
    BrcmstbL2State *s = opaque;
    uint32_t bit;

    if (irq < 0 || irq >= BRCMSTB_L2_NUM_IRQS) {
        return;
    }
    bit = 1u << irq;
    if (level) {
        s->level_in |= bit;
        s->stat |= bit;
    } else {
        s->level_in &= ~bit;
    }
    brcmstb_l2_update(s);
}

static uint64_t brcmstb_l2_read(void *opaque, hwaddr offset, unsigned size)
{
    BrcmstbL2State *s = opaque;
    const BrcmstbL2Class *k = BRCMSTB_L2_GET_CLASS(s);

    if ((int)offset == k->off.stat) {
        return s->stat;
    }
    if ((int)offset == k->off.mask_status) {
        return s->mask;
    }
    return 0;
}

static void brcmstb_l2_write(void *opaque, hwaddr offset, uint64_t val,
                             unsigned size)
{
    BrcmstbL2State *s = opaque;
    const BrcmstbL2Class *k = BRCMSTB_L2_GET_CLASS(s);
    uint32_t v = val;

    if ((int)offset == k->off.set) {
        s->stat |= v;
    } else if ((int)offset == k->off.clear) {
        s->stat &= ~v;
    } else if ((int)offset == k->off.mask_set) {
        s->mask |= v;
    } else if ((int)offset == k->off.mask_clear) {
        s->mask &= ~v;
    } else if ((int)offset == k->off.mask_status &&
               k->off.mask_clear == BRCMSTB_L2_NO_REG) {
        s->mask = v;
    } else {
        qemu_log_mask(LOG_GUEST_ERROR,
                      "brcmstb-l2: bad write offset 0x%" HWADDR_PRIx "\n",
                      offset);
        return;
    }
    brcmstb_l2_update(s);
}

static const MemoryRegionOps brcmstb_l2_ops = {
    .read = brcmstb_l2_read,
    .write = brcmstb_l2_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 4, .max_access_size = 4 },
};

static void brcmstb_l2_reset(DeviceState *dev)
{
    BrcmstbL2State *s = BRCMSTB_L2(dev);

    s->stat = 0;
    s->mask = 0xffffffffu;
    s->level_in = 0;
    brcmstb_l2_update(s);
}

static void brcmstb_l2_realize(DeviceState *dev, Error **errp)
{
    BrcmstbL2State *s = BRCMSTB_L2(dev);
    const BrcmstbL2Class *k = BRCMSTB_L2_GET_CLASS(s);

    memory_region_init_io(&s->iomem, OBJECT(s), &brcmstb_l2_ops, s,
                          object_get_typename(OBJECT(s)), k->off.size);
    sysbus_init_mmio(SYS_BUS_DEVICE(dev), &s->iomem);
    sysbus_init_irq(SYS_BUS_DEVICE(dev), &s->parent_irq);
    qdev_init_gpio_in(dev, brcmstb_l2_set_irq, BRCMSTB_L2_NUM_IRQS);
}

static const VMStateDescription vmstate_brcmstb_l2 = {
    .name = TYPE_BRCMSTB_L2,
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32(stat, BrcmstbL2State),
        VMSTATE_UINT32(mask, BrcmstbL2State),
        VMSTATE_UINT32(level_in, BrcmstbL2State),
        VMSTATE_END_OF_LIST()
    }
};

static void brcmstb_l2_class_init(ObjectClass *oc, void *data)
{
    DeviceClass *dc = DEVICE_CLASS(oc);
    BrcmstbL2Class *k = BRCMSTB_L2_CLASS(oc);

    k->off = (struct BrcmstbL2Offsets) {
        .stat = 0x00,
        .set = 0x04,
        .clear = 0x08,
        .mask_status = 0x0c,
        .mask_set = 0x10,
        .mask_clear = 0x14,
        .size = 0x30,
    };
    dc->realize = brcmstb_l2_realize;
    dc->vmsd = &vmstate_brcmstb_l2;
    device_class_set_legacy_reset(dc, brcmstb_l2_reset);
}

static void brcmstb_l2_7271_class_init(ObjectClass *oc, void *data)
{
    BrcmstbL2Class *k = BRCMSTB_L2_CLASS(oc);

    k->off = (struct BrcmstbL2Offsets) {
        .stat = 0x00,
        .set = BRCMSTB_L2_NO_REG,
        .clear = 0x04,
        .mask_status = 0x08,
        .mask_set = 0x0c,
        .mask_clear = BRCMSTB_L2_NO_REG,
        .size = 0x10,
    };
}

static const TypeInfo brcmstb_l2_types[] = {
    {
        .name          = TYPE_BRCMSTB_L2,
        .parent        = TYPE_SYS_BUS_DEVICE,
        .instance_size = sizeof(BrcmstbL2State),
        .class_size    = sizeof(BrcmstbL2Class),
        .class_init    = brcmstb_l2_class_init,
    }, {
        .name          = TYPE_BRCMSTB_L2_7271,
        .parent        = TYPE_BRCMSTB_L2,
        .class_init    = brcmstb_l2_7271_class_init,
    },
};

DEFINE_TYPES(brcmstb_l2_types)
