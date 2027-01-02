/*
 * QTest testcase for the RP1 UARTs, and for the DMA controller and ADC,
 * which are modelled only as far as their drivers' probe goes
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/units.h"
#include "rp1-test.h"

#define UART(n)     (RP1_BAR1 + 0x30000 + (n) * 0x4000)
#define UARTFR      0x18
#define UARTIMSC    0x38
#define UART_TXRIS  0x20
#define DMA         (RP1_BAR1 + 0x188000)
#define ADC         (RP1_BAR1 + 0xc8000)

static void test_uarts(void)
{
    QTestState *qts = qtest_init("-machine raspi5b");
    static const int vector[] = { 25, 42, 43, 44, 45, 46 };

    rp1_bring_up(qts);
    rp1_msix_setup(qts);
    for (int i = 0; i < 6; i++) {
        /* PL011 identification */
        g_assert_cmphex(qtest_readl(qts, UART(i) + 0xfe0), ==, 0x11);
        g_assert_cmphex(qtest_readl(qts, UART(i) + UARTFR) & 0x80, ==, 0x80);
        gic_watch_spi(qts, 128 + vector[i]);
        qtest_writel(qts, RP1_APBS + 8 + 4 * vector[i], 8 | 1);
        qtest_writel(qts, UART(i) + 0x30, 0x301); /* enable, tx, rx */
        qtest_writel(qts, UART(i) + UARTIMSC, UART_TXRIS);
        qtest_writel(qts, UART(i), 'x');
        g_assert_true(rp1_vector_taken(qts, vector[i]));
    }
    qtest_quit(qts);
}

static void test_probe_only(void)
{
    QTestState *qts = qtest_init("-machine raspi5b");

    rp1_bring_up(qts);
    /* dw-axi-dmac: the driver waits for DMAC_RESET to clear */
    qtest_writel(qts, DMA + 0x58, 1);
    g_assert_cmphex(qtest_readl(qts, DMA + 0x58), ==, 0);
    qtest_writel(qts, DMA + 0x10, 3);
    g_assert_cmphex(qtest_readl(qts, DMA + 0x10), ==, 3);

    /* ADC: ready, and the temperature channel reads about 45 C */
    qtest_writel(qts, ADC, 1 | 2 | (4 << 12) | 4);
    g_assert_cmphex(qtest_readl(qts, ADC) & 0x300, ==, 0x100);
    g_assert_cmpuint(qtest_readl(qts, ADC + 4), >, 800);
    g_assert_cmpuint(qtest_readl(qts, ADC + 4), <, 880);
    qtest_quit(qts);
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);
    qtest_add_func("/rp1-periph/uarts", test_uarts);
    qtest_add_func("/rp1-periph/probe-only", test_probe_only);
    return g_test_run();
}
