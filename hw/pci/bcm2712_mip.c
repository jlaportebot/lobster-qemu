/*
 * BCM2712 MIP MSI Controller - minimal implementation
 *
 * Provides a simple MSI controller with configurable SPI base
 * and GPIO outputs to the GIC.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qapi/error.h"
#include "hw/sysbus.h"
#include "hw/irq.h"
#include "hw/qdev-properties.h"
#include "qemu/module.h"
#include "qemu/log.h"
#include "hw/arm/bcm2712_mip_msi.h"
#include "migration/vmstate.h"

/*
 * Registers as named by drivers/irqchip/irq-bcm2712-mip.c.  They only hold
 * what was written: raising an MSI through them is not modelled yet.
 */
#define MIP_INT_RAISE 0x00

static uint64_t bcm2712_mip_msi_read(void *opaque, hwaddr offset,
                                     unsigned size)
{
    BCM2712MIPMSIState *s = opaque;

    return s->regs[offset / sizeof(uint32_t)];
}

static void bcm2712_mip_msi_write(void *opaque, hwaddr offset,
                                  uint64_t value, unsigned size)
{
    BCM2712MIPMSIState *s = opaque;

    if (offset == MIP_INT_RAISE) {
        qemu_log_mask(LOG_UNIMP, "bcm2712-mip: raising an MSI "
                      "(0x%" PRIx64 ") is not implemented\n", value);
    }
    s->regs[offset / sizeof(uint32_t)] = value;
}

static const MemoryRegionOps bcm2712_mip_msi_ops = {
    .read = bcm2712_mip_msi_read,
    .write = bcm2712_mip_msi_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = {
        .min_access_size = 4,
        .max_access_size = 4,
    },
};

static void bcm2712_mip_msi_init(Object *obj)
{
    BCM2712MIPMSIState *s = BCM2712_MIP_MSI(obj);

    memory_region_init_io(&s->mmio, obj, &bcm2712_mip_msi_ops,
                          s, "bcm2712-mip-msi", BCM2712_MIP_MSI_REGS_SIZE);
    sysbus_init_mmio(SYS_BUS_DEVICE(obj), &s->mmio);
}

static void bcm2712_mip_msi_realize(DeviceState *dev, Error **errp)
{
    /* Initialize GPIO outputs to GIC */
    qemu_irq *irqs = g_new0(qemu_irq, 64);
    qdev_init_gpio_out(dev, irqs, 64);
}

/* The registers read as zero until the driver programs them */
static void bcm2712_mip_msi_reset(DeviceState *dev)
{
    BCM2712MIPMSIState *s = BCM2712_MIP_MSI(dev);

    memset(s->regs, 0, sizeof(s->regs));
}

static const VMStateDescription vmstate_bcm2712_mip_msi = {
    .name = TYPE_BCM2712_MIP_MSI,
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32_ARRAY(regs, BCM2712MIPMSIState,
                             BCM2712_MIP_MSI_REGS_SIZE / sizeof(uint32_t)),
        VMSTATE_END_OF_LIST()
    }
};

static const Property bcm2712_mip_msi_props[] = {
    DEFINE_PROP_UINT32("spi-base", BCM2712MIPMSIState, spi_base, 0),
    DEFINE_PROP_UINT32("num-spis", BCM2712MIPMSIState, numSpi, 64),
    DEFINE_PROP_UINT32("spi-offset", BCM2712MIPMSIState, spi_offset, 0),
    DEFINE_PROP_UINT32("pci-addr", BCM2712MIPMSIState, pci_addr, 0),
};

static void bcm2712_mip_msi_class_init(ObjectClass *oc, void *data)
{
    DeviceClass *dc = DEVICE_CLASS(oc);
    dc->realize = bcm2712_mip_msi_realize;
    dc->vmsd = &vmstate_bcm2712_mip_msi;
    device_class_set_legacy_reset(dc, bcm2712_mip_msi_reset);
    device_class_set_props(dc, bcm2712_mip_msi_props);
}

static const TypeInfo bcm2712_mip_msi_type = {
    .name           = TYPE_BCM2712_MIP_MSI,
    .parent         = TYPE_SYS_BUS_DEVICE,
    .instance_size  = sizeof(BCM2712MIPMSIState),
    .instance_init  = bcm2712_mip_msi_init,
    .class_init     = bcm2712_mip_msi_class_init,
};

static void bcm2712_mip_msi_register_types(void)
{
    type_register_static(&bcm2712_mip_msi_type);
}

type_init(bcm2712_mip_msi_register_types);
