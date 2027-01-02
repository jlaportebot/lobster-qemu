/*
 * BCM2712 IOMMU (brcm,bcm2712-iommu) and TLB cache (brcm,bcm2712-iommuc)
 *
 * Implements register storage and an IOMMUMemoryRegion with single-level
 * 32-bit PTE page-table walking for BCM2712 display and peripheral masters.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/module.h"
#include "qemu/log.h"
#include "hw/misc/bcm2712_iommu.h"
#include "hw/qdev-properties.h"
#include "migration/vmstate.h"

#define R_CTRL         (0x00 / 4)
#define R_PT_ADDR      (0x04 / 4)
#define R_SHOOT_DOWN   (0x18 / 4)
#define R_BYPASS_START (0x1c / 4)
#define R_BYPASS_END   (0x20 / 4)
#define R_MISC         (0x24 / 4)
#define R_DEBUG_INFO   (0x38 / 4)

#define BYPASS_ENABLE       (1u << 31)
#define MISC_SINGLE_TABLE   (1u << 31)
#define L1_SHIFT            22
#define L2_INDEX_MASK       0x3ffu

/* MMU_CTRL enable bit */
#define CTRL_EN             (1u << 0)
/* Flags that are write one to clear and would be set by a faulting access */
#define CTRL_STICKY_FLAGS   ((1u << 27) | (1u << 20) | (1u << 12))
/* TLB and statistics clear requests: done at once, so they read as zero */
#define CTRL_CLEAR_REQUESTS ((1u << 3) | (1u << 2))
/* SHOOT request and SHOOTING busy flag, likewise */
#define SHOOT_DOWN_BUSY     ((1u << 31) | (1u << 30))
/* Cache flush request and FLUSHING busy flag, likewise */
#define CACHE_CTRL_BUSY     ((1u << 2) | (1u << 1))

/* Page table geometry */
#define BCM2712_IOMMU_PAGE_SHIFT 12
#define BCM2712_IOMMU_PAGE_SIZE  (1u << BCM2712_IOMMU_PAGE_SHIFT)
#define BCM2712_IOMMU_PAGE_MASK  (BCM2712_IOMMU_PAGE_SIZE - 1)
#define BCM2712_IOMMU_PTE_VALID  (1u << 31)
#define BCM2712_IOMMU_PTE_PPN_MASK 0x0fffffffu

/*
 * DEBUG_INFO as a Raspberry Pi 5 logs it: version 4, VA and PA width 7,
 * big page width 4, super page width 8, bypass supported.
 */
#define BCM2712_IOMMU_DEBUG_INFO 0x20804774u

static bool bcm2712_iommu_in_bypass(BCM2712IOMMUState *s, hwaddr addr)
{
    uint32_t raw_start = s->regs[R_BYPASS_START];
    uint32_t raw_end = s->regs[R_BYPASS_END];
    uint64_t start = (uint64_t)(raw_start & 0x3fffffffu) << L1_SHIFT;
    uint64_t end = (uint64_t)(raw_end & 0x3fffffffu) << L1_SHIFT;

    if ((raw_end & BYPASS_ENABLE) && addr < end) {
        return !(raw_start & BYPASS_ENABLE) || addr >= start;
    }
    return false;
}

static IOMMUTLBEntry bcm2712_iommu_make_identity(hwaddr addr)
{
    return (IOMMUTLBEntry) {
        .target_as = &address_space_memory,
        .iova = addr & ~BCM2712_IOMMU_PAGE_MASK,
        .translated_addr = addr & ~BCM2712_IOMMU_PAGE_MASK,
        .addr_mask = BCM2712_IOMMU_PAGE_MASK,
        .perm = IOMMU_RW,
    };
}

static IOMMUTLBEntry bcm2712_iommu_translate(IOMMUMemoryRegion *mr,
                                             hwaddr addr,
                                             IOMMUAccessFlags flag,
                                             int iommu_idx)
{
    BCM2712IOMMUState *s = container_of(mr, BCM2712IOMMUState, iommu_mr);
    uint64_t pt_base = (uint64_t)s->regs[R_PT_ADDR] << BCM2712_IOMMU_PAGE_SHIFT;
    uint64_t pte_addr;
    uint32_t pte;
    MemTxResult res;
    AddressSpace *target_as;

    target_as = s->downstream ? &s->downstream_as : &address_space_memory;

    if (!(s->regs[R_CTRL] & CTRL_EN) || bcm2712_iommu_in_bypass(s, addr)) {
        IOMMUTLBEntry entry = bcm2712_iommu_make_identity(addr);
        entry.target_as = target_as;
        return entry;
    }

    if (s->regs[R_MISC] & MISC_SINGLE_TABLE) {
        pte_addr = pt_base + ((addr >> BCM2712_IOMMU_PAGE_SHIFT) * sizeof(pte));
        pte = address_space_ldl_le(target_as, pte_addr,
                                   MEMTXATTRS_UNSPECIFIED, &res);
        if (res != MEMTX_OK || !(pte & BCM2712_IOMMU_PTE_VALID)) {
            goto fault;
        }
    } else {
        uint32_t valid_bit = 1u << 28;
        uint32_t l1_page = s->regs[R_PT_ADDR] + (uint32_t)(addr >> 32);
        uint64_t l1_addr = ((uint64_t)l1_page << BCM2712_IOMMU_PAGE_SHIFT) +
                           (((addr >> L1_SHIFT) & L2_INDEX_MASK) *
                            sizeof(pte));
        uint32_t l1_pte = address_space_ldl_le(target_as, l1_addr,
                                               MEMTXATTRS_UNSPECIFIED, &res);
        if (res != MEMTX_OK || !(l1_pte & valid_bit)) {
            goto fault;
        }
        pte_addr = ((uint64_t)(l1_pte & BCM2712_IOMMU_PTE_PPN_MASK)
                    << BCM2712_IOMMU_PAGE_SHIFT) +
                   (((addr >> BCM2712_IOMMU_PAGE_SHIFT) & L2_INDEX_MASK) *
                    sizeof(pte));
        pte = address_space_ldl_le(target_as, pte_addr,
                                   MEMTXATTRS_UNSPECIFIED, &res);
        if (res != MEMTX_OK || !(pte & valid_bit)) {
            goto fault;
        }
    }
    return (IOMMUTLBEntry) {
        .target_as = target_as,
        .iova = addr & ~BCM2712_IOMMU_PAGE_MASK,
        .translated_addr = (uint64_t)(pte & BCM2712_IOMMU_PTE_PPN_MASK)
                           << BCM2712_IOMMU_PAGE_SHIFT,
        .addr_mask = BCM2712_IOMMU_PAGE_MASK,
        .perm = IOMMU_RW,
    };

fault:
    qemu_log_mask(LOG_GUEST_ERROR,
                  "bcm2712-iommu: fault at iova=0x%" HWADDR_PRIx "\n", addr);
    return (IOMMUTLBEntry) {
        .target_as = target_as,
        .iova = addr & ~BCM2712_IOMMU_PAGE_MASK,
        .translated_addr = 0,
        .addr_mask = BCM2712_IOMMU_PAGE_MASK,
        .perm = IOMMU_NONE,
    };
}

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

MemoryRegion *bcm2712_iommu_get_mr(BCM2712IOMMUState *s)
{
    return MEMORY_REGION(&s->iommu_mr);
}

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

    if (!cache) {
        memory_region_init_iommu(&s->iommu_mr, sizeof(s->iommu_mr),
                                 TYPE_BCM2712_IOMMU_MR, OBJECT(s),
                                 "bcm2712-iommu-mr", UINT32_MAX + 1ULL);
        if (s->downstream) {
            address_space_init(&s->downstream_as, s->downstream,
                               "bcm2712-iommu-downstream");
        }
    }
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

static const Property bcm2712_iommu_properties[] = {
    DEFINE_PROP_LINK("downstream", BCM2712IOMMUState, downstream,
                     TYPE_MEMORY_REGION, MemoryRegion *),
};

static void bcm2712_iommu_class_init(ObjectClass *oc, void *data)
{
    DeviceClass *dc = DEVICE_CLASS(oc);

    dc->realize = bcm2712_iommu_realize;
    dc->vmsd = &vmstate_bcm2712_iommu;
    device_class_set_legacy_reset(dc, bcm2712_iommu_reset);
    device_class_set_props(dc, bcm2712_iommu_properties);
}

static void bcm2712_iommu_mr_class_init(ObjectClass *oc, void *data)
{
    IOMMUMemoryRegionClass *imrc = IOMMU_MEMORY_REGION_CLASS(oc);

    imrc->translate = bcm2712_iommu_translate;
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
    }, {
        .name          = TYPE_BCM2712_IOMMU_MR,
        .parent        = TYPE_IOMMU_MEMORY_REGION,
        .class_init    = bcm2712_iommu_mr_class_init,
    },
};

DEFINE_TYPES(bcm2712_iommu_types)
