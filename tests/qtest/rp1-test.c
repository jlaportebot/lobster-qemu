/*
 * QTest testcase for RP1: the PCI function and its interrupt block
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/units.h"
#include "qobject/qdict.h"
#include "rp1-test.h"

#define CFG(n)      (RP1_APBS + 8 + 4 * (n))
#define CFG_SET(n)  (CFG(n) + RP1_APBS_SET)
#define CFG_CLR(n)  (CFG(n) + RP1_APBS_CLR)
#define ENABLE      1
#define TEST        2
#define IACK        4
#define IACK_EN     8

static void test_identity(void)
{
    QTestState *qts = qtest_init("-machine raspi5b");

    rp1_bring_up(qts);
    g_assert_cmphex(pcie_config_read(qts, PCIE2_BASE, 1, 0), ==, 0x00011de4);
    g_assert_cmphex(pcie_config_read(qts, PCIE2_BASE, 1, 8), ==, 0x02000000);
    g_assert_cmphex(pcie_config_read(qts, PCIE2_BASE, 1, 0x2c), ==, 0);
    /* PM 0x40, Express 0x70, MSI-X 0xb0 with 61 vectors */
    g_assert_cmphex(pcie_config_read(qts, PCIE2_BASE, 1, 0x34) & 0xff, ==,
                    0x40);
    g_assert_cmphex(pcie_config_read(qts, PCIE2_BASE, 1, 0x40) & 0xffff, ==,
                    0x7001);
    g_assert_cmphex(pcie_config_read(qts, PCIE2_BASE, 1, 0x70) & 0xffff, ==,
                    0xb010);
    g_assert_cmphex(pcie_config_read(qts, PCIE2_BASE, 1, 0xb0), ==,
                    0x003c0011);
    g_assert_cmphex(pcie_config_read(qts, PCIE2_BASE, 1, 0xb8), ==, 0x2000);
    /* chip id (C0) and platform (ASIC) */
    g_assert_cmphex(qtest_readl(qts, RP1_BAR1), ==, 0x20001927);
    g_assert_cmphex(qtest_readl(qts, RP1_BAR1 + 4), ==, 2);
    /* SRAM */
    qtest_writel(qts, RP1_BAR2 + 0xfffc, 0xcafef00d);
    g_assert_cmphex(qtest_readl(qts, RP1_BAR2 + 0xfffc), ==, 0xcafef00d);
    /* what is not modelled reads as zero */
    g_assert_cmphex(qtest_readl(qts, RP1_BAR1 + 0x3f0000), ==, 0);
    qtest_quit(qts);
}

static void test_bar_sizes(void)
{
    QTestState *qts = qtest_init("-machine raspi5b");
    static const uint32_t size[] = { 16 * KiB, 4 * MiB, 64 * KiB };

    rp1_bring_up(qts);
    for (int i = 0; i < 3; i++) {
        pcie_config_write(qts, PCIE2_BASE, 1, 0x10 + 4 * i, 0xffffffff);
        g_assert_cmphex(pcie_config_read(qts, PCIE2_BASE, 1, 0x10 + 4 * i),
                        ==, ~(size[i] - 1));
    }
    qtest_quit(qts);
}

static void test_edge_and_level(void)
{
    QTestState *qts = qtest_init("-machine raspi5b");

    rp1_bring_up(qts);
    rp1_msix_setup(qts);

    /* edge: one message per rising source */
    gic_watch_spi(qts, 128 + 31);
    qtest_writel(qts, CFG_SET(31), TEST);
    g_assert_false(rp1_vector_taken(qts, 31)); /* not enabled */
    qtest_writel(qts, CFG_SET(31), ENABLE);
    g_assert_true(rp1_vector_taken(qts, 31));
    g_assert_false(gic_spi_pending(qts, 128 + 31));
    qtest_writel(qts, CFG_CLR(31), TEST);
    qtest_writel(qts, CFG_SET(31), TEST);
    g_assert_true(rp1_vector_taken(qts, 31));

    /* level: again only after IACK, while the source is still up */
    gic_watch_spi(qts, 128 + 58);
    qtest_writel(qts, CFG_SET(58), IACK_EN | ENABLE | TEST);
    g_assert_true(rp1_vector_taken(qts, 58));
    qtest_writel(qts, CFG_SET(58), ENABLE);
    g_assert_false(gic_spi_pending(qts, 128 + 58));
    qtest_writel(qts, CFG_SET(58), IACK);
    g_assert_true(rp1_vector_taken(qts, 58));
    g_assert_cmphex(qtest_readl(qts, CFG(58)), ==, IACK_EN | ENABLE | TEST);
    qtest_writel(qts, CFG_CLR(58), TEST);
    qtest_writel(qts, CFG_SET(58), IACK);
    g_assert_false(gic_spi_pending(qts, 128 + 58));
    qtest_quit(qts);
}

static void test_reset(void)
{
    QTestState *qts = qtest_init("-machine raspi5b");

    rp1_bring_up(qts);
    qtest_writel(qts, CFG_SET(6), ENABLE);
    qtest_system_reset(qts);
    rp1_bring_up(qts);
    g_assert_cmphex(qtest_readl(qts, CFG(6)), ==, 0);
    /* PERST# resets the function: registers, configuration and interrupts */
    qtest_writel(qts, CFG_SET(6), ENABLE);
    /* UART0: enable it, its transmit interrupt, and send a byte */
    qtest_writel(qts, RP1_BAR1 + 0x30000 + 0x30, 0x301);
    qtest_writel(qts, RP1_BAR1 + 0x30000 + 0x38, 0x20);
    qtest_writel(qts, RP1_BAR1 + 0x30000 + 0x00, 'x');
    g_assert_cmphex(qtest_readl(qts, RP1_APBS + 0x108) & (1u << 25), !=, 0);
    qtest_writel(qts, PCIE2_BASE + PCIE_MISC_CTRL, 0);
    qtest_writel(qts, PCIE2_BASE + PCIE_MISC_CTRL, PCIE_MISC_PERSTB);
    g_assert_cmphex(pcie_config_read(qts, PCIE2_BASE, 1, 0x04) & 6, ==, 0);
    rp1_bring_up(qts);
    g_assert_cmphex(qtest_readl(qts, RP1_APBS + 0x108), ==, 0);
    g_assert_cmphex(qtest_readl(qts, CFG(6)), ==, 0);
    qtest_quit(qts);
}

/* A configured chip behind a configured link survives migration */
static void test_migration(void)
{
    g_autofree char *path = g_strdup_printf("%s/rp1-migration-%d",
                                            g_get_tmp_dir(), getpid());
    g_autofree char *out = g_strdup_printf("exec:cat > %s", path);
    g_autofree char *in = g_strdup_printf("-machine raspi5b -incoming "
                                          "'exec:cat %s'", path);
    QTestState *from = qtest_init("-machine raspi5b");
    QTestState *to;

    rp1_bring_up(from);
    rp1_msix_setup(from);
    qtest_writel(from, RP1_BAR2 + 0x100, 0xcafef00d);
    qtest_writel(from, CFG_SET(58), IACK_EN | ENABLE);
    /* GPIO 4 drives high; a doorbell interrupt is enabled */
    qtest_writel(from, RP1_BAR1 + 0xd0000 + 4 * 8 + 4, 0x85);
    qtest_writel(from, RP1_BAR1 + 0xe0000 + 4, 1u << 4);
    qtest_writel(from, RP1_BAR1 + 0xe0000, 1u << 4);
    qtest_qmp_assert_success(from, "{ 'execute': 'migrate', "
                             "'arguments': { 'uri': %s } }", out);
    for (;;) {
        QDict *rsp = qtest_qmp_assert_success_ref(
            from, "{ 'execute': 'query-migrate' }");
        const char *status = qdict_get_try_str(rsp, "status");
        bool done = !g_strcmp0(status, "completed");

        g_assert_cmpstr(status, !=, "failed");
        qobject_unref(rsp);
        if (done) {
            break;
        }
        g_usleep(10000);
    }
    qtest_quit(from);

    to = qtest_init(in);
    qtest_qmp_eventwait(to, "RESUME");
    g_assert_cmphex(pcie_config_read(to, PCIE2_BASE, 1, 0), ==, 0x00011de4);
    g_assert_cmphex(qtest_readl(to, RP1_BAR2 + 0x100), ==, 0xcafef00d);
    g_assert_cmphex(qtest_readl(to, CFG(58)), ==, IACK_EN | ENABLE);
    g_assert_cmphex(qtest_readl(to, RP1_BAR1 + 0xe0000), ==, 1u << 4);
    /* MSI-X table, inbound window and MIP came along */
    gic_watch_spi(to, 128 + 58);
    qtest_writel(to, CFG_SET(58), TEST);
    g_assert_true(rp1_vector_taken(to, 58));
    qtest_quit(to);
    unlink(path);
}

/*
 * A guest can aim a vector's message back at the register that raises it,
 * through the window for peer accesses.  That must not recurse.
 */
static void test_message_to_itself(void)
{
    QTestState *qts = qtest_init("-machine raspi5b");
    uint32_t cfg = 0x108000 + 8 + 4 * 58;

    rp1_bring_up(qts);
    rp1_msix_setup(qts);
    qtest_writel(qts, RP1_BAR0 + 58 * 16 + 0, cfg);
    qtest_writel(qts, RP1_BAR0 + 58 * 16 + 4, 0);
    qtest_writel(qts, RP1_BAR0 + 58 * 16 + 8, IACK_EN | ENABLE | TEST | IACK);
    qtest_writel(qts, CFG(58), IACK_EN | ENABLE | TEST);
    g_assert_cmphex(qtest_readl(qts, CFG(58)), ==, IACK_EN | ENABLE | TEST);
    /* and from a source outside the interrupt block: the mailbox */
    qtest_writel(qts, CFG(58), IACK_EN | ENABLE);
    qtest_writel(qts, RP1_BAR1 + 0x8000 + 0x10, 1);
    qtest_writel(qts, RP1_BAR1 + 0x8000 + 0x08, 1);
    g_assert_cmphex(qtest_readl(qts, RP1_BAR1), ==, 0x20001927);
    qtest_quit(qts);
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);
    qtest_add_func("/rp1/identity", test_identity);
    qtest_add_func("/rp1/bar-sizes", test_bar_sizes);
    qtest_add_func("/rp1/interrupts", test_edge_and_level);
    qtest_add_func("/rp1/reset", test_reset);
    qtest_add_func("/rp1/message-to-itself", test_message_to_itself);
    qtest_add_func("/rp1/migration", test_migration);
    return g_test_run();
}
