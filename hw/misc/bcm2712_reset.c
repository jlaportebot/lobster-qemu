/*
 * BCM2712 software reset controller (brcm,brcmstb-reset)
 *
 * Banks of write-1-to-assert, write-1-to-deassert and status registers
 * (Linux drivers/reset/reset-brcmstb.c).  Each line is a GPIO output; those
 * of blocks that are not modelled are left unconnected.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/log.h"
#include "qemu/module.h"
#include "hw/irq.h"
#include "hw/misc/bcm2712_reset.h"
#include "migration/vmstate.h"

#define SW_INIT_SET    0x0
#define SW_INIT_CLEAR  0x4
#define SW_INIT_STATUS 0x8

static void bcm2712_reset_update(BCM2712ResetState *s, int bank, uint32_t value)
{
    uint32_t changed = s->asserted[bank] ^ value;

    s->asserted[bank] = value;
    for (int i = 0; i < 32; i++) {
        if (changed & (1u << i)) {
            qemu_set_irq(s->lines[bank * 32 + i], !!(value & (1u << i)));
        }
    }
}

static uint64_t bcm2712_reset_read(void *opaque, hwaddr offset, unsigned size)
{
    BCM2712ResetState *s = opaque;

    if (offset % BCM2712_RESET_BANK_SIZE == SW_INIT_STATUS) {
        return s->asserted[offset / BCM2712_RESET_BANK_SIZE];
    }
    return 0;
}

static void bcm2712_reset_write(void *opaque, hwaddr offset, uint64_t value,
                                unsigned size)
{
    BCM2712ResetState *s = opaque;
    int bank = offset / BCM2712_RESET_BANK_SIZE;

    switch (offset % BCM2712_RESET_BANK_SIZE) {
    case SW_INIT_SET:
        bcm2712_reset_update(s, bank, s->asserted[bank] | value);
        break;
    case SW_INIT_CLEAR:
        bcm2712_reset_update(s, bank, s->asserted[bank] & ~value);
        break;
    default:
        qemu_log_mask(LOG_GUEST_ERROR, "bcm2712-reset: write to read-only "
                      "offset 0x%" HWADDR_PRIx "\n", offset);
        break;
    }
}

static const MemoryRegionOps bcm2712_reset_ops = {
    .read = bcm2712_reset_read,
    .write = bcm2712_reset_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 4, .max_access_size = 4 },
};

static void bcm2712_reset_reset(DeviceState *dev)
{
    BCM2712ResetState *s = BCM2712_RESET(dev);

    for (int bank = 0; bank < BCM2712_RESET_BANKS; bank++) {
        bcm2712_reset_update(s, bank, 0);
    }
}

static void bcm2712_reset_init(Object *obj)
{
    BCM2712ResetState *s = BCM2712_RESET(obj);

    memory_region_init_io(&s->iomem, obj, &bcm2712_reset_ops, s,
                          TYPE_BCM2712_RESET,
                          BCM2712_RESET_BANKS * BCM2712_RESET_BANK_SIZE);
    sysbus_init_mmio(SYS_BUS_DEVICE(obj), &s->iomem);
    qdev_init_gpio_out(DEVICE(obj), s->lines, BCM2712_RESET_LINES);
}

static const VMStateDescription vmstate_bcm2712_reset = {
    .name = TYPE_BCM2712_RESET,
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32_ARRAY(asserted, BCM2712ResetState, BCM2712_RESET_BANKS),
        VMSTATE_END_OF_LIST()
    }
};

static void bcm2712_reset_class_init(ObjectClass *oc, void *data)
{
    DeviceClass *dc = DEVICE_CLASS(oc);

    dc->vmsd = &vmstate_bcm2712_reset;
    device_class_set_legacy_reset(dc, bcm2712_reset_reset);
}

static const TypeInfo bcm2712_reset_types[] = {
    {
        .name          = TYPE_BCM2712_RESET,
        .parent        = TYPE_SYS_BUS_DEVICE,
        .instance_size = sizeof(BCM2712ResetState),
        .instance_init = bcm2712_reset_init,
        .class_init    = bcm2712_reset_class_init,
    },
};

DEFINE_TYPES(bcm2712_reset_types)
