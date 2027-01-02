/*
 * QTest testcase for RP1 dual DWC3 xHCI USB controllers
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/units.h"
#include "rp1-test.h"

#define RP1_USB0_BASE       (RP1_BAR1 + 0x200000)
#define RP1_USB1_BASE       (RP1_BAR1 + 0x300000)
#define DWC3_GLOBAL_OFFSET  0xc100
#define DWC3_GCTL           (DWC3_GLOBAL_OFFSET + 0x10)
#define DWC3_GSNPSID        (DWC3_GLOBAL_OFFSET + 0x20)
#define DWC3_GHWPARAMS0     (DWC3_GLOBAL_OFFSET + 0x40)

#define XHCI_CAPLENGTH      0x00
#define XHCI_HCIVERSION     0x02
#define XHCI_HCSPARAMS1     0x04
#define XHCI_USBCMD         0x00
#define XHCI_USBSTS         0x04
#define XHCI_USBSTS_HCE     (1u << 12)
#define XHCI_ERSTSZ_0       0x28
#define XHCI_ERSTBA_LO_0    0x30
#define XHCI_ERSTBA_HI_0    0x34

static void check_controller(QTestState *qts, uint64_t base)
{
    uint32_t cap = qtest_readl(qts, base + XHCI_CAPLENGTH);
    uint32_t hcsparams1 = qtest_readl(qts, base + XHCI_HCSPARAMS1);
    uint32_t snpsid = qtest_readl(qts, base + DWC3_GSNPSID);
    uint32_t hwparams0 = qtest_readl(qts, base + DWC3_GHWPARAMS0);
    uint32_t max_ports = (hcsparams1 >> 24) & 0xff;
    uint32_t max_slots = hcsparams1 & 0xff;

    /* xHCI CAPLENGTH non-zero, HCIVERSION 1.00 (0x0100) */
    g_assert_cmpuint(cap & 0xff, >, 0);
    g_assert_cmphex(cap >> 16, ==, 0x0100);
    /* 2x USB2 + 1x USB3 root port per controller (real Pi 5 topology) */
    g_assert_cmpuint(max_ports, ==, 3);
    /* 32 device slots per controller (matches real RP1 DWC3) */
    g_assert_cmpuint(max_slots, ==, 32);
    /* DWC3 core ID and host mode (mode == 1) */
    g_assert_cmphex(snpsid, !=, 0);
    g_assert_cmpuint(hwparams0 & 0x7, ==, 1);
}

static void test_usb_probe(void)
{
    QTestState *qts = qtest_init("-machine raspi5b");

    rp1_bring_up(qts);
    check_controller(qts, RP1_USB0_BASE);
    check_controller(qts, RP1_USB1_BASE);
    qtest_quit(qts);
}

static void test_usb_reset(void)
{
    QTestState *qts = qtest_init("-machine raspi5b");
    uint32_t orig_gctl;

    rp1_bring_up(qts);
    orig_gctl = qtest_readl(qts, RP1_USB0_BASE + DWC3_GCTL);
    qtest_writel(qts, RP1_USB0_BASE + DWC3_GCTL, orig_gctl ^ (1u << 11));
    qtest_writel(qts, RP1_USB0_BASE + DWC3_GCTL, orig_gctl);
    g_assert_cmphex(qtest_readl(qts, RP1_USB0_BASE + DWC3_GCTL), ==,
                    orig_gctl);
    qtest_quit(qts);
}

static void test_usb_erstba_order(void)
{
    QTestState *qts = qtest_init("-machine raspi5b");
    uint32_t cap, op, rt, usbsts;

    rp1_bring_up(qts);
    cap = qtest_readl(qts, RP1_USB0_BASE + XHCI_CAPLENGTH);
    op = cap & 0xff;
    rt = qtest_readl(qts, RP1_USB0_BASE + 0x18) & ~0x1f;

    /* Halted: write ERSTBA_HI before ERSTBA_LO (Linux 6.18 order) */
    qtest_writel(qts, 0x0372c000, 0x0372d000);
    qtest_writel(qts, 0x0372c004, 0x10);
    qtest_writel(qts, 0x0372c008, 64);
    qtest_writel(qts, 0x0372c00c, 0);
    qtest_writel(qts, RP1_USB0_BASE + rt + XHCI_ERSTSZ_0, 1);
    qtest_writel(qts, RP1_USB0_BASE + rt + XHCI_ERSTBA_HI_0, 0x10);
    qtest_writel(qts, RP1_USB0_BASE + rt + XHCI_ERSTBA_LO_0, 0x0372c000);
    usbsts = qtest_readl(qts, RP1_USB0_BASE + op + XHCI_USBSTS);
    g_assert_cmphex(usbsts & XHCI_USBSTS_HCE, ==, 0);

    /* Start controller and verify HCE stays clear */
    qtest_writel(qts, RP1_USB0_BASE + op + XHCI_USBCMD, 1);
    usbsts = qtest_readl(qts, RP1_USB0_BASE + op + XHCI_USBSTS);
    g_assert_cmphex(usbsts & XHCI_USBSTS_HCE, ==, 0);
    qtest_quit(qts);
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);
    qtest_add_func("/rp1/usb/probe", test_usb_probe);
    qtest_add_func("/rp1/usb/reset", test_usb_reset);
    qtest_add_func("/rp1/usb/erstba-order", test_usb_erstba_order);
    return g_test_run();
}
