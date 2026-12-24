/*
 * BCM2712 MIP, the MSI-X interrupt peripheral (brcm,bcm2712-mip), as
 * drivers/irqchip/irq-bcm2712-mip.c programs it
 *
 * A write of a vector number to INT_RAISE (which is what an endpoint's MSI-X
 * message is, once the PCIe inbound window has brought it here) pulses that
 * vector's line to the GIC.  A vector masked for the host waits until it is
 * unmasked.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/log.h"
#include "qemu/module.h"
#include "qapi/error.h"
#include "hw/irq.h"
#include "hw/pci/msi.h"
#include "hw/qdev-properties.h"
#include "hw/intc/bcm2712_mip.h"
#include "migration/vmstate.h"

#define MIP_INT_RAISE        0x00
#define MIP_INT_CLEAR        0x10
#define MIP_INT_MASKL_HOST   0x40
#define MIP_INT_MASKH_HOST   0x50
#define MIP_INT_STATUSL_HOST 0x80
#define MIP_INT_STATUSH_HOST 0x90

static void bcm2712_mip_deliver(BCM2712MIPState *s)
{
    uint64_t ready = s->pending & ~s->mask;

    s->pending &= ~ready;
    while (ready) {
        int vector = ctz64(ready);

        ready &= ready - 1;
        qemu_irq_pulse(s->out[vector]);
    }
}

static bool bcm2712_mip_vector_ok(BCM2712MIPState *s, uint64_t vector)
{
    if (vector >= s->first_vector &&
        vector - s->first_vector < s->num_vectors) {
        return true;
    }
    qemu_log_mask(LOG_GUEST_ERROR, "bcm2712-mip: no vector %" PRIu64 "\n",
                  vector);
    return false;
}

static uint64_t bcm2712_mip_read(void *opaque, hwaddr offset, unsigned size)
{
    BCM2712MIPState *s = opaque;

    switch (offset) {
    case MIP_INT_STATUSL_HOST:
        return (uint32_t)s->pending;
    case MIP_INT_STATUSH_HOST:
        return s->pending >> 32;
    case MIP_INT_MASKL_HOST:
        return (uint32_t)s->mask;
    case MIP_INT_MASKH_HOST:
        return s->mask >> 32;
    default:
        return s->regs[offset / 4];
    }
}

static void bcm2712_mip_write(void *opaque, hwaddr offset, uint64_t value,
                              unsigned size)
{
    BCM2712MIPState *s = opaque;

    switch (offset) {
    case MIP_INT_RAISE:
        if (bcm2712_mip_vector_ok(s, value)) {
            s->pending |= 1ULL << value;
        }
        break;
    case MIP_INT_CLEAR:
        if (bcm2712_mip_vector_ok(s, value)) {
            s->pending &= ~(1ULL << value);
        }
        break;
    case MIP_INT_MASKL_HOST:
        s->mask = deposit64(s->mask, 0, 32, value);
        break;
    case MIP_INT_MASKH_HOST:
        s->mask = deposit64(s->mask, 32, 32, value);
        break;
    default:
        /* edge/level configuration and the VPU's masks: nothing acts */
        s->regs[offset / 4] = value;
        break;
    }
    bcm2712_mip_deliver(s);
}

static const MemoryRegionOps bcm2712_mip_ops = {
    .read = bcm2712_mip_read,
    .write = bcm2712_mip_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 4, .max_access_size = 4 },
};

static void bcm2712_mip_reset(DeviceState *dev)
{
    BCM2712MIPState *s = BCM2712_MIP(dev);

    memset(s->regs, 0, sizeof(s->regs));
    s->pending = 0;
    s->mask = UINT64_MAX;
}

static void bcm2712_mip_realize(DeviceState *dev, Error **errp)
{
    BCM2712MIPState *s = BCM2712_MIP(dev);

    if (s->first_vector > BCM2712_MIP_VECTORS ||
        s->num_vectors > BCM2712_MIP_VECTORS - s->first_vector) {
        error_setg(errp, "bcm2712-mip: at most %d vectors",
                   BCM2712_MIP_VECTORS);
        return;
    }
    /* an MSI-X message raises its interrupt: devices may use MSI-X */
    msi_nonbroken = true;
}

static void bcm2712_mip_init(Object *obj)
{
    BCM2712MIPState *s = BCM2712_MIP(obj);

    memory_region_init_io(&s->iomem, obj, &bcm2712_mip_ops, s,
                          TYPE_BCM2712_MIP, BCM2712_MIP_REGS_SIZE);
    sysbus_init_mmio(SYS_BUS_DEVICE(obj), &s->iomem);
    qdev_init_gpio_out(DEVICE(obj), s->out, BCM2712_MIP_VECTORS);
}

static const VMStateDescription vmstate_bcm2712_mip = {
    .name = TYPE_BCM2712_MIP,
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT64(pending, BCM2712MIPState),
        VMSTATE_UINT64(mask, BCM2712MIPState),
        VMSTATE_UINT32_ARRAY(regs, BCM2712MIPState,
                             BCM2712_MIP_REGS_SIZE / 4),
        VMSTATE_END_OF_LIST()
    }
};

static const Property bcm2712_mip_properties[] = {
    DEFINE_PROP_UINT32("first-vector", BCM2712MIPState, first_vector, 0),
    DEFINE_PROP_UINT32("num-vectors", BCM2712MIPState, num_vectors,
                       BCM2712_MIP_VECTORS),
};

static void bcm2712_mip_class_init(ObjectClass *oc, void *data)
{
    DeviceClass *dc = DEVICE_CLASS(oc);

    dc->realize = bcm2712_mip_realize;
    dc->vmsd = &vmstate_bcm2712_mip;
    device_class_set_legacy_reset(dc, bcm2712_mip_reset);
    device_class_set_props(dc, bcm2712_mip_properties);
}

static const TypeInfo bcm2712_mip_types[] = {
    {
        .name          = TYPE_BCM2712_MIP,
        .parent        = TYPE_SYS_BUS_DEVICE,
        .instance_size = sizeof(BCM2712MIPState),
        .instance_init = bcm2712_mip_init,
        .class_init    = bcm2712_mip_class_init,
    },
};

DEFINE_TYPES(bcm2712_mip_types)
