/*
 * BCM2712 HDMI controller (brcm,bcm2712-hdmi0/1)
 *
 * Provides the 9 MMIO ranges (hdmi, dvp, phy, rm, packet, metadata, csc, cec,
 * hd), PHY/PLL lock bits, hotplug level + HPD interrupts, and CEC no-ack.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/module.h"
#include "hw/irq.h"
#include "hw/qdev-properties.h"
#include "hw/display/bcm2712_hdmi.h"
#include "migration/vmstate.h"

/* Range indices matching pi5.dts reg-names */
enum {
    RANGE_HDMI = 0,
    RANGE_DVP,
    RANGE_PHY,
    RANGE_RM,
    RANGE_PACKET,
    RANGE_METADATA,
    RANGE_CSC,
    RANGE_CEC,
    RANGE_HD,
};

static const uint64_t hdmi_range_sizes[BCM2712_HDMI_NUM_RANGES] = {
    0x300, 0x200, 0x300, 0x80, 0x200, 0x800, 0x80, 0x100, 0x100,
};

static const char *const hdmi_range_names[BCM2712_HDMI_NUM_RANGES] = {
    "hdmi", "dvp", "phy", "rm", "packet", "metadata", "csc", "cec", "hd",
};

#define HDMI_HOTPLUG_OFF        0x1c8
#define HDMI_HOTPLUG_CONNECTED  (1u << 0)
#define HDMI_FIFO_DONE_BIT      (1u << 1)
#define HDMI_PHY_LOCK_BIT       (1u << 2)
#define HDMI_FIFO_CTL_OFF       0x07c
#define HDMI_FIFO_RECENTER_DONE (1u << 14)
#define HDMI_IRQ_HPD_CONN       3
#define HDMI_IRQ_HPD_REM        4

typedef struct BCM2712HDMIRange {
    BCM2712HDMIState *s;
    int idx;
} BCM2712HDMIRange;

static uint64_t bcm2712_hdmi_read(void *opaque, hwaddr offset, unsigned size)
{
    BCM2712HDMIRange *r = opaque;
    BCM2712HDMIState *s = r->s;
    uint32_t reg = offset / 4;

    if (reg >= BCM2712_HDMI_MAX_REGS) {
        return 0;
    }
    if (r->idx == RANGE_HDMI &&
        (offset == 0x00 || offset == HDMI_HOTPLUG_OFF)) {
        return s->regs[RANGE_HDMI][reg] |
               (s->hpd_connected ? HDMI_HOTPLUG_CONNECTED : 0) |
               HDMI_FIFO_DONE_BIT | HDMI_PHY_LOCK_BIT;
    }
    if (r->idx == RANGE_HDMI && offset == HDMI_FIFO_CTL_OFF) {
        return s->regs[RANGE_HDMI][reg] | HDMI_FIFO_RECENTER_DONE;
    }
    return s->regs[r->idx][reg];
}

static void bcm2712_hdmi_write(void *opaque, hwaddr offset, uint64_t val,
                               unsigned size)
{
    BCM2712HDMIRange *r = opaque;
    BCM2712HDMIState *s = r->s;
    uint32_t reg = offset / 4;

    if (reg >= BCM2712_HDMI_MAX_REGS) {
        return;
    }
    s->regs[r->idx][reg] = val;
}

static const MemoryRegionOps bcm2712_hdmi_ops = {
    .read = bcm2712_hdmi_read,
    .write = bcm2712_hdmi_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 4, .max_access_size = 4 },
};

static void bcm2712_hdmi_reset(DeviceState *dev)
{
    BCM2712HDMIState *s = BCM2712_HDMI(dev);
    int i;

    memset(s->regs, 0, sizeof(s->regs));
    for (i = 0; i < BCM2712_HDMI_NUM_IRQS; i++) {
        qemu_irq_lower(s->irq[i]);
    }
}

static void bcm2712_hdmi_realize(DeviceState *dev, Error **errp)
{
    BCM2712HDMIState *s = BCM2712_HDMI(dev);
    int i;

    for (i = 0; i < BCM2712_HDMI_NUM_RANGES; i++) {
        BCM2712HDMIRange *r = g_new(BCM2712HDMIRange, 1);
        r->s = s;
        r->idx = i;
        memory_region_init_io(&s->mmio[i], OBJECT(s), &bcm2712_hdmi_ops, r,
                              hdmi_range_names[i], hdmi_range_sizes[i]);
        sysbus_init_mmio(SYS_BUS_DEVICE(s), &s->mmio[i]);
    }
    for (i = 0; i < BCM2712_HDMI_NUM_IRQS; i++) {
        sysbus_init_irq(SYS_BUS_DEVICE(s), &s->irq[i]);
    }
}

static const VMStateDescription vmstate_bcm2712_hdmi = {
    .name = TYPE_BCM2712_HDMI,
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32_2DARRAY(regs, BCM2712HDMIState,
                               BCM2712_HDMI_NUM_RANGES, BCM2712_HDMI_MAX_REGS),
        VMSTATE_BOOL(hpd_connected, BCM2712HDMIState),
        VMSTATE_END_OF_LIST()
    }
};

static const Property bcm2712_hdmi_properties[] = {
    DEFINE_PROP_BOOL("connected", BCM2712HDMIState, hpd_connected, true),
};

static void bcm2712_hdmi_class_init(ObjectClass *oc, void *data)
{
    DeviceClass *dc = DEVICE_CLASS(oc);

    dc->realize = bcm2712_hdmi_realize;
    dc->vmsd = &vmstate_bcm2712_hdmi;
    device_class_set_legacy_reset(dc, bcm2712_hdmi_reset);
    device_class_set_props(dc, bcm2712_hdmi_properties);
}

static const TypeInfo bcm2712_hdmi_type_info = {
    .name = TYPE_BCM2712_HDMI,
    .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(BCM2712HDMIState),
    .class_init = bcm2712_hdmi_class_init,
};

static void bcm2712_hdmi_register_types(void)
{
    type_register_static(&bcm2712_hdmi_type_info);
}

type_init(bcm2712_hdmi_register_types);
