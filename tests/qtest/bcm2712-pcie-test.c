/*
 * QTest testcase for the BCM2712 PCIe root complex and its bridge resets
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/units.h"
#include "qobject/qdict.h"
#include "hw/pci/pci_regs.h"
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

#define RC_CFG_ID_VAL3      0x43c
#define RC_CFG_LINK_CAP     0x4dc
#define BRIDGE_CLASS        0x06040030
#define ENDPOINT_CLASS      0x06040130
#define LINK_CAP_DEFAULT    0x0064c842
#define LINK_CAP_GEN1       0x0064c841

/* What the driver does for a non-default class or max-link-speed */
static void change_root_port(QTestState *qts)
{
    qtest_writel(qts, PCIE2_BASE + RC_CFG_ID_VAL3, 0x060401);
    qtest_writel(qts, PCIE2_BASE + RC_CFG_LINK_CAP, LINK_CAP_GEN1);
}

static void assert_root_port(QTestState *qts, uint32_t class, uint32_t cap)
{
    g_assert_cmphex(pcie_config_read(qts, PCIE2_BASE, 0, 8), ==, class);
    g_assert_cmphex(pcie_config_read(qts, PCIE2_BASE, 0, 0xb8), ==, cap);
}

static void test_root_port_reset(void)
{
    QTestState *qts = qtest_init("-machine raspi5b");

    change_root_port(qts);
    assert_root_port(qts, ENDPOINT_CLASS, LINK_CAP_GEN1);
    pcie_bridge_reset(qts, 0x2c, true);
    pcie_bridge_reset(qts, 0x2c, false);
    assert_root_port(qts, BRIDGE_CLASS, LINK_CAP_DEFAULT);
    change_root_port(qts);
    qtest_system_reset(qts);
    assert_root_port(qts, BRIDGE_CLASS, LINK_CAP_DEFAULT);
    qtest_quit(qts);
}

static void migrate_to_file(QTestState *qts, const char *uri)
{
    QDict *rsp;
    bool done = false;

    qtest_qmp_assert_success(qts, "{ 'execute': 'migrate',"
                             " 'arguments': { 'uri': %s } }", uri);
    while (!done) {
        const char *status;

        rsp = qtest_qmp_assert_success_ref(qts,
                                           "{ 'execute': 'query-migrate' }");
        status = qdict_get_str(rsp, "status");
        g_assert_cmpstr(status, !=, "failed");
        done = g_str_equal(status, "completed");
        qobject_unref(rsp);
        g_usleep(10000);
    }
}

static void test_root_port_migration(void)
{
    g_autofree char *dir = g_dir_make_tmp("pcie-mig-XXXXXX", NULL);
    g_autofree char *path = g_strdup_printf("%s/state", dir);
    g_autofree char *uri = g_strdup_printf("file:%s", path);
    QTestState *from = qtest_init("-machine raspi5b");
    QTestState *to;

    change_root_port(from);
    migrate_to_file(from, uri);
    qtest_quit(from);

    to = qtest_init("-machine raspi5b -incoming defer");
    qtest_qmp_assert_success(to, "{ 'execute': 'migrate-incoming',"
                             " 'arguments': { 'uri': %s } }", uri);
    qtest_qmp_eventwait(to, "RESUME");
    assert_root_port(to, ENDPOINT_CLASS, LINK_CAP_GEN1);
    qtest_quit(to);
    unlink(path);
    rmdir(dir);
}

/* PERST# resets every function behind the port, not only the first */
static void test_perst_secondary_bus(void)
{
    QTestState *qts = qtest_init(
        "-machine raspi5b "
        "-device pci-testdev,bus=pcie.1,addr=0.0,multifunction=on "
        "-device pci-testdev,bus=pcie.1,addr=0.1");
    uint64_t command = PCIE1_BASE + PCIE_CFG_DATA + PCI_COMMAND;

    qtest_writel(qts, PCIE1_BASE + PCIE_MISC_CTRL, PCIE_MISC_PERSTB);
    pcie_config_write(qts, PCIE1_BASE, 0, PCI_PRIMARY_BUS, 0x00010100);
    qtest_writel(qts, PCIE1_BASE + PCIE_CFG_INDEX, (1 << 20) | (1 << 12));
    qtest_writew(qts, command, PCI_COMMAND_MEMORY | PCI_COMMAND_MASTER);
    g_assert_cmphex(qtest_readw(qts, command), ==,
                    PCI_COMMAND_MEMORY | PCI_COMMAND_MASTER);
    qtest_writel(qts, PCIE1_BASE + PCIE_MISC_CTRL, 0);
    qtest_writel(qts, PCIE1_BASE + PCIE_MISC_CTRL, PCIE_MISC_PERSTB);
    g_assert_cmphex(qtest_readw(qts, command), ==, 0);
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
    qtest_add_func("/bcm2712-pcie/root-port-reset", test_root_port_reset);
    qtest_add_func("/bcm2712-pcie/migration", test_root_port_migration);
    qtest_add_func("/bcm2712-pcie/perst", test_perst_secondary_bus);
    return g_test_run();
}
