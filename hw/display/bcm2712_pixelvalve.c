/*
 * BCM2712 PixelValve display timing controller
 *
 * Implements timing registers, a virtual-clock vblank timer, and frame/line
 * counters matching Linux drivers/gpu/drm/vc4/vc4_crtc.c.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/module.h"
#include "qemu/log.h"
#include "hw/irq.h"
#include "hw/display/bcm2712_pixelvalve.h"
#include "migration/vmstate.h"

#define PV_CONTROL      0x00
#define PV_V_CONTROL    0x04
#define PV_HORZA        0x0c
#define PV_HORZB        0x10
#define PV_VERTA        0x14
#define PV_VERTB        0x18
#define PV_INTEN        0x24
#define PV_INTSTAT      0x28
#define PV_STAT         0x2c
#define PV_HACT_ACT     0x30

#define PV_CONTROL_EN       (1u << 0)
#define PV_CONTROL_FIFO_CLR (1u << 1)
#define PV_INT_VFP_START    (1u << 7)
#define PV_INT_VFP_END      (1u << 8)
#define PV_DEFAULT_PERIOD_NS (16666667LL) /* ~60 Hz */

static void pv_update_irq(BCM2712PixelValveState *s)
{
    uint32_t pending = s->regs[PV_INTSTAT / 4] & s->regs[PV_INTEN / 4];

    qemu_set_irq(s->irq, pending != 0);
}

static bool pv_timer_needed(BCM2712PixelValveState *s)
{
    return (s->regs[PV_CONTROL / 4] & PV_CONTROL_EN) &&
           s->regs[PV_INTEN / 4] != 0;
}

static void pv_schedule_vblank(BCM2712PixelValveState *s)
{
    if (!pv_timer_needed(s)) {
        timer_del(s->vblank_timer);
        return;
    }
    if (!timer_pending(s->vblank_timer)) {
        int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
        timer_mod(s->vblank_timer, now + s->frame_period_ns);
    }
}

static void pv_vblank_cb(void *opaque)
{
    BCM2712PixelValveState *s = opaque;

    s->frame_count++;
    s->regs[PV_INTSTAT / 4] |= PV_INT_VFP_START & s->regs[PV_INTEN / 4];
    pv_update_irq(s);
    if (pv_timer_needed(s)) {
        int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
        timer_mod(s->vblank_timer, now + s->frame_period_ns);
    }
}

static uint64_t bcm2712_pv_read(void *opaque, hwaddr offset, unsigned size)
{
    BCM2712PixelValveState *s = opaque;

    if (offset >= BCM2712_PV_SIZE) {
        return 0;
    }
    if (offset == PV_HACT_ACT) {
        return s->regs[PV_HORZB / 4] & 0xffffu;
    }
    if (offset == PV_STAT) {
        return s->regs[PV_INTSTAT / 4];
    }
    return s->regs[offset / 4];
}

static void bcm2712_pv_write(void *opaque, hwaddr offset, uint64_t val,
                             unsigned size)
{
    BCM2712PixelValveState *s = opaque;
    uint32_t v = val;

    if (offset >= BCM2712_PV_SIZE) {
        return;
    }
    switch (offset) {
    case PV_CONTROL:
        v &= ~PV_CONTROL_FIFO_CLR;
        s->regs[PV_CONTROL / 4] = v;
        if (v & PV_CONTROL_EN) {
            s->start_ns = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
        }
        pv_schedule_vblank(s);
        break;
    case PV_INTEN:
        s->regs[PV_INTEN / 4] = v;
        pv_update_irq(s);
        pv_schedule_vblank(s);
        break;
    case PV_INTSTAT:
        s->regs[PV_INTSTAT / 4] &= ~v;
        pv_update_irq(s);
        break;
    default:
        s->regs[offset / 4] = v;
        break;
    }
}

static const MemoryRegionOps bcm2712_pv_ops = {
    .read = bcm2712_pv_read,
    .write = bcm2712_pv_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 4, .max_access_size = 4 },
};

static void bcm2712_pv_reset(DeviceState *dev)
{
    BCM2712PixelValveState *s = BCM2712_PIXELVALVE(dev);

    timer_del(s->vblank_timer);
    memset(s->regs, 0, sizeof(s->regs));
    s->frame_count = 0;
    s->start_ns = 0;
    s->frame_period_ns = PV_DEFAULT_PERIOD_NS;
    qemu_irq_lower(s->irq);
}

static void bcm2712_pv_realize(DeviceState *dev, Error **errp)
{
    BCM2712PixelValveState *s = BCM2712_PIXELVALVE(dev);

    s->vblank_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, pv_vblank_cb, s);
    s->frame_period_ns = PV_DEFAULT_PERIOD_NS;
    memory_region_init_io(&s->mmio, OBJECT(s), &bcm2712_pv_ops, s,
                          TYPE_BCM2712_PIXELVALVE, BCM2712_PV_SIZE);
    sysbus_init_mmio(SYS_BUS_DEVICE(s), &s->mmio);
    sysbus_init_irq(SYS_BUS_DEVICE(s), &s->irq);
}

static void bcm2712_pv_finalize(Object *obj)
{
    BCM2712PixelValveState *s = BCM2712_PIXELVALVE(obj);

    if (s->vblank_timer) {
        timer_free(s->vblank_timer);
    }
}

static const VMStateDescription vmstate_bcm2712_pv = {
    .name = TYPE_BCM2712_PIXELVALVE,
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32_ARRAY(regs, BCM2712PixelValveState, BCM2712_PV_REGS),
        VMSTATE_UINT32(frame_count, BCM2712PixelValveState),
        VMSTATE_INT64(start_ns, BCM2712PixelValveState),
        VMSTATE_INT64(frame_period_ns, BCM2712PixelValveState),
        VMSTATE_TIMER_PTR(vblank_timer, BCM2712PixelValveState),
        VMSTATE_END_OF_LIST()
    }
};

static void bcm2712_pv_class_init(ObjectClass *oc, void *data)
{
    DeviceClass *dc = DEVICE_CLASS(oc);

    dc->realize = bcm2712_pv_realize;
    dc->vmsd = &vmstate_bcm2712_pv;
    device_class_set_legacy_reset(dc, bcm2712_pv_reset);
}

static const TypeInfo bcm2712_pv_type_info = {
    .name = TYPE_BCM2712_PIXELVALVE,
    .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(BCM2712PixelValveState),
    .instance_finalize = bcm2712_pv_finalize,
    .class_init = bcm2712_pv_class_init,
};

static void bcm2712_pv_register_types(void)
{
    type_register_static(&bcm2712_pv_type_info);
}

type_init(bcm2712_pv_register_types);
