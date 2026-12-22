/*
 * Broadcom RNG200 random number generator (rng@7d208000 of the BCM2712)
 *
 * Register layout from drivers/char/hw_random/iproc-rng200.c.  The host
 * generator is always ready: the bit count is past the warm-up threshold
 * and the FIFO never drains.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/guest-random.h"
#include "qemu/module.h"
#include "hw/misc/bcm2712_rng200.h"
#include "migration/vmstate.h"

#define RNG_TOTAL_BIT_COUNT 0x0c
#define RNG_INT_STATUS      0x18
#define RNG_FIFO_DATA       0x20
#define RNG_FIFO_COUNT      0x24

/* iproc-rng200 waits for more than 16 bits before the first read */
#define RNG_READY_BIT_COUNT 0x1000
/* RNG_FIFO_COUNT: words available in the low byte */
#define RNG_FIFO_WORDS      16

static uint64_t bcm2712_rng200_read(void *opaque, hwaddr offset,
                                    unsigned size)
{
    BCM2712Rng200State *s = opaque;
    uint32_t word;

    switch (offset) {
    case RNG_TOTAL_BIT_COUNT:
        return RNG_READY_BIT_COUNT;
    case RNG_FIFO_COUNT:
        return RNG_FIFO_WORDS;
    case RNG_FIFO_DATA:
        qemu_guest_getrandom_nofail(&word, sizeof(word));
        return word;
    default:
        return s->regs[offset / sizeof(uint32_t)];
    }
}

static void bcm2712_rng200_write(void *opaque, hwaddr offset,
                                 uint64_t value, unsigned size)
{
    BCM2712Rng200State *s = opaque;

    if (offset == RNG_INT_STATUS) {
        s->regs[offset / sizeof(uint32_t)] &= ~value; /* write one to clear */
        return;
    }
    s->regs[offset / sizeof(uint32_t)] = value;
}

static const MemoryRegionOps bcm2712_rng200_ops = {
    .read = bcm2712_rng200_read,
    .write = bcm2712_rng200_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = {
        .min_access_size = 4,
        .max_access_size = 4,
    },
};

static const VMStateDescription vmstate_bcm2712_rng200 = {
    .name = TYPE_BCM2712_RNG200,
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32_ARRAY(regs, BCM2712Rng200State,
                             BCM2712_RNG200_SIZE / sizeof(uint32_t)),
        VMSTATE_END_OF_LIST()
    }
};

static void bcm2712_rng200_reset(DeviceState *dev)
{
    BCM2712Rng200State *s = BCM2712_RNG200(dev);

    memset(s->regs, 0, sizeof(s->regs));
}

static void bcm2712_rng200_init(Object *obj)
{
    BCM2712Rng200State *s = BCM2712_RNG200(obj);

    memory_region_init_io(&s->iomem, obj, &bcm2712_rng200_ops, s,
                          TYPE_BCM2712_RNG200, BCM2712_RNG200_SIZE);
    sysbus_init_mmio(SYS_BUS_DEVICE(obj), &s->iomem);
}

static void bcm2712_rng200_class_init(ObjectClass *oc, void *data)
{
    DeviceClass *dc = DEVICE_CLASS(oc);

    device_class_set_legacy_reset(dc, bcm2712_rng200_reset);
    dc->vmsd = &vmstate_bcm2712_rng200;
}

static const TypeInfo bcm2712_rng200_info = {
    .name          = TYPE_BCM2712_RNG200,
    .parent        = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(BCM2712Rng200State),
    .instance_init = bcm2712_rng200_init,
    .class_init    = bcm2712_rng200_class_init,
};

static void bcm2712_rng200_register_types(void)
{
    type_register_static(&bcm2712_rng200_info);
}

type_init(bcm2712_rng200_register_types)
