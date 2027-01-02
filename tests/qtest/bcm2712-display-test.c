/*
 * QTest testcase for BCM2712 IOMMU and display pipeline devices
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "libqtest-single.h"

#define IOMMU_HVS_BASE   0x1000005200ULL
#define IOMMU_CTRL       (IOMMU_HVS_BASE + 0x00)
#define IOMMU_PT_ADDR    (IOMMU_HVS_BASE + 0x04)
#define IOMMU_SHOOT_DOWN (IOMMU_HVS_BASE + 0x18)
#define IOMMU_DEBUG_INFO (IOMMU_HVS_BASE + 0x38)
#define IOMMU_DEBUG_VAL  0x20804774u

static void test_iommu_regs(void)
{
    qtest_start("-machine raspi5b");

    g_assert_cmphex(readl(IOMMU_DEBUG_INFO), ==, IOMMU_DEBUG_VAL);

    /* DEBUG_INFO is read-only */
    writel(IOMMU_DEBUG_INFO, 0xdeadbeefu);
    g_assert_cmphex(readl(IOMMU_DEBUG_INFO), ==, IOMMU_DEBUG_VAL);

    /* PT_ADDR stores page-table base in 4 KiB page units */
    writel(IOMMU_PT_ADDR, 0x12345u);
    g_assert_cmphex(readl(IOMMU_PT_ADDR), ==, 0x12345u);

    /* CTRL sticky/clear bits self-clear */
    writel(IOMMU_CTRL, (1u << 27) | (1u << 20) | (1u << 12) |
                       (1u << 3) | (1u << 2) | 1u);
    g_assert_cmphex(readl(IOMMU_CTRL), ==, 1u);

    /* SHOOT_DOWN request/busy bits self-clear */
    writel(IOMMU_SHOOT_DOWN, (1u << 31) | (1u << 30) | 0x55u);
    g_assert_cmphex(readl(IOMMU_SHOOT_DOWN), ==, 0x55u);

    /* Reset restores defaults */
    qtest_system_reset(global_qtest);
    g_assert_cmphex(readl(IOMMU_CTRL), ==, 0u);
    g_assert_cmphex(readl(IOMMU_PT_ADDR), ==, 0u);
    g_assert_cmphex(readl(IOMMU_DEBUG_INFO), ==, IOMMU_DEBUG_VAL);

    qtest_end();
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);
    qtest_add_func("/bcm2712-display/iommu-regs", test_iommu_regs);
    return g_test_run();
}
