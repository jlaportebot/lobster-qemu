/*
 * BCM2712 IOMMU (brcm,bcm2712-iommu) and TLB cache (brcm,bcm2712-iommuc)
 *
 * Identification and register storage only: DMA is NOT translated.  That is
 * enough for Linux (drivers/iommu/bcm2712-iommu.c) to probe.  No device
 * modelled behind these IOMMUs does DMA yet; one that does (RP1 behind PCIe)
 * needs the page table walk first.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/module.h"
#include "hw/misc/bcm2712_iommu.h"
#include "migration/vmstate.h"

#define R_CTRL       (0x00 / 4)
#define R_SHOOT_DOWN (0x18 / 4)
#define R_DEBUG_INFO (0x38 / 4)

/* Flags that are write one to clear and would be set by a faulting access */
#define CTRL_STICKY_FLAGS ((1u << 27) | (1u << 20) | (1u << 12))
/* TLB and statistics clear requests: done at once, so they read as zero */
#define CTRL_CLEAR_REQUESTS ((1u << 3) | (1u << 2))
/* SHOOT request and SHOOTING busy flag, likewise */
#define SHOOT_DOWN_BUSY ((1u << 31) | (1u << 30))
/* Cache flush request and FLUSHING busy flag, likewise */
#define CACHE_CTRL_BUSY ((1u << 2) | (1u << 1))

/*
 * DEBUG_INFO as a Raspberry Pi 5 logs it: version 4, VA and PA width 7,
 * big page width 4, super page width 8, bypass supported.
 */
#define BCM2712_IOMMU_DEBUG_INFO 0x20804774u

static uint64_t bcm2712_iommu_read(void *opaque, hwaddr offset, unsigned size)
{
    BCM2712IOMMUState *s = opaque;

    return s->regs[offset / 4];
}

static void bcm2712_iommu_write(void *opaque, hwaddr offset, uint64_t value,
                                unsigned size)
{
    BCM2712IOMMUState *s = opaque;

    switch (offset / 4) {
    case R_DEBUG_INFO:
        return; /* read only */
    case R_CTRL:
        value &= ~(CTRL_STICKY_FLAGS | CTRL_CLEAR_REQUESTS);
        break;
    case R_SHOOT_DOWN:
        value &= ~SHOOT_DOWN_BUSY;
        break;
    }
    s->regs[offset / 4] = value;
}

static void bcm2712_iommuc_write(void *opaque, hwaddr offset, uint64_t value,
                                 unsigned size)
{
    BCM2712IOMMUState *s = opaque;

    if (offset / 4 == R_CTRL) {
        value &= ~CACHE_CTRL_BUSY;
    }
    s->regs[offset / 4] = value;
}

static const MemoryRegionOps bcm2712_iommu_ops = {
    .read = bcm2712_iommu_read,
    .write = bcm2712_iommu_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 4, .max_access_size = 4 },
};

static const MemoryRegionOps bcm2712_iommuc_ops = {
    .read = bcm2712_iommu_read,
    .write = bcm2712_iommuc_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 4, .max_access_size = 4 },
};

static void bcm2712_iommu_reset(DeviceState *dev)
{
    BCM2712IOMMUState *s = BCM2712_IOMMU(dev);

    memset(s->regs, 0, sizeof(s->regs));
    if (object_dynamic_cast(OBJECT(dev), TYPE_BCM2712_IOMMUC) == NULL) {
        s->regs[R_DEBUG_INFO] = BCM2712_IOMMU_DEBUG_INFO;
    }
}

static void bcm2712_iommu_realize(DeviceState *dev, Error **errp)
{
    BCM2712IOMMUState *s = BCM2712_IOMMU(dev);
    bool cache = object_dynamic_cast(OBJECT(dev), TYPE_BCM2712_IOMMUC);

    memory_region_init_io(&s->iomem, OBJECT(s),
                          cache ? &bcm2712_iommuc_ops : &bcm2712_iommu_ops, s,
                          object_get_typename(OBJECT(s)), BCM2712_IOMMU_SIZE);
    sysbus_init_mmio(SYS_BUS_DEVICE(dev), &s->iomem);
}

static const VMStateDescription vmstate_bcm2712_iommu = {
    .name = TYPE_BCM2712_IOMMU,
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32_ARRAY(regs, BCM2712IOMMUState,
                             BCM2712_IOMMU_SIZE / sizeof(uint32_t)),
        VMSTATE_END_OF_LIST()
    }
};

static void bcm2712_iommu_class_init(ObjectClass *oc, void *data)
{
    DeviceClass *dc = DEVICE_CLASS(oc);

    dc->realize = bcm2712_iommu_realize;
    dc->vmsd = &vmstate_bcm2712_iommu;
    device_class_set_legacy_reset(dc, bcm2712_iommu_reset);
}

static const TypeInfo bcm2712_iommu_types[] = {
    {
        .name          = TYPE_BCM2712_IOMMU,
        .parent        = TYPE_SYS_BUS_DEVICE,
        .instance_size = sizeof(BCM2712IOMMUState),
        .class_init    = bcm2712_iommu_class_init,
    }, {
        .name          = TYPE_BCM2712_IOMMUC,
        .parent        = TYPE_BCM2712_IOMMU,
    },
};

DEFINE_TYPES(bcm2712_iommu_types)
