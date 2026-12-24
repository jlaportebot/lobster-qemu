/*
 * QTest testcase for the BCM2712 PCIe root complex and its bridge resets
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/units.h"
#include "rp1-test.h"

static void test_root_port(void)
{
    QTestState *qts = qtest_init("-machine raspi5b");

    g_assert_cmphex(pcie_config_read(qts, PCIE2_BASE, 0, 0), ==, 0x271214e4);
    g_assert_cmphex(pcie_config_read(qts, PCIE2_BASE, 0, 8), ==, 0x06040030);
    g_assert_cmphex(pcie_config_read(qts, PCIE1_BASE, 0, 0), ==, 0x271214e4);
    /* PM at 0x48, then PCI Express at 0xac, a root port */
    g_assert_cmphex(pcie_config_read(qts, PCIE2_BASE, 0, 0x34) & 0xff, ==,
                    0x48);
    g_assert_cmphex(pcie_config_read(qts, PCIE2_BASE, 0, 0x48) & 0xffff, ==,
                    0xac01);
    g_assert_cmphex(pcie_config_read(qts, PCIE2_BASE, 0, 0xac), ==,
                    0x00420010);
    /* LnkCap: 5 GT/s x4; the driver reads it through PRIV1 too */
    g_assert_cmphex(pcie_config_read(qts, PCIE2_BASE, 0, 0xb8), ==,
                    0x0064c842);
    g_assert_cmphex(pcie_config_read(qts, PCIE2_BASE, 0, 0x4dc), ==,
                    0x0064c842);
    qtest_quit(qts);
}

/* AER heads the extended capabilities of port and RP1, as on the board */
static void test_extended_config(void)
{
    QTestState *qts = qtest_init("-machine raspi5b");

    rp1_bring_up(qts);
    g_assert_cmphex(pcie_config_read(qts, PCIE2_BASE, 0, 0x100) & 0xfffff,
                    ==, 0x10001);
    g_assert_cmphex(pcie_config_read(qts, PCIE2_BASE, 1, 0x100), ==, 0x20001);
    /* the port has no I/O window at all */
    g_assert_cmphex(pcie_config_read(qts, PCIE2_BASE, 0, 0x1c), ==, 0);
    qtest_quit(qts);
}

static void test_link_follows_resets(void)
{
    QTestState *qts = qtest_init("-machine raspi5b");
    uint32_t status;

    status = qtest_readl(qts, PCIE2_BASE + PCIE_MISC_STATUS);
    g_assert_cmphex(status & (PCIE_STATUS_LINK | PCIE_STATUS_RC), ==,
                    PCIE_STATUS_RC);
    /* without a link no endpoint answers */
    g_assert_cmphex(pcie_config_read(qts, PCIE2_BASE, 1, 0), ==, 0xffffffff);

    rp1_bring_up(qts);
    status = qtest_readl(qts, PCIE2_BASE + PCIE_MISC_STATUS);
    g_assert_cmphex(status & PCIE_STATUS_LINK, ==, PCIE_STATUS_LINK);
    g_assert_cmphex(pcie_config_read(qts, PCIE2_BASE, 1, 0), ==, 0x00011de4);

    pcie_bridge_reset(qts, 0x2c, true);
    status = qtest_readl(qts, PCIE2_BASE + PCIE_MISC_STATUS);
    g_assert_cmphex(status & PCIE_STATUS_LINK, ==, 0);
    pcie_bridge_reset(qts, 0x2c, false);
    g_assert_cmphex(qtest_readl(qts, PCIE2_BASE + PCIE_MISC_CTRL), ==, 0);
    qtest_quit(qts);
}

static void test_empty_slot(void)
{
    QTestState *qts = qtest_init("-machine raspi5b");

    qtest_writel(qts, PCIE1_BASE + PCIE_MISC_CTRL, PCIE_MISC_PERSTB);
    g_assert_cmphex(qtest_readl(qts, PCIE1_BASE + PCIE_MISC_STATUS) &
                    PCIE_STATUS_LINK, ==, 0);
    qtest_quit(qts);
}

static void test_added_device(void)
{
    QTestState *qts = qtest_init("-machine raspi5b "
                                 "-device pci-testdev,bus=pcie.1");

    qtest_writel(qts, PCIE1_BASE + PCIE_MISC_CTRL, PCIE_MISC_PERSTB);
    g_assert_cmphex(qtest_readl(qts, PCIE1_BASE + PCIE_MISC_STATUS) &
                    PCIE_STATUS_LINK, ==, PCIE_STATUS_LINK);
    pcie_config_write(qts, PCIE1_BASE, 0, 0x18, 0x00010100);
    g_assert_cmphex(pcie_config_read(qts, PCIE1_BASE, 1, 0), ==, 0x00051b36);
    qtest_quit(qts);
}

/* The CPU window is whatever the driver programs, wherever it programs it */
static void test_outbound_window(void)
{
    QTestState *qts = qtest_init("-machine raspi5b");
    uint64_t chip_id = 0;

    rp1_bring_up(qts);
    g_assert_cmphex(qtest_readl(qts, RP1_BAR1 + chip_id), ==, 0x20001927);

    /* move the window: CPU 0x1800000000 shows PCI address 0 */
    pcie_outbound_window(qts, PCIE2_BASE, 0, 0x1800000000ULL, 0, 4 * GiB);
    g_assert_cmphex(qtest_readl(qts, 0x1800000000ULL), ==, 0x20001927);
    g_assert_cmphex(qtest_readl(qts, RP1_BAR1), ==, 0);

    /* and with an offset on the PCI side */
    pcie_outbound_window(qts, PCIE2_BASE, 1, 0x1900000000ULL, 0x400000,
                         1 * MiB);
    qtest_writel(qts, 0x1800400000ULL, 0x1234abcd);
    g_assert_cmphex(qtest_readl(qts, 0x1900000000ULL), ==, 0x1234abcd);
    qtest_quit(qts);
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);
    qtest_add_func("/bcm2712-pcie/root-port", test_root_port);
    qtest_add_func("/bcm2712-pcie/extended-config", test_extended_config);
    qtest_add_func("/bcm2712-pcie/link", test_link_follows_resets);
    qtest_add_func("/bcm2712-pcie/empty-slot", test_empty_slot);
    qtest_add_func("/bcm2712-pcie/added-device", test_added_device);
    qtest_add_func("/bcm2712-pcie/outbound", test_outbound_window);
    return g_test_run();
}
