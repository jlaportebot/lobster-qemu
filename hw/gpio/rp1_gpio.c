/*
 * RP1 GPIO: the IO_BANK, SYS_RIO and PADS blocks of its three banks, as
 * drivers/pinctrl/pinctrl-rp1.c and the "pinctrl" tool use them
 *
 * Pins are driven from RIO (function 5); other functions drive nothing.  The
 * "in" GPIO lines drive a pin from outside, "out" shows what a pin drives.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/log.h"
#include "qemu/module.h"
#include "hw/irq.h"
#include "hw/misc/rp1.h"
#include "migration/vmstate.h"

#define GPIO_IO_OFFSET      0x00000
#define GPIO_RIO_OFFSET     0x10000
#define GPIO_PADS_OFFSET    0x20000
#define GPIO_REGION_SIZE    0x30000

/* IO_BANK: STATUS and CTRL per pin, then the interrupt registers */
#define IO_INTR             0x100
#define IO_PCIE_INTE        0x11c
#define IO_PCIE_INTF        0x120
#define IO_PCIE_INTS        0x124
#define CTRL_FUNCSEL_MASK   0x1f
#define CTRL_RESET_VALUE    0x9f        /* no function, filter constant 4 */
#define CTRL_EVENT_SHIFT    20          /* raw events; filtered from 24 */
#define CTRL_IRQRESET       (1u << 28)
#define FUNC_SYS_RIO        5
#define STATUS_OUTTOPAD     (1u << 9)
#define STATUS_OETOPAD      (1u << 13)
#define STATUS_INFROMPAD    (1u << 17)
#define STATUS_INTOPERI     (1u << 19)
#define STATUS_IRQCOMBINED  (1u << 28)
#define EVENT_FALLING       1
#define EVENT_RISING        2
#define EVENT_LOW           4
#define EVENT_HIGH          8

/* SYS_RIO */
#define RIO_OUT             0x0
#define RIO_OE              0x4
#define RIO_IN              0x8

/* PADS: a voltage select, then one register per pin */
#define PAD_PDE             (1u << 2)
#define PAD_PUE             (1u << 3)
#define PAD_IE              (1u << 6)
#define PAD_OD              (1u << 7)
#define PAD_RESET_PULL_UP   0x9a
#define PAD_RESET_PULL_DOWN 0x96

static const uint8_t bank_first[RP1_GPIO_BANKS] = { 0, 28, 34 };
static const uint8_t bank_pins[RP1_GPIO_BANKS] = { 28, 6, 20 };

static int rp1_gpio_bank_of(int pin)
{
    return pin >= 34 ? 2 : pin >= 28;
}

/* OUTOVER, OEOVER and INOVER: as is, inverted, forced low, forced high */
static bool rp1_gpio_override(uint32_t ctrl, int shift, bool value)
{
    switch (extract32(ctrl, shift, 2)) {
    case 1:
        return !value;
    case 2:
        return false;
    case 3:
        return true;
    default:
        return value;
    }
}

static bool rp1_gpio_rio_bit(RP1GPIOState *s, const uint32_t *reg, int pin)
{
    int bank = rp1_gpio_bank_of(pin);

    return (s->ctrl[pin] & CTRL_FUNCSEL_MASK) == FUNC_SYS_RIO &&
           (reg[bank] & (1u << (pin - bank_first[bank])));
}

static bool rp1_gpio_output(RP1GPIOState *s, int pin)
{
    return rp1_gpio_override(s->ctrl[pin], 12,
                             rp1_gpio_rio_bit(s, s->rio_out, pin));
}

static bool rp1_gpio_driving(RP1GPIOState *s, int pin)
{
    return rp1_gpio_override(s->ctrl[pin], 14,
                             rp1_gpio_rio_bit(s, s->rio_oe, pin)) &&
           !(s->pad[pin] & PAD_OD);
}

/* The voltage on the pad: what it drives, what drives it, else its pull */
static bool rp1_gpio_pad_level(RP1GPIOState *s, int pin)
{
    if (rp1_gpio_driving(s, pin)) {
        return rp1_gpio_output(s, pin);
    }
    if (s->ext_driven & (1ULL << pin)) {
        return s->ext_level & (1ULL << pin);
    }
    return s->pad[pin] & PAD_PUE;
}

static uint32_t rp1_gpio_events(RP1GPIOState *s, int pin)
{
    bool in = s->input & (1ULL << pin);
    uint32_t events = s->edges[pin] | (in ? EVENT_HIGH : EVENT_LOW);

    /* raw and filtered events are the same: there are no glitches here */
    return (events | events << 4) << CTRL_EVENT_SHIFT;
}

static uint32_t rp1_gpio_pending(RP1GPIOState *s, int bank)
{
    uint32_t pending = 0;

    for (int i = 0; i < bank_pins[bank]; i++) {
        int pin = bank_first[bank] + i;

        if (rp1_gpio_events(s, pin) & s->ctrl[pin] & 0x0ff00000) {
            pending |= 1u << i;
        }
    }
    return pending;
}

static void rp1_gpio_update(RP1GPIOState *s)
{
    for (int pin = 0; pin < RP1_GPIO_PINS; pin++) {
        uint64_t bit = 1ULL << pin;
        bool pad = rp1_gpio_pad_level(s, pin);
        bool in = rp1_gpio_override(s->ctrl[pin], 16,
                                    pad && (s->pad[pin] & PAD_IE));

        if (in != !!(s->input & bit)) {
            s->edges[pin] |= in ? EVENT_RISING : EVENT_FALLING;
            s->input ^= bit;
        }
        qemu_set_irq(s->out[pin], rp1_gpio_driving(s, pin) && pad);
        qemu_set_irq(s->low[pin], rp1_gpio_driving(s, pin) && !pad);
    }
    for (int bank = 0; bank < RP1_GPIO_BANKS; bank++) {
        qemu_set_irq(s->irq[bank],
                     !!((rp1_gpio_pending(s, bank) & s->inte[bank]) |
                        s->intf[bank]));
    }
}

static uint32_t rp1_gpio_status(RP1GPIOState *s, int pin)
{
    bool driving = rp1_gpio_driving(s, pin);
    uint32_t events = rp1_gpio_events(s, pin);
    uint32_t status = events;

    status |= driving ? STATUS_OETOPAD : 0;
    status |= rp1_gpio_output(s, pin) ? STATUS_OUTTOPAD : 0;
    status |= rp1_gpio_pad_level(s, pin) ? STATUS_INFROMPAD : 0;
    status |= s->input & (1ULL << pin) ? STATUS_INTOPERI : 0;
    status |= events & s->ctrl[pin] & 0x0ff00000 ? STATUS_IRQCOMBINED : 0;
    return status;
}

static uint32_t rp1_gpio_io_read(RP1GPIOState *s, int bank, hwaddr reg)
{
    int pin = bank_first[bank] + reg / 8;

    if (reg / 8 < bank_pins[bank]) {
        return reg % 8 ? s->ctrl[pin] : rp1_gpio_status(s, pin);
    }
    switch (reg) {
    case IO_INTR:
        return rp1_gpio_pending(s, bank);
    case IO_PCIE_INTE:
        return s->inte[bank];
    case IO_PCIE_INTF:
        return s->intf[bank];
    case IO_PCIE_INTS:
        return (rp1_gpio_pending(s, bank) & s->inte[bank]) | s->intf[bank];
    default:
        qemu_log_mask(LOG_UNIMP, "rp1-gpio: io register 0x%" HWADDR_PRIx
                      "\n", reg);
        return 0;
    }
}

static void rp1_gpio_io_write(RP1GPIOState *s, int bank, hwaddr reg,
                              uint32_t value, hwaddr alias)
{
    uint32_t mask = MAKE_64BIT_MASK(0, bank_pins[bank]);
    int pin = bank_first[bank] + reg / 8;

    if (reg / 8 < bank_pins[bank]) {
        if (!(reg % 8)) {
            return; /* STATUS is read-only */
        }
        value = rp1_atomic_write(s->ctrl[pin], value, alias);
        if (value & CTRL_IRQRESET) {
            s->edges[pin] = 0;
        }
        s->ctrl[pin] = value & ~CTRL_IRQRESET;
    } else if (reg == IO_PCIE_INTE) {
        s->inte[bank] = rp1_atomic_write(s->inte[bank], value, alias) & mask;
    } else if (reg == IO_PCIE_INTF) {
        s->intf[bank] = rp1_atomic_write(s->intf[bank], value, alias) & mask;
    } else {
        qemu_log_mask(LOG_UNIMP, "rp1-gpio: write of io register 0x%"
                      HWADDR_PRIx "\n", reg);
    }
}

static uint32_t rp1_gpio_rio_read(RP1GPIOState *s, int bank, hwaddr reg)
{
    uint32_t value = 0;

    switch (reg) {
    case RIO_OUT:
        return s->rio_out[bank];
    case RIO_OE:
        return s->rio_oe[bank];
    case RIO_IN:
        for (int i = 0; i < bank_pins[bank]; i++) {
            value |= extract64(s->input, bank_first[bank] + i, 1) << i;
        }
        return value;
    default:
        return 0;
    }
}

static void rp1_gpio_rio_write(RP1GPIOState *s, int bank, hwaddr reg,
                               uint32_t value, hwaddr alias)
{
    uint32_t mask = MAKE_64BIT_MASK(0, bank_pins[bank]);

    if (reg == RIO_OUT) {
        s->rio_out[bank] = rp1_atomic_write(s->rio_out[bank], value,
                                            alias) & mask;
    } else if (reg == RIO_OE) {
        s->rio_oe[bank] = rp1_atomic_write(s->rio_oe[bank], value,
                                           alias) & mask;
    }
}

/* The register of a pin in PADS, or NULL */
static uint32_t *rp1_gpio_pad_reg(RP1GPIOState *s, int bank, hwaddr reg)
{
    if (!reg) {
        return &s->voltage[bank];
    }
    if (reg / 4 - 1 < bank_pins[bank]) {
        return &s->pad[bank_first[bank] + reg / 4 - 1];
    }
    return NULL; /* the Ethernet pads are behind bank 2 */
}

static uint64_t rp1_gpio_read(void *opaque, hwaddr offset, unsigned size)
{
    RP1GPIOState *s = opaque;
    int bank = extract64(offset, 14, 2);
    hwaddr reg = offset % RP1_ALIAS_SIZE;
    uint32_t *pad;

    if (bank >= RP1_GPIO_BANKS) {
        return 0;
    }
    switch (offset & ~(hwaddr)0xffff) {
    case GPIO_IO_OFFSET:
        return rp1_gpio_io_read(s, bank, reg);
    case GPIO_RIO_OFFSET:
        return rp1_gpio_rio_read(s, bank, reg);
    default:
        pad = rp1_gpio_pad_reg(s, bank, reg);
        return pad ? *pad : 0;
    }
}

static void rp1_gpio_write(void *opaque, hwaddr offset, uint64_t value,
                           unsigned size)
{
    RP1GPIOState *s = opaque;
    int bank = extract64(offset, 14, 2);
    hwaddr reg = offset % RP1_ALIAS_SIZE;
    hwaddr alias = offset % RP1_BLOCK_SIZE;
    uint32_t *pad;

    if (bank >= RP1_GPIO_BANKS) {
        return;
    }
    switch (offset & ~(hwaddr)0xffff) {
    case GPIO_IO_OFFSET:
        rp1_gpio_io_write(s, bank, reg, value, alias);
        break;
    case GPIO_RIO_OFFSET:
        rp1_gpio_rio_write(s, bank, reg, value, alias);
        break;
    default:
        pad = rp1_gpio_pad_reg(s, bank, reg);
        if (pad) {
            *pad = rp1_atomic_write(*pad, value, alias);
        }
        break;
    }
    rp1_gpio_update(s);
}

static const MemoryRegionOps rp1_gpio_ops = {
    .read = rp1_gpio_read,
    .write = rp1_gpio_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 4, .max_access_size = 4 },
};

static void rp1_gpio_set(void *opaque, int pin, int level)
{
    RP1GPIOState *s = opaque;

    s->ext_driven |= 1ULL << pin;
    s->ext_level = deposit64(s->ext_level, pin, 1, !!level);
    rp1_gpio_update(s);
}

static void rp1_gpio_reset(DeviceState *dev)
{
    RP1GPIOState *s = RP1_GPIO(dev);

    for (int pin = 0; pin < RP1_GPIO_PINS; pin++) {
        s->ctrl[pin] = CTRL_RESET_VALUE;
        s->pad[pin] = pin <= 8 ? PAD_RESET_PULL_UP : PAD_RESET_PULL_DOWN;
    }
    memset(s->voltage, 0, sizeof(s->voltage));
    memset(s->rio_out, 0, sizeof(s->rio_out));
    memset(s->rio_oe, 0, sizeof(s->rio_oe));
    memset(s->inte, 0, sizeof(s->inte));
    memset(s->intf, 0, sizeof(s->intf));
    s->input = 0;
    rp1_gpio_update(s);
    memset(s->edges, 0, sizeof(s->edges));
}

static void rp1_gpio_init(Object *obj)
{
    RP1GPIOState *s = RP1_GPIO(obj);

    memory_region_init_io(&s->iomem, obj, &rp1_gpio_ops, s, TYPE_RP1_GPIO,
                          GPIO_REGION_SIZE);
    sysbus_init_mmio(SYS_BUS_DEVICE(obj), &s->iomem);
    for (int i = 0; i < RP1_GPIO_BANKS; i++) {
        sysbus_init_irq(SYS_BUS_DEVICE(obj), &s->irq[i]);
    }
    qdev_init_gpio_in_named(DEVICE(obj), rp1_gpio_set, "in", RP1_GPIO_PINS);
    qdev_init_gpio_out_named(DEVICE(obj), s->out, "out", RP1_GPIO_PINS);
    qdev_init_gpio_out_named(DEVICE(obj), s->low, "driven-low",
                             RP1_GPIO_PINS);
}

static const VMStateDescription vmstate_rp1_gpio = {
    .name = TYPE_RP1_GPIO,
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32_ARRAY(ctrl, RP1GPIOState, RP1_GPIO_PINS),
        VMSTATE_UINT32_ARRAY(pad, RP1GPIOState, RP1_GPIO_PINS),
        VMSTATE_UINT32_ARRAY(voltage, RP1GPIOState, RP1_GPIO_BANKS),
        VMSTATE_UINT32_ARRAY(rio_out, RP1GPIOState, RP1_GPIO_BANKS),
        VMSTATE_UINT32_ARRAY(rio_oe, RP1GPIOState, RP1_GPIO_BANKS),
        VMSTATE_UINT32_ARRAY(inte, RP1GPIOState, RP1_GPIO_BANKS),
        VMSTATE_UINT32_ARRAY(intf, RP1GPIOState, RP1_GPIO_BANKS),
        VMSTATE_UINT64(ext_driven, RP1GPIOState),
        VMSTATE_UINT64(ext_level, RP1GPIOState),
        VMSTATE_UINT64(input, RP1GPIOState),
        VMSTATE_UINT8_ARRAY(edges, RP1GPIOState, RP1_GPIO_PINS),
        VMSTATE_END_OF_LIST()
    }
};

static void rp1_gpio_class_init(ObjectClass *oc, void *data)
{
    DeviceClass *dc = DEVICE_CLASS(oc);

    dc->vmsd = &vmstate_rp1_gpio;
    dc->user_creatable = false;
    device_class_set_legacy_reset(dc, rp1_gpio_reset);
}

static const TypeInfo rp1_gpio_types[] = {
    {
        .name          = TYPE_RP1_GPIO,
        .parent        = TYPE_SYS_BUS_DEVICE,
        .instance_size = sizeof(RP1GPIOState),
        .instance_init = rp1_gpio_init,
        .class_init    = rp1_gpio_class_init,
    },
};

DEFINE_TYPES(rp1_gpio_types)
