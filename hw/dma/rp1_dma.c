/*
 * RP1 DMA controller (snps,axi-dma-1.01a): registers only
 *
 * Enough for dw-axi-dmac to probe: the reset completes and configuration
 * reads back.  No transfer is carried out, so a channel that is started stays
 * without its completion interrupt.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/log.h"
#include "qemu/module.h"
#include "hw/misc/rp1.h"
#include "migration/vmstate.h"

#define DMAC_CHEN       0x18
#define DMAC_RESET      0x58
#define CHEN_ENABLES    0xff

static uint64_t rp1_dma_read(void *opaque, hwaddr offset, unsigned size)
{
    RP1DMAState *s = opaque;

    return s->regs[offset / 4];
}

static void rp1_dma_write(void *opaque, hwaddr offset, uint64_t value,
                          unsigned size)
{
    RP1DMAState *s = opaque;

    if (offset == DMAC_RESET) {
        memset(s->regs, 0, sizeof(s->regs));
        return;
    }
    if (offset == DMAC_CHEN && (value & CHEN_ENABLES)) {
        qemu_log_mask(LOG_UNIMP, "rp1-dma: transfers are not modelled\n");
        value &= ~CHEN_ENABLES;
    }
    s->regs[offset / 4] = value;
}

static const MemoryRegionOps rp1_dma_ops = {
    .read = rp1_dma_read,
    .write = rp1_dma_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 4, .max_access_size = 8 },
    .impl = { .min_access_size = 4, .max_access_size = 4 },
};

static void rp1_dma_reset(DeviceState *dev)
{
    RP1DMAState *s = RP1_DMA(dev);

    memset(s->regs, 0, sizeof(s->regs));
}

static void rp1_dma_init(Object *obj)
{
    RP1DMAState *s = RP1_DMA(obj);

    memory_region_init_io(&s->iomem, obj, &rp1_dma_ops, s, TYPE_RP1_DMA,
                          RP1_DMA_REGS_SIZE);
    sysbus_init_mmio(SYS_BUS_DEVICE(obj), &s->iomem);
    sysbus_init_irq(SYS_BUS_DEVICE(obj), &s->irq);
}

static const VMStateDescription vmstate_rp1_dma = {
    .name = TYPE_RP1_DMA,
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32_ARRAY(regs, RP1DMAState, RP1_DMA_REGS_SIZE / 4),
        VMSTATE_END_OF_LIST()
    }
};

static void rp1_dma_class_init(ObjectClass *oc, void *data)
{
    DeviceClass *dc = DEVICE_CLASS(oc);

    dc->vmsd = &vmstate_rp1_dma;
    dc->user_creatable = false;
    device_class_set_legacy_reset(dc, rp1_dma_reset);
}

static const TypeInfo rp1_dma_types[] = {
    {
        .name          = TYPE_RP1_DMA,
        .parent        = TYPE_SYS_BUS_DEVICE,
        .instance_size = sizeof(RP1DMAState),
        .instance_init = rp1_dma_init,
        .class_init    = rp1_dma_class_init,
    },
};

DEFINE_TYPES(rp1_dma_types)
