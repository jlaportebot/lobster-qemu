/*
 * BCM2712 (Raspberry Pi 5) Display Pipeline wiring
 *
 * Instantiates and maps the L2 interrupt controllers, BSC DDC I2C controllers
 * (+ i2c-ddc EDID on HDMI-0), PixelValve 0/1, MOP/MOPLET, HVS gen-6, and
 * HDMI 0/1 at the exact offsets and IRQs from pi5.dts.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qapi/error.h"
#include "hw/qdev-core.h"
#include "hw/sysbus.h"
#include "hw/i2c/i2c.h"
#include "hw/display/i2c-ddc.h"
#include "hw/intc/brcmstb_l2.h"
#include "hw/i2c/brcmstb_i2c.h"
#include "hw/display/bcm2712_hvs.h"
#include "hw/display/bcm2712_pixelvalve.h"
#include "hw/display/bcm2712_hdmi.h"
#include "hw/arm/bcm2712_peripherals.h"

/* Offsets relative to BCM2712 peri_mr (0x107c000000) from pi5.dts */
#define PV0_OFF       0x0410000
#define PV1_OFF       0x0411000
#define MOP_OFF       0x0500000
#define MOPLET_OFF    0x0501000
#define L2_DISP_OFF   0x0502000
#define HVS_OFF       0x0580000
#define DVP_OFF       0x0700000
#define I2C_DDC0_OFF  0x1508200
#define I2C_DDC1_OFF  0x1508280
#define L2_I2C_OFF    0x1508380
#define L2_HDMI_OFF   0x1508400

/* GIC SPI numbers from pi5.dts */
#define SPI_L2_DISP   0x61
#define SPI_PV0       0x65
#define SPI_PV1       0x6e
#define SPI_L2_I2C    0xf2
#define SPI_L2_HDMI   0xf4

static const hwaddr hdmi0_bases[BCM2712_HDMI_NUM_RANGES] = {
    0x0701400, 0x0701000, 0x0701d00, 0x0702000, 0x0703800,
    0x0704000, 0x0700100, 0x1510800, 0x0720000,
};

static const hwaddr hdmi1_bases[BCM2712_HDMI_NUM_RANGES] = {
    0x0706400, 0x0706000, 0x0706d00, 0x0707000, 0x0708800,
    0x0709000, 0x0700180, 0x1511000, 0x0720000,
};

static uint32_t dvp_regs[4];

static uint64_t bcm2711_dvp_read(void *opaque, hwaddr offset, unsigned size)
{
    return offset < 0x10 ? dvp_regs[offset / 4] : 0;
}

static void bcm2711_dvp_write(void *opaque, hwaddr offset, uint64_t val,
                              unsigned size)
{
    if (offset < 0x10) {
        dvp_regs[offset / 4] = val;
    }
}

static const MemoryRegionOps bcm2711_dvp_ops = {
    .read = bcm2711_dvp_read,
    .write = bcm2711_dvp_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 4, .max_access_size = 4 },
};

static void map_dvp(MemoryRegion *peri)
{
    MemoryRegion *mr = g_new0(MemoryRegion, 1);

    memory_region_init_io(mr, NULL, &bcm2711_dvp_ops, NULL,
                          "brcm2711-dvp", 0x10);
    memory_region_add_subregion_overlap(peri, DVP_OFF, mr, 1);
}

static SysBusDevice *map_disp_dev(MemoryRegion *peri, const char *type,
                                  hwaddr off, Error **errp)
{
    DeviceState *dev = qdev_new(type);
    SysBusDevice *sbd = SYS_BUS_DEVICE(dev);

    if (!sysbus_realize_and_unref(sbd, errp)) {
        return NULL;
    }
    memory_region_add_subregion_overlap(peri, off,
                                        sysbus_mmio_get_region(sbd, 0), 1);
    return sbd;
}

static bool map_hdmi(MemoryRegion *peri, SysBusDevice *l2_hdmi,
                     const hwaddr *bases, const int *irqs, bool connected,
                     Error **errp)
{
    DeviceState *dev = qdev_new(TYPE_BCM2712_HDMI);
    SysBusDevice *sbd = SYS_BUS_DEVICE(dev);
    int i;

    qdev_prop_set_bit(dev, "connected", connected);
    if (!sysbus_realize_and_unref(sbd, errp)) {
        return false;
    }
    for (i = 0; i < BCM2712_HDMI_NUM_RANGES; i++) {
        memory_region_add_subregion_overlap(peri, bases[i],
                                            sysbus_mmio_get_region(sbd, i), 1);
    }
    for (i = 0; i < BCM2712_HDMI_NUM_IRQS; i++) {
        sysbus_connect_irq(sbd, i, qdev_get_gpio_in(DEVICE(l2_hdmi), irqs[i]));
    }
    return true;
}

bool bcm2712_display_realize(BCMSocPeripheralBaseState *s_base,
                             DeviceState *gic, MemoryRegion *hvs_dma_mr,
                             Error **errp)
{
    static const int h0_irqs[BCM2712_HDMI_NUM_IRQS] = { 1, 2, 3, 7, 8 };
    static const int h1_irqs[BCM2712_HDMI_NUM_IRQS] = { 11, 12, 13, 14, 15 };
    MemoryRegion *peri = &s_base->peri_mr;
    SysBusDevice *l2_disp, *l2_i2c, *l2_hdmi;
    SysBusDevice *i2c0, *i2c1, *hvs, *pv0, *pv1, *mop, *moplet;
    I2CBus *ddc0_bus;

    l2_disp = map_disp_dev(peri, TYPE_BRCMSTB_L2, L2_DISP_OFF, errp);
    l2_i2c = map_disp_dev(peri, TYPE_BRCMSTB_L2_7271, L2_I2C_OFF, errp);
    l2_hdmi = map_disp_dev(peri, TYPE_BRCMSTB_L2_7271, L2_HDMI_OFF, errp);
    if (!l2_disp || !l2_i2c || !l2_hdmi) {
        return false;
    }
    if (gic) {
        sysbus_connect_irq(l2_disp, 0, qdev_get_gpio_in(gic, SPI_L2_DISP));
        sysbus_connect_irq(l2_i2c, 0, qdev_get_gpio_in(gic, SPI_L2_I2C));
        sysbus_connect_irq(l2_hdmi, 0, qdev_get_gpio_in(gic, SPI_L2_HDMI));
    }

    i2c0 = map_disp_dev(peri, TYPE_BRCMSTB_I2C, I2C_DDC0_OFF, errp);
    i2c1 = map_disp_dev(peri, TYPE_BRCMSTB_I2C, I2C_DDC1_OFF, errp);
    if (!i2c0 || !i2c1) {
        return false;
    }
    sysbus_connect_irq(i2c0, 0, qdev_get_gpio_in(DEVICE(l2_i2c), 1));
    sysbus_connect_irq(i2c1, 0, qdev_get_gpio_in(DEVICE(l2_i2c), 2));

    ddc0_bus = brcmstb_i2c_get_bus(BRCMSTB_I2C(i2c0));
    i2c_slave_create_simple(ddc0_bus, TYPE_I2CDDC, 0x50);

    pv0 = map_disp_dev(peri, TYPE_BCM2712_PIXELVALVE, PV0_OFF, errp);
    pv1 = map_disp_dev(peri, TYPE_BCM2712_PIXELVALVE, PV1_OFF, errp);
    mop = map_disp_dev(peri, "bcm2712-mop", MOP_OFF, errp);
    moplet = map_disp_dev(peri, "bcm2712-moplet", MOPLET_OFF, errp);
    {
        DeviceState *hvs_dev = qdev_new(TYPE_BCM2712_HVS);
        hvs_dev->id = g_strdup("bcm2712-hvs");
        hvs = SYS_BUS_DEVICE(hvs_dev);
        if (hvs_dma_mr) {
            object_property_set_link(OBJECT(hvs_dev), "dma-mr",
                                     OBJECT(hvs_dma_mr), &error_abort);
        }
        if (!sysbus_realize_and_unref(hvs, errp)) {
            return false;
        }
        if (!BCM2712_PERIPHERALS(s_base)->lobster_compat) {
            qemu_console_make_default(BCM2712_HVS(hvs_dev)->con);
        }
        memory_region_add_subregion_overlap(peri, HVS_OFF,
                                            sysbus_mmio_get_region(hvs, 0), 1);
    }
    if (!pv0 || !pv1 || !mop || !moplet || !hvs) {
        return false;
    }
    if (gic) {
        sysbus_connect_irq(pv0, 0, qdev_get_gpio_in(gic, SPI_PV0));
        sysbus_connect_irq(pv1, 0, qdev_get_gpio_in(gic, SPI_PV1));
    }
    sysbus_connect_irq(mop, 0, qdev_get_gpio_in(DEVICE(l2_disp), 1));
    sysbus_connect_irq(moplet, 0, qdev_get_gpio_in(DEVICE(l2_disp), 0));
    sysbus_connect_irq(hvs, 0, qdev_get_gpio_in(DEVICE(l2_disp), 2));
    sysbus_connect_irq(hvs, 1, qdev_get_gpio_in(DEVICE(l2_disp), 9));
    sysbus_connect_irq(hvs, 2, qdev_get_gpio_in(DEVICE(l2_disp), 16));

    map_dvp(peri);
    return map_hdmi(peri, l2_hdmi, hdmi0_bases, h0_irqs, true, errp) &&
           map_hdmi(peri, l2_hdmi, hdmi1_bases, h1_irqs, false, errp);
}
