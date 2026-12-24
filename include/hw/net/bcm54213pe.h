/*
 * Broadcom BCM54213PE gigabit PHY, the one of the Raspberry Pi 5
 *
 * The registers behind an MDIO address; the MAC that owns the bus keeps the
 * state.  The other end always offers 1000BASE-T full duplex.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef HW_NET_BCM54213PE_H
#define HW_NET_BCM54213PE_H

#define BCM54213PE_ID           0x600d84a2

typedef struct BCM54213PEState {
    uint16_t regs[32];
    uint16_t shadow_1c[32];     /* behind register 0x1c */
    uint16_t shadow_18[8];      /* behind register 0x18 */
    uint16_t expansion[256];    /* behind registers 0x17 and 0x15 */
    bool held;                  /* by the reset pin */
    bool link_lost;             /* latched until the status is read */
} BCM54213PEState;

extern const VMStateDescription vmstate_bcm54213pe;

void bcm54213pe_reset(BCM54213PEState *s);
void bcm54213pe_set_held(BCM54213PEState *s, bool held);
void bcm54213pe_link_changed(BCM54213PEState *s, bool down);
uint16_t bcm54213pe_read(BCM54213PEState *s, unsigned reg, bool cable);
void bcm54213pe_write(BCM54213PEState *s, unsigned reg, uint16_t value);
bool bcm54213pe_loopback(const BCM54213PEState *s);

#endif
