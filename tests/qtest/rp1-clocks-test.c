/*
 * QTest testcase for the RP1 clocks and PLLs, as clk-rp1.c uses them
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/units.h"
#include "rp1-test.h"

#define CLOCKS      (RP1_BAR1 + 0x18000)
#define PLL_SYS_CS  (CLOCKS + 0x8000)
#define PLL_SYS_PWR (CLOCKS + 0x8004)
#define PLL_SYS_FB  (CLOCKS + 0x8008)
#define PLL_SYS_PRIM (CLOCKS + 0x8010)
#define PLL_SYS_SEC (CLOCKS + 0x8014)
#define LOCK        (1u << 31)
#define CLK_UART    (CLOCKS + 0x54)
#define ALIAS_XOR   0x1000
#define ALIAS_SET   0x2000
#define ALIAS_CLR   0x3000

static void test_pll_lock(void)
{
    QTestState *qts = qtest_init("-machine raspi5b");

    rp1_bring_up(qts);
    /* running as the firmware leaves it, with usable dividers */
    g_assert_cmphex(qtest_readl(qts, PLL_SYS_CS) & LOCK, ==, LOCK);
    g_assert_cmphex(qtest_readl(qts, PLL_SYS_PRIM) & 0x77000, !=, 0);
    g_assert_cmphex(qtest_readl(qts, PLL_SYS_SEC) & LOCK, ==, LOCK); /* IMPL */

    qtest_writel(qts, PLL_SYS_PWR, 0x3f);
    g_assert_cmphex(qtest_readl(qts, PLL_SYS_CS) & LOCK, ==, 0);
    qtest_writel(qts, PLL_SYS_CS, 1);
    qtest_writel(qts, PLL_SYS_FB, 20);
    qtest_writel(qts, PLL_SYS_PWR, 0x4);
    g_assert_cmphex(qtest_readl(qts, PLL_SYS_CS), ==, LOCK | 1);
    g_assert_cmpuint(qtest_readl(qts, PLL_SYS_FB), ==, 20);
    qtest_quit(qts);
}

static void test_clock_mux(void)
{
    QTestState *qts = qtest_init("-machine raspi5b");

    rp1_bring_up(qts);
    /* SEL is the one-hot of the source in CTRL */
    qtest_writel(qts, CLK_UART, 0x800 | (2 << 5));
    g_assert_cmphex(qtest_readl(qts, CLK_UART + 0xc), ==, 1);
    qtest_writel(qts, CLK_UART + ALIAS_SET, 1);
    g_assert_cmphex(qtest_readl(qts, CLK_UART + 0xc), ==, 2);
    qtest_writel(qts, CLK_UART + ALIAS_CLR, 0x800);
    g_assert_cmphex(qtest_readl(qts, CLK_UART), ==, (2 << 5) | 1);
    qtest_writel(qts, CLK_UART + ALIAS_XOR, 0x3);
    g_assert_cmphex(qtest_readl(qts, CLK_UART), ==, (2 << 5) | 2);
    /* video bank */
    qtest_writel(qts, CLOCKS + 0x4004, 7);
    g_assert_cmpuint(qtest_readl(qts, CLOCKS + 0x4004), ==, 7);
    qtest_system_reset(qts);
    rp1_bring_up(qts);
    g_assert_cmphex(qtest_readl(qts, CLOCKS + 0x4004), !=, 7);
    qtest_quit(qts);
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);
    qtest_add_func("/rp1-clocks/pll-lock", test_pll_lock);
    qtest_add_func("/rp1-clocks/mux", test_clock_mux);
    return g_test_run();
}
