/*
 * BCM2712 AVS monitor: the temperature sensor
 *
 * Linux (drivers/thermal/broadcom/bcm2711_thermal.c) reads one status
 * register, fails with -EIO unless it is marked valid, and converts the code
 * with the device tree's coefficients: 450000 - 550 * code millidegrees.
 * The sensor always reads 24.85 C; the rest of the block reads as zero.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/log.h"
#include "qemu/module.h"
#include "hw/misc/bcm2712_avs.h"

#define A_TEMP_STATUS      0x200
#define TEMP_STATUS_VALID  ((1u << 16) | (1u << 10))
#define TEMP_STATUS_CODE   773

static uint64_t bcm2712_avs_read(void *opaque, hwaddr offset, unsigned size)
{
    if (offset == A_TEMP_STATUS) {
        return TEMP_STATUS_VALID | TEMP_STATUS_CODE;
    }
    qemu_log_mask(LOG_UNIMP, "%s: read 0x%" HWADDR_PRIx "\n", __func__,
                  offset);
    return 0;
}

static void bcm2712_avs_write(void *opaque, hwaddr offset, uint64_t value,
                              unsigned size)
{
    qemu_log_mask(LOG_UNIMP, "%s: write 0x%" HWADDR_PRIx "\n", __func__,
                  offset);
}

static const MemoryRegionOps bcm2712_avs_ops = {
    .read = bcm2712_avs_read,
    .write = bcm2712_avs_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 4, .max_access_size = 4 },
};

static void bcm2712_avs_init(Object *obj)
{
    BCM2712AvsState *s = BCM2712_AVS(obj);

    memory_region_init_io(&s->iomem, obj, &bcm2712_avs_ops, s,
                          TYPE_BCM2712_AVS, BCM2712_AVS_SIZE);
    sysbus_init_mmio(SYS_BUS_DEVICE(obj), &s->iomem);
}

static const TypeInfo bcm2712_avs_types[] = {
    {
        .name          = TYPE_BCM2712_AVS,
        .parent        = TYPE_SYS_BUS_DEVICE,
        .instance_size = sizeof(BCM2712AvsState),
        .instance_init = bcm2712_avs_init,
    },
};

DEFINE_TYPES(bcm2712_avs_types)
