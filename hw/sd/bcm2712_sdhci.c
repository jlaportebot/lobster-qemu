/*
 * BCM2712 SD/SDIO host controller (brcm,bcm2712-sdhci)
 *
 * MMIO 0 is the "host" block: a standard SDHCI, followed by the command
 * queueing engine at 0x200, which is not modelled (reads zero).  MMIO 1 is the
 * "cfg" block; the registers Linux (drivers/mmc/host/sdhci-brcmstb.c) uses are
 * held but have no effect: card presence comes from the SD bus, and the pin
 * mux, 50 MHz strap and queueing clock have nothing to act on here.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qapi/error.h"
#include "qemu/log.h"
#include "qemu/module.h"
#include "hw/irq.h"
#include "hw/qdev-properties.h"
#include "hw/registerfields.h"
#include "hw/sd/bcm2712_sdhci.h"
#include "migration/vmstate.h"
#include "sdhci-internal.h"

#define SDIO_CFG_CTRL           0x00
#define SDIO_CFG_SD_PIN_SEL     0x44
#define SDIO_CFG_CQ_CAPABILITY  0x4c
#define SDIO_CFG_MAX_50MHZ_MODE 0x1ac

/* clk-emmc2 of the device tree; the driver takes the base clock from here */
#define BCM2712_SDHCI_BASE_CLOCK_MHZ 200
/* Not read from silicon: any non-zero value the 6 bit field can hold works */
#define BCM2712_SDHCI_TIMEOUT_CLOCK_MHZ 50
#define BCM2712_SDHCI_SPEC_VERSION 3

static uint64_t bcm2712_sdhci_capareg(void)
{
    uint64_t cap = 0;

    cap = FIELD_DP64(cap, SDHC_CAPAB, TOCLKFREQ,
                     BCM2712_SDHCI_TIMEOUT_CLOCK_MHZ);
    cap = FIELD_DP64(cap, SDHC_CAPAB, TOUNIT, 1); /* MHz */
    cap = FIELD_DP64(cap, SDHC_CAPAB, BASECLKFREQ,
                     BCM2712_SDHCI_BASE_CLOCK_MHZ);
    cap = FIELD_DP64(cap, SDHC_CAPAB, MAXBLOCKLENGTH, 1); /* 1024 bytes */
    cap = FIELD_DP64(cap, SDHC_CAPAB, ADMA2, 1);
    cap = FIELD_DP64(cap, SDHC_CAPAB, HIGHSPEED, 1);
    cap = FIELD_DP64(cap, SDHC_CAPAB, SDMA, 1);
    cap = FIELD_DP64(cap, SDHC_CAPAB, SUSPRESUME, 1);
    cap = FIELD_DP64(cap, SDHC_CAPAB, V33, 1);
    cap = FIELD_DP64(cap, SDHC_CAPAB, V18, 1);
    cap = FIELD_DP64(cap, SDHC_CAPAB, BUS64BIT, 1);
    return cap;
}

static uint32_t *bcm2712_sdhci_cfg_reg(BCM2712SDHCIState *s, hwaddr offset)
{
    switch (offset) {
    case SDIO_CFG_CTRL:
        return &s->ctrl;
    case SDIO_CFG_SD_PIN_SEL:
        return &s->sd_pin_sel;
    case SDIO_CFG_CQ_CAPABILITY:
        return &s->cq_capability;
    case SDIO_CFG_MAX_50MHZ_MODE:
        return &s->max_50mhz_mode;
    default:
        return NULL;
    }
}

static uint64_t bcm2712_sdhci_cfg_read(void *opaque, hwaddr offset,
                                       unsigned size)
{
    uint32_t *reg = bcm2712_sdhci_cfg_reg(opaque, offset);

    if (!reg) {
        qemu_log_mask(LOG_UNIMP, "%s: unimplemented offset 0x%" HWADDR_PRIx
                      "\n", __func__, offset);
        return 0;
    }
    return *reg;
}

static void bcm2712_sdhci_cfg_write(void *opaque, hwaddr offset,
                                    uint64_t value, unsigned size)
{
    uint32_t *reg = bcm2712_sdhci_cfg_reg(opaque, offset);

    if (!reg) {
        qemu_log_mask(LOG_UNIMP, "%s: unimplemented offset 0x%" HWADDR_PRIx
                      "\n", __func__, offset);
        return;
    }
    *reg = value;
}

static const MemoryRegionOps bcm2712_sdhci_cfg_ops = {
    .read = bcm2712_sdhci_cfg_read,
    .write = bcm2712_sdhci_cfg_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 4, .max_access_size = 4 },
};

static void bcm2712_sdhci_reset(DeviceState *dev)
{
    BCM2712SDHCIState *s = BCM2712_SDHCI(dev);

    s->ctrl = 0;
    s->sd_pin_sel = 0;
    s->cq_capability = 0;
    s->max_50mhz_mode = 0;
}

static void bcm2712_sdhci_init(Object *obj)
{
    BCM2712SDHCIState *s = BCM2712_SDHCI(obj);

    object_initialize_child(obj, "sdhci", &s->sdhci, TYPE_SYSBUS_SDHCI);
    object_property_add_alias(obj, "sd-bus", OBJECT(&s->sdhci), "sd-bus");
}

static void bcm2712_sdhci_realize(DeviceState *dev, Error **errp)
{
    BCM2712SDHCIState *s = BCM2712_SDHCI(dev);
    SysBusDevice *sbd = SYS_BUS_DEVICE(dev);
    SysBusDevice *host = SYS_BUS_DEVICE(&s->sdhci);

    qdev_prop_set_uint8(DEVICE(host), "sd-spec-version",
                        BCM2712_SDHCI_SPEC_VERSION);
    qdev_prop_set_uint64(DEVICE(host), "capareg", bcm2712_sdhci_capareg());
    /* Its card holds a whole system: never stall the machine on the disk */
    qdev_prop_set_bit(DEVICE(host), "x-async-dma", true);
    if (!sysbus_realize(host, errp)) {
        return;
    }
    qdev_pass_gpios(DEVICE(host), dev, SYSBUS_DEVICE_GPIO_IRQ);
    qdev_pass_gpios(DEVICE(host), dev, "card-inserted");

    memory_region_init(&s->host, OBJECT(s), "bcm2712-sdhci-host",
                       BCM2712_SDHCI_HOST_SIZE);
    memory_region_add_subregion(&s->host, 0, sysbus_mmio_get_region(host, 0));
    sysbus_init_mmio(sbd, &s->host);

    memory_region_init_io(&s->cfg, OBJECT(s), &bcm2712_sdhci_cfg_ops, s,
                          "bcm2712-sdhci-cfg", BCM2712_SDHCI_CFG_SIZE);
    sysbus_init_mmio(sbd, &s->cfg);
}

static const VMStateDescription vmstate_bcm2712_sdhci = {
    .name = TYPE_BCM2712_SDHCI,
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32(ctrl, BCM2712SDHCIState),
        VMSTATE_UINT32(sd_pin_sel, BCM2712SDHCIState),
        VMSTATE_UINT32(cq_capability, BCM2712SDHCIState),
        VMSTATE_UINT32(max_50mhz_mode, BCM2712SDHCIState),
        VMSTATE_END_OF_LIST()
    }
};

static void bcm2712_sdhci_class_init(ObjectClass *oc, void *data)
{
    DeviceClass *dc = DEVICE_CLASS(oc);

    dc->realize = bcm2712_sdhci_realize;
    dc->vmsd = &vmstate_bcm2712_sdhci;
    device_class_set_legacy_reset(dc, bcm2712_sdhci_reset);
}

static const TypeInfo bcm2712_sdhci_types[] = {
    {
        .name          = TYPE_BCM2712_SDHCI,
        .parent        = TYPE_SYS_BUS_DEVICE,
        .instance_size = sizeof(BCM2712SDHCIState),
        .instance_init = bcm2712_sdhci_init,
        .class_init    = bcm2712_sdhci_class_init,
    },
};

DEFINE_TYPES(bcm2712_sdhci_types)
