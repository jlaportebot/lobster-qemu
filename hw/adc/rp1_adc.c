/*
 * RP1 ADC and temperature sensor (raspberrypi,rp1-adc): fixed readings
 *
 * A conversion is ready at once.  The temperature channel reads about 45
 * degrees, the pins read 0 V.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/module.h"
#include "hw/misc/rp1.h"
#include "migration/vmstate.h"

#define ADC_CS          0x00
#define ADC_RESULT      0x04
#define ADC_INTE        0x18
#define CS_EN           (1u << 0)
#define CS_TS_EN        (1u << 1)
#define CS_START_ONCE   (1u << 2)
#define CS_START_MANY   (1u << 3)
#define CS_READY        (1u << 8)
#define CS_AINSEL_SHIFT 12
#define TEMP_CHANNEL    4
/* 27 - (V - 0.706) / 0.001721 = 45 degrees, at 3.3 V for 4096 */
#define TEMP_RAW        838

static uint64_t rp1_adc_read(void *opaque, hwaddr offset, unsigned size)
{
    RP1ADCState *s = opaque;

    switch (offset % RP1_ALIAS_SIZE) {
    case ADC_CS:
        return s->cs | CS_READY;
    case ADC_RESULT:
        return extract32(s->cs, CS_AINSEL_SHIFT, 3) == TEMP_CHANNEL &&
               (s->cs & CS_TS_EN) ? TEMP_RAW : 0;
    case ADC_INTE:
        return s->inte;
    default:
        return 0;
    }
}

static void rp1_adc_write(void *opaque, hwaddr offset, uint64_t value,
                          unsigned size)
{
    RP1ADCState *s = opaque;

    switch (offset % RP1_ALIAS_SIZE) {
    case ADC_CS:
        s->cs = rp1_atomic_write(s->cs, value, offset) &
                ~(CS_START_ONCE | CS_START_MANY | CS_READY);
        break;
    case ADC_INTE:
        s->inte = rp1_atomic_write(s->inte, value, offset);
        break;
    default:
        break;
    }
}

static const MemoryRegionOps rp1_adc_ops = {
    .read = rp1_adc_read,
    .write = rp1_adc_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 4, .max_access_size = 4 },
};

static void rp1_adc_reset(DeviceState *dev)
{
    RP1ADCState *s = RP1_ADC(dev);

    s->cs = 0;
    s->inte = 0;
}

static void rp1_adc_init(Object *obj)
{
    RP1ADCState *s = RP1_ADC(obj);

    memory_region_init_io(&s->iomem, obj, &rp1_adc_ops, s, TYPE_RP1_ADC,
                          RP1_BLOCK_SIZE);
    sysbus_init_mmio(SYS_BUS_DEVICE(obj), &s->iomem);
}

static const VMStateDescription vmstate_rp1_adc = {
    .name = TYPE_RP1_ADC,
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32(cs, RP1ADCState),
        VMSTATE_UINT32(inte, RP1ADCState),
        VMSTATE_END_OF_LIST()
    }
};

static void rp1_adc_class_init(ObjectClass *oc, void *data)
{
    DeviceClass *dc = DEVICE_CLASS(oc);

    dc->vmsd = &vmstate_rp1_adc;
    dc->user_creatable = false;
    device_class_set_legacy_reset(dc, rp1_adc_reset);
}

static const TypeInfo rp1_adc_types[] = {
    {
        .name          = TYPE_RP1_ADC,
        .parent        = TYPE_SYS_BUS_DEVICE,
        .instance_size = sizeof(RP1ADCState),
        .instance_init = rp1_adc_init,
        .class_init    = rp1_adc_class_init,
    },
};

DEFINE_TYPES(rp1_adc_types)
