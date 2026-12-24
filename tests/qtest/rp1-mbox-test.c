/*
 * QTest testcase for the RP1 mailbox and the firmware behind it, as
 * rp1-mailbox.c and rp1-fw.c use them
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/units.h"
#include "rp1-test.h"

#define SYSCFG      (RP1_BAR1 + 0x8000)
#define PROC_SET    (SYSCFG + 0x2000 + 0x8)
#define EVENTS      (SYSCFG + 0xc)
#define EVENTS_CLR  (SYSCFG + 0x3000 + 0xc)
#define IRQ_EN_SET  (SYSCFG + 0x2000 + 0x10)
#define IRQ_STATUS  (SYSCFG + 0x14)
#define SHMEM       (RP1_BAR2 + 0xff00)
#define GET_VERSION 1
#define GET_FEATURE 2
#define FOURCC_PIO  0x50494f20

static uint32_t request(QTestState *qts, int op, const uint32_t *data, int n)
{
    for (int i = 0; i < n; i++) {
        qtest_writel(qts, SHMEM + 4 + 4 * i, data[i]);
    }
    qtest_writel(qts, SHMEM, op << 16 | n * 4);
    qtest_writel(qts, PROC_SET, 1);
    return qtest_readl(qts, SHMEM);
}

static void test_firmware(void)
{
    QTestState *qts = qtest_init("-machine raspi5b");
    uint32_t fourcc = FOURCC_PIO;

    rp1_bring_up(qts);
    rp1_msix_setup(qts);
    gic_watch_spi(qts, 128 + 58);
    qtest_writel(qts, RP1_APBS + 8 + 4 * 58, 8 | 1);
    qtest_writel(qts, IRQ_EN_SET, 1);

    g_assert_cmpuint(request(qts, GET_VERSION, NULL, 0), ==, 20);
    g_assert_cmphex(qtest_readl(qts, IRQ_STATUS), ==, 1);
    g_assert_true(rp1_vector_taken(qts, 58));
    qtest_writel(qts, EVENTS_CLR, 1);
    g_assert_cmphex(qtest_readl(qts, EVENTS), ==, 0);
    g_assert_cmphex(qtest_readl(qts, IRQ_STATUS), ==, 0);

    g_assert_cmpuint(request(qts, GET_FEATURE, &fourcc, 1), ==, 8);
    /* no PIO: the driver must not offer a device that cannot work */
    g_assert_cmpuint(qtest_readl(qts, SHMEM + 4), ==, 0);
    g_assert_cmpuint(qtest_readl(qts, SHMEM + 8), ==, 0);

    /* an operation it does not know is refused, not faked */
    g_assert_cmpint((int32_t)request(qts, 0x1234, NULL, 0), <, 0);
    qtest_quit(qts);
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);
    qtest_add_func("/rp1-mbox/firmware", test_firmware);
    return g_test_run();
}
