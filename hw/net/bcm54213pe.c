/*
 * Broadcom BCM54213PE gigabit PHY, as drivers/net/phy/broadcom.c and the
 * generic PHY library of Linux use it
 *
 * Autonegotiation takes no time.  Register values are those read from the PHY
 * of a Raspberry Pi 5.  The shadow and expansion registers keep what is written
 * to them; the LEDs and power features they control are not modelled.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/bitops.h"
#include "hw/net/mii.h"
#include "hw/net/bcm54213pe.h"
#include "migration/vmstate.h"

#define BCM_EXP_DATA        0x15
#define BCM_EXP_SELECT      0x17
#define BCM_AUX_CTL         0x18
#define BCM_AUX_STATUS      0x19
#define BCM_SHADOW          0x1c

#define AUX_STATUS_1000FULL 0xff1d
#define ANLPAR_PARTNER      0xcde1
#define STAT1000_PARTNER    0x3c00
#define SHADOW_WRITE        0x8000
#define AUXCTL_MISC         7
#define AUXCTL_MISC_WRITE   0x8000

static const uint16_t bcm54213pe_defaults[32] = {
    [MII_BMCR] = MII_BMCR_AUTOEN | MII_BMCR_FD | MII_BMCR_SPEED1000,
    [MII_BMSR] = 0x7949,        /* abilities; no link yet */
    [MII_PHYID1] = BCM54213PE_ID >> 16,
    [MII_PHYID2] = BCM54213PE_ID & 0xffff,
    [MII_ANAR] = 0x01e1,
    [MII_ANER] = 0x006f,
    [MII_ANNP] = 0x2001,
    [MII_ANLPRNP] = 0x4006,
    [MII_CTRL1000] = 0x0300,
    [MII_EXTSTAT] = 0x3000,
    [0x10] = 0x1000,
    [0x11] = 0x2301,
    [0x1b] = 0xffff,
};

void bcm54213pe_reset(BCM54213PEState *s)
{
    memcpy(s->regs, bcm54213pe_defaults, sizeof(s->regs));
    memset(s->shadow_1c, 0, sizeof(s->shadow_1c));
    memset(s->shadow_18, 0, sizeof(s->shadow_18));
    memset(s->expansion, 0, sizeof(s->expansion));
    s->link_lost = false;
}

void bcm54213pe_set_held(BCM54213PEState *s, bool held)
{
    if (held && !s->held) {
        bcm54213pe_reset(s);
    }
    s->held = held;
}

void bcm54213pe_link_changed(BCM54213PEState *s, bool down)
{
    s->link_lost |= down;
}

static bool bcm54213pe_link_up(const BCM54213PEState *s, bool cable)
{
    return cable && !(s->regs[MII_BMCR] & MII_BMCR_PDOWN);
}

static uint16_t bcm54213pe_status(BCM54213PEState *s, bool up)
{
    uint16_t status = s->regs[MII_BMSR];

    if (up && !s->link_lost) {
        status |= MII_BMSR_LINK_ST | MII_BMSR_AN_COMP;
    }
    s->link_lost = false;
    return status;
}

uint16_t bcm54213pe_read(BCM54213PEState *s, unsigned reg, bool cable)
{
    bool up = bcm54213pe_link_up(s, cable);

    if (s->held) {
        return 0xffff;
    }
    switch (reg) {
    case MII_BMSR:
        return bcm54213pe_status(s, up);
    case MII_ANLPAR:
        return up ? ANLPAR_PARTNER : 0;
    case MII_STAT1000:
        return up ? STAT1000_PARTNER : 0;
    case BCM_AUX_STATUS:
        return up ? AUX_STATUS_1000FULL : 0;
    case BCM_EXP_DATA:
        return s->expansion[s->regs[BCM_EXP_SELECT] & 0xff];
    default:
        return s->regs[reg];
    }
}

static void bcm54213pe_write_control(BCM54213PEState *s, uint16_t value)
{
    if (value & MII_BMCR_RESET) {
        bcm54213pe_reset(s);
        return;
    }
    s->regs[MII_BMCR] = value & ~MII_BMCR_ANRESTART;
}

/* Bit 15 writes the shadow register; otherwise the write only selects it */
static void bcm54213pe_write_shadow(BCM54213PEState *s, uint16_t value)
{
    unsigned n = extract32(value, 10, 5);

    if (value & SHADOW_WRITE) {
        s->shadow_1c[n] = value & 0x3ff;
    }
    s->regs[BCM_SHADOW] = n << 10 | s->shadow_1c[n];
}

/*
 * The auxiliary control shadow is selected by bits 2:0.  A write of the
 * "misc" selector with bit 15 clear only chooses, by bits 14:12, what a read
 * returns.
 */
static void bcm54213pe_write_aux(BCM54213PEState *s, uint16_t value)
{
    unsigned n = value & 7;

    if (n == AUXCTL_MISC && !(value & AUXCTL_MISC_WRITE)) {
        n = extract32(value, 12, 3);
    } else {
        s->shadow_18[n] = value;
    }
    s->regs[BCM_AUX_CTL] = s->shadow_18[n];
}

void bcm54213pe_write(BCM54213PEState *s, unsigned reg, uint16_t value)
{
    if (s->held) {
        return;
    }
    switch (reg) {
    case MII_BMCR:
        bcm54213pe_write_control(s, value);
        break;
    case MII_BMSR:
    case MII_PHYID1:
    case MII_PHYID2:
    case MII_ANLPAR:
    case MII_STAT1000:
    case MII_EXTSTAT:
    case BCM_AUX_STATUS:
        break;
    case BCM_EXP_DATA:
        s->expansion[s->regs[BCM_EXP_SELECT] & 0xff] = value;
        break;
    case BCM_AUX_CTL:
        bcm54213pe_write_aux(s, value);
        break;
    case BCM_SHADOW:
        bcm54213pe_write_shadow(s, value);
        break;
    default:
        s->regs[reg] = value;
        break;
    }
}

bool bcm54213pe_loopback(const BCM54213PEState *s)
{
    return s->regs[MII_BMCR] & MII_BMCR_LOOPBACK;
}

const VMStateDescription vmstate_bcm54213pe = {
    .name = "bcm54213pe",
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT16_ARRAY(regs, BCM54213PEState, 32),
        VMSTATE_UINT16_ARRAY(shadow_1c, BCM54213PEState, 32),
        VMSTATE_UINT16_ARRAY(shadow_18, BCM54213PEState, 8),
        VMSTATE_UINT16_ARRAY(expansion, BCM54213PEState, 256),
        VMSTATE_BOOL(held, BCM54213PEState),
        VMSTATE_BOOL(link_lost, BCM54213PEState),
        VMSTATE_END_OF_LIST()
    }
};
