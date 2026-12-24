/*
 * RP1 clocks and PLLs, as drivers/clk/clk-rp1.c uses them
 *
 * The registers hold what is written, so that every rate the guest computes
 * from them is the one it set.  What the hardware adds is modelled: a PLL
 * reports lock while its core is powered, a clock mux reports the source its
 * control register selects, and the secondary dividers say they exist.
 * Reset values are those of PLLs the firmware has started.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/module.h"
#include "hw/misc/rp1.h"
#include "migration/vmstate.h"

#define BANK_CLOCKS     0
#define BANK_VIDEO      1
#define BANK_PLL_SYS    2
#define BANK_PLL_AUDIO  3
#define BANK_PLL_VIDEO  4

#define PLL_CS          0x00
#define PLL_PWR         0x04
#define PLL_FBDIV_INT   0x08
#define PLL_FBDIV_FRAC  0x0c
#define PLL_PRIM        0x10
#define PLL_SEC         0x14
#define PLL_CS_LOCK     (1u << 31)
#define PLL_PWR_PD      (1u << 0)
#define PLL_PWR_DSMPD   (1u << 2)
#define PLL_PWR_VCOPD   (1u << 5)
#define PLL_SEC_IMPL    (1u << 31)

/* a clock is CTRL, DIV_INT, DIV_FRAC, SEL */
#define CLOCK_STRIDE    0x10
#define CLOCK_SEL       0x0c
#define CLOCKS_FIRST    0x14
#define CLOCKS_LAST     0x1c4
#define CLOCK_SRC_MASK  0x1f

#define REG(s, bank, offset) ((s)->regs[bank][(offset) / 4])

static bool rp1_clocks_is_sel(int bank, hwaddr reg)
{
    if (bank == BANK_VIDEO) {
        return reg < 0x40 && reg % CLOCK_STRIDE == CLOCK_SEL;
    }
    return bank == BANK_CLOCKS && reg >= CLOCKS_FIRST + CLOCK_SEL &&
           reg <= CLOCKS_LAST + CLOCK_SEL &&
           (reg - CLOCKS_FIRST) % CLOCK_STRIDE == CLOCK_SEL;
}

static uint64_t rp1_clocks_read(void *opaque, hwaddr offset, unsigned size)
{
    RP1ClocksState *s = opaque;
    int bank = offset / RP1_BLOCK_SIZE;
    hwaddr reg = offset % RP1_ALIAS_SIZE;
    uint32_t value = REG(s, bank, reg);

    if (rp1_clocks_is_sel(bank, reg)) {
        /* one-hot */
        return 1u << (REG(s, bank, reg - CLOCK_SEL) & CLOCK_SRC_MASK);
    }
    if (bank >= BANK_PLL_SYS && reg == PLL_CS &&
        !(REG(s, bank, PLL_PWR) & (PLL_PWR_PD | PLL_PWR_VCOPD))) {
        value |= PLL_CS_LOCK;
    }
    if (bank >= BANK_PLL_SYS && reg == PLL_SEC) {
        value |= PLL_SEC_IMPL;
    }
    return value;
}

static void rp1_clocks_write(void *opaque, hwaddr offset, uint64_t value,
                             unsigned size)
{
    RP1ClocksState *s = opaque;
    int bank = offset / RP1_BLOCK_SIZE;
    hwaddr reg = offset % RP1_ALIAS_SIZE;

    REG(s, bank, reg) = rp1_atomic_write(REG(s, bank, reg), value,
                                         offset % RP1_BLOCK_SIZE);
}

static const MemoryRegionOps rp1_clocks_ops = {
    .read = rp1_clocks_read,
    .write = rp1_clocks_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 4, .max_access_size = 4 },
};

static void rp1_clocks_preset_pll(RP1ClocksState *s, int bank, uint32_t fbdiv,
                                  uint32_t frac, uint32_t prim, uint32_t sec)
{
    REG(s, bank, PLL_CS) = 1; /* reference divider */
    REG(s, bank, PLL_PWR) = frac ? 0 : PLL_PWR_DSMPD;
    REG(s, bank, PLL_FBDIV_INT) = fbdiv;
    REG(s, bank, PLL_FBDIV_FRAC) = frac;
    REG(s, bank, PLL_PRIM) = prim;
    REG(s, bank, PLL_SEC) = sec << 8;
}

static void rp1_clocks_reset(DeviceState *dev)
{
    RP1ClocksState *s = RP1_CLOCKS(dev);

    memset(s->regs, 0, sizeof(s->regs));
    /* from the 50 MHz crystal: 1 GHz, 1.536 GHz and 1.5 GHz */
    rp1_clocks_preset_pll(s, BANK_PLL_SYS, 20, 0, 0x51010, 8);
    rp1_clocks_preset_pll(s, BANK_PLL_AUDIO, 30, 0xb851ec, 0x55000, 10);
    rp1_clocks_preset_pll(s, BANK_PLL_VIDEO, 30, 0, 0x71000, 8);
}

static void rp1_clocks_init(Object *obj)
{
    RP1ClocksState *s = RP1_CLOCKS(obj);

    memory_region_init_io(&s->iomem, obj, &rp1_clocks_ops, s, TYPE_RP1_CLOCKS,
                          RP1_CLOCKS_BANKS * RP1_BLOCK_SIZE);
    sysbus_init_mmio(SYS_BUS_DEVICE(obj), &s->iomem);
}

static const VMStateDescription vmstate_rp1_clocks = {
    .name = TYPE_RP1_CLOCKS,
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32_2DARRAY(regs, RP1ClocksState, RP1_CLOCKS_BANKS,
                               RP1_ALIAS_SIZE / 4),
        VMSTATE_END_OF_LIST()
    }
};

static void rp1_clocks_class_init(ObjectClass *oc, void *data)
{
    DeviceClass *dc = DEVICE_CLASS(oc);

    dc->vmsd = &vmstate_rp1_clocks;
    dc->user_creatable = false;
    device_class_set_legacy_reset(dc, rp1_clocks_reset);
}

static const TypeInfo rp1_clocks_types[] = {
    {
        .name          = TYPE_RP1_CLOCKS,
        .parent        = TYPE_SYS_BUS_DEVICE,
        .instance_size = sizeof(RP1ClocksState),
        .instance_init = rp1_clocks_init,
        .class_init    = rp1_clocks_class_init,
    },
};

DEFINE_TYPES(rp1_clocks_types)
