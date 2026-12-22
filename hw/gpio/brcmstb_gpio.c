/*
 * Broadcom STB GPIO block (brcm,brcmstb-gpio), two banks of 32 lines
 *
 * Register meaning as used by Linux drivers/gpio/gpio-brcmstb.c: DATA, IODIR
 * (1 = input) and the interrupt condition registers.  ODEN is only held.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/log.h"
#include "qemu/module.h"
#include "hw/gpio/brcmstb_gpio.h"
#include "hw/irq.h"
#include "migration/vmstate.h"

enum {
    GIO_ODEN, GIO_DATA, GIO_IODIR, GIO_EC, GIO_EI, GIO_MASK, GIO_LEVEL,
    GIO_STAT,
};

#define GIO_SIZE \
    (BRCMSTB_GPIO_BANKS * BRCMSTB_GPIO_BANK_REGS * sizeof(uint32_t))

static uint32_t brcmstb_gpio_pins(BrcmstbGPIOState *s, int bank)
{
    uint32_t *r = s->regs[bank];

    uint32_t driven = r[GIO_DATA] & ~r[GIO_IODIR];

    return driven | (s->ext[bank] & r[GIO_IODIR]);
}

/* Level interrupts stay pending for as long as the line is at that level */
static void brcmstb_gpio_latch_levels(BrcmstbGPIOState *s, int bank)
{
    uint32_t *r = s->regs[bank];
    uint32_t pins = brcmstb_gpio_pins(s, bank);

    r[GIO_STAT] |= r[GIO_LEVEL] & ~(pins ^ r[GIO_EC]);
}

static void brcmstb_gpio_update(BrcmstbGPIOState *s)
{
    bool pending = false;

    for (int bank = 0; bank < BRCMSTB_GPIO_BANKS; bank++) {
        uint32_t *r = s->regs[bank];
        uint32_t pins = brcmstb_gpio_pins(s, bank);

        brcmstb_gpio_latch_levels(s, bank);
        pending |= r[GIO_STAT] & r[GIO_MASK];
        for (int bit = 0; bit < BRCMSTB_GPIO_BANK_LINES; bit++) {
            if (!(r[GIO_IODIR] & (1u << bit))) {
                qemu_set_irq(s->out[bank * BRCMSTB_GPIO_BANK_LINES + bit],
                             (pins >> bit) & 1);
            }
        }
    }
    qemu_set_irq(s->irq, pending);
}

static void brcmstb_gpio_set_input(void *opaque, int line, int level)
{
    BrcmstbGPIOState *s = opaque;
    int bank = line / BRCMSTB_GPIO_BANK_LINES;
    uint32_t bit = 1u << (line % BRCMSTB_GPIO_BANK_LINES);
    uint32_t *r = s->regs[bank];
    bool changed = !!(s->ext[bank] & bit) != !!level;

    s->ext[bank] = level ? s->ext[bank] | bit : s->ext[bank] & ~bit;
    if (changed && (r[GIO_IODIR] & bit) && !(r[GIO_LEVEL] & bit)) {
        /* Edge: EI takes both edges, else EC selects rising or falling */
        if ((r[GIO_EI] & bit) || !!(r[GIO_EC] & bit) == !!level) {
            r[GIO_STAT] |= bit;
        }
    }
    brcmstb_gpio_update(s);
}

static uint64_t brcmstb_gpio_read(void *opaque, hwaddr offset, unsigned size)
{
    BrcmstbGPIOState *s = opaque;
    int bank = offset / 4 / BRCMSTB_GPIO_BANK_REGS;
    int reg = offset / 4 % BRCMSTB_GPIO_BANK_REGS;

    return reg == GIO_DATA ? brcmstb_gpio_pins(s, bank) : s->regs[bank][reg];
}

static void brcmstb_gpio_write(void *opaque, hwaddr offset, uint64_t value,
                               unsigned size)
{
    BrcmstbGPIOState *s = opaque;
    int bank = offset / 4 / BRCMSTB_GPIO_BANK_REGS;
    int reg = offset / 4 % BRCMSTB_GPIO_BANK_REGS;

    if (reg == GIO_STAT) {
        s->regs[bank][reg] &= ~value; /* write one to clear */
    } else {
        s->regs[bank][reg] = value;
    }
    brcmstb_gpio_update(s);
}

static const MemoryRegionOps brcmstb_gpio_ops = {
    .read = brcmstb_gpio_read,
    .write = brcmstb_gpio_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 4, .max_access_size = 4 },
};

static void brcmstb_gpio_reset(DeviceState *dev)
{
    BrcmstbGPIOState *s = BRCMSTB_GPIO(dev);

    memset(s->regs, 0, sizeof(s->regs));
    for (int bank = 0; bank < BRCMSTB_GPIO_BANKS; bank++) {
        s->regs[bank][GIO_IODIR] = UINT32_MAX; /* all lines inputs */
    }
    qemu_set_irq(s->irq, 0);
}

static void brcmstb_gpio_init(Object *obj)
{
    BrcmstbGPIOState *s = BRCMSTB_GPIO(obj);
    DeviceState *dev = DEVICE(obj);

    memory_region_init_io(&s->iomem, obj, &brcmstb_gpio_ops, s,
                          TYPE_BRCMSTB_GPIO, GIO_SIZE);
    sysbus_init_mmio(SYS_BUS_DEVICE(obj), &s->iomem);
    sysbus_init_irq(SYS_BUS_DEVICE(obj), &s->irq);
    qdev_init_gpio_in(dev, brcmstb_gpio_set_input, BRCMSTB_GPIO_LINES);
    qdev_init_gpio_out(dev, s->out, BRCMSTB_GPIO_LINES);
}

static const VMStateDescription vmstate_brcmstb_gpio = {
    .name = TYPE_BRCMSTB_GPIO,
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32_2DARRAY(regs, BrcmstbGPIOState, BRCMSTB_GPIO_BANKS,
                               BRCMSTB_GPIO_BANK_REGS),
        VMSTATE_UINT32_ARRAY(ext, BrcmstbGPIOState, BRCMSTB_GPIO_BANKS),
        VMSTATE_END_OF_LIST()
    }
};

static void brcmstb_gpio_class_init(ObjectClass *oc, void *data)
{
    DeviceClass *dc = DEVICE_CLASS(oc);

    dc->vmsd = &vmstate_brcmstb_gpio;
    device_class_set_legacy_reset(dc, brcmstb_gpio_reset);
}

static const TypeInfo brcmstb_gpio_types[] = {
    {
        .name          = TYPE_BRCMSTB_GPIO,
        .parent        = TYPE_SYS_BUS_DEVICE,
        .instance_size = sizeof(BrcmstbGPIOState),
        .instance_init = brcmstb_gpio_init,
        .class_init    = brcmstb_gpio_class_init,
    },
};

DEFINE_TYPES(brcmstb_gpio_types)
