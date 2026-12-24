/*
 * QTest testcase for the BCM2712 MIP (MSI-X to GIC SPI)
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/units.h"
#include "rp1-test.h"

static void test_raise_and_mask(void)
{
    QTestState *qts = qtest_init("-machine raspi5b");

    qtest_writel(qts, MIP0_BASE + 0x40, 0);
    qtest_writel(qts, MIP0_BASE + 0x50, 0);
    gic_watch_spi(qts, 128 + 6);
    gic_watch_spi(qts, 128 + 63);
    qtest_writel(qts, MIP0_BASE, 6);
    g_assert_true(gic_spi_pending(qts, 128 + 6));
    g_assert_false(gic_spi_pending(qts, 128 + 63));
    qtest_writel(qts, MIP0_BASE, 63);
    g_assert_true(gic_spi_pending(qts, 128 + 63));

    /* a masked vector waits */
    qtest_writel(qts, MIP0_BASE + 0x40, 1u << 7);
    gic_watch_spi(qts, 128 + 7);
    qtest_writel(qts, MIP0_BASE, 7);
    g_assert_false(gic_spi_pending(qts, 128 + 7));
    g_assert_cmphex(qtest_readl(qts, MIP0_BASE + 0x80), ==, 1u << 7);
    qtest_writel(qts, MIP0_BASE + 0x40, 0);
    g_assert_true(gic_spi_pending(qts, 128 + 7));
    g_assert_cmphex(qtest_readl(qts, MIP0_BASE + 0x80), ==, 0);

    /* out of range: nothing happens */
    qtest_writel(qts, MIP0_BASE, 64);
    qtest_writel(qts, MIP0_BASE, 0xffffffff);
    qtest_quit(qts);
}

/* mip1: vectors 8..15, on SPI 247 + vector */
static void test_second_mip(void)
{
    QTestState *qts = qtest_init("-machine raspi5b");

    qtest_writel(qts, MIP1_BASE + 0x40, 0);
    gic_watch_spi(qts, 247 + 8);
    qtest_writel(qts, MIP1_BASE, 8);
    g_assert_true(gic_spi_pending(qts, 247 + 8));
    qtest_quit(qts);
}

/* An endpoint write reaches the MIP only through an inbound window */
static void test_msi_from_endpoint(void)
{
    QTestState *qts = qtest_init("-machine raspi5b");

    rp1_bring_up(qts);
    rp1_msix_setup(qts);
    gic_watch_spi(qts, 128 + 40);
    qtest_writel(qts, RP1_APBS + RP1_APBS_SET + 8 + 4 * 40, 0x3);
    g_assert_true(rp1_vector_taken(qts, 40));

    /* close the window: the write goes nowhere */
    qtest_writel(qts, PCIE2_BASE + 0x402c + 16, 0);
    qtest_writel(qts, RP1_APBS + RP1_APBS_CLR + 8 + 4 * 40, 0x3);
    qtest_writel(qts, RP1_APBS + RP1_APBS_SET + 8 + 4 * 40, 0x3);
    g_assert_false(gic_spi_pending(qts, 128 + 40));
    qtest_quit(qts);
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);
    qtest_add_func("/bcm2712-mip/raise-mask", test_raise_and_mask);
    qtest_add_func("/bcm2712-mip/mip1", test_second_mip);
    qtest_add_func("/bcm2712-mip/msi-from-endpoint", test_msi_from_endpoint);
    return g_test_run();
}
