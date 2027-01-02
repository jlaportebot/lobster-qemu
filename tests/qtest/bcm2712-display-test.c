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

#define L2_DISP_BASE     0x107c502000ULL
#define L2_I2C_BASE      0x107d508380ULL
#define I2C_DDC0_BASE    0x107d508200ULL
#define PV0_BASE         0x107c410000ULL
#define HVS_BASE         0x107c580000ULL
#define DVP_BASE         0x107c700000ULL
#define HDMI0_BASE       0x107c701400ULL
#define HDMI1_BASE       0x107c706400ULL

static void test_iommu_regs(void)
{
    g_assert_cmphex(readl(IOMMU_DEBUG_INFO), ==, IOMMU_DEBUG_VAL);
    writel(IOMMU_DEBUG_INFO, 0xdeadbeefu);
    g_assert_cmphex(readl(IOMMU_DEBUG_INFO), ==, IOMMU_DEBUG_VAL);

    writel(IOMMU_PT_ADDR, 0x12345u);
    g_assert_cmphex(readl(IOMMU_PT_ADDR), ==, 0x12345u);

    writel(IOMMU_CTRL, (1u << 27) | (1u << 20) | (1u << 12) |
                       (1u << 3) | (1u << 2) | 1u);
    g_assert_cmphex(readl(IOMMU_CTRL), ==, 1u);

    writel(IOMMU_SHOOT_DOWN, (1u << 31) | (1u << 30) | 0x55u);
    g_assert_cmphex(readl(IOMMU_SHOOT_DOWN), ==, 0x55u);

    qtest_system_reset(global_qtest);
    g_assert_cmphex(readl(IOMMU_CTRL), ==, 0u);
    g_assert_cmphex(readl(IOMMU_PT_ADDR), ==, 0u);
    g_assert_cmphex(readl(IOMMU_DEBUG_INFO), ==, IOMMU_DEBUG_VAL);
}

static void test_l2_intcs(void)
{
    /* Standard 6-register L2 (disp) */
    g_assert_cmphex(readl(L2_DISP_BASE + 0x0c), ==, 0xffffffffu);
    writel(L2_DISP_BASE + 0x14, 0x00000004u); /* mask_clear */
    g_assert_cmphex(readl(L2_DISP_BASE + 0x0c), ==, 0xfffffffbu);
    writel(L2_DISP_BASE + 0x04, 0x00000004u); /* set */
    g_assert_cmphex(readl(L2_DISP_BASE + 0x00), ==, 0x00000004u);
    writel(L2_DISP_BASE + 0x08, 0x00000004u); /* clear */
    g_assert_cmphex(readl(L2_DISP_BASE + 0x00), ==, 0x00000000u);

    /* Compact 4-register L2 (7271) */
    g_assert_cmphex(readl(L2_I2C_BASE + 0x08), ==, 0xffffffffu);
    writel(L2_I2C_BASE + 0x08, 0xfffffffdu);
    g_assert_cmphex(readl(L2_I2C_BASE + 0x08), ==, 0xfffffffdu);
    writel(L2_I2C_BASE + 0x0c, 0x00000002u);
    g_assert_cmphex(readl(L2_I2C_BASE + 0x08), ==, 0xffffffffu);
}

static void test_i2c_ddc_edid(void)
{
    uint32_t w0, w1;

    /* Read 8 bytes from EDID ROM at 0x50, offset 0x00 */
    writel(I2C_DDC0_BASE + 0x00, 0x50); /* CHIP_ENABLE = 0x50 */
    writel(I2C_DDC0_BASE + 0x04, 0x00); /* DATA_IN0 = offset 0x00 */
    writel(I2C_DDC0_BASE + 0x24, 8);    /* CNT_REG = 8 bytes */
    writel(I2C_DDC0_BASE + 0x28, 2);    /* CTL_REG = WR_RD */
    writel(I2C_DDC0_BASE + 0x2c, 1);    /* IIC_ENABLE = EN */

    w0 = readl(I2C_DDC0_BASE + 0x30);
    w1 = readl(I2C_DDC0_BASE + 0x34);
    g_assert_cmphex(w0, ==, 0xffffff00u);
    g_assert_cmphex(w1, ==, 0x00ffffffu);
}

static void test_pixelvalve_and_hvs(void)
{
    writel(PV0_BASE + 0x10, (160u << 16) | 1920u);
    g_assert_cmphex(readl(PV0_BASE + 0x30), ==, 1920u);
    writel(PV0_BASE + 0x24, 1u << 2);
    writel(PV0_BASE + 0x00, 1u);
    g_assert_cmphex(readl(PV0_BASE + 0x00), ==, 1u);
    writel(PV0_BASE + 0x00, 0u);

    writel(HVS_BASE + 0x0020, 0x10);
    g_assert_cmphex(readl(HVS_BASE + 0x0020), ==, 0x10);
    /* SCALER6 CXM/LBM/UBM/COB sizes */
    g_assert_cmphex(readl(HVS_BASE + 0x0008), ==, 0x1000u);
    g_assert_cmphex(readl(HVS_BASE + 0x000c), ==, 0x1000u);
    g_assert_cmphex(readl(HVS_BASE + 0x0010), ==, 0x1000u);
    g_assert_cmphex(readl(HVS_BASE + 0x0014), ==, 0x1000u);
    writel(HVS_BASE + 0x0030, 0x00112233u);
    g_assert_cmphex(readl(HVS_BASE + 0x0030), ==, 0x00112233u);
    writel(HVS_BASE + 0x003c, 0x10u); /* SCALER6_DISP0_LPTRS */
    g_assert_cmphex(readl(HVS_BASE + 0x003c), ==, 0x10u);
    writel(HVS_BASE + 0x4000, 0x80000000u);
    g_assert_cmphex(readl(HVS_BASE + 0x4000), ==, 0x80000000u);

    /* HDMI-0 connected bit set; HDMI-1 disconnected */
    g_assert_cmphex(readl(HDMI0_BASE + 0x1c8) & 1u, ==, 1u);
    g_assert_cmphex(readl(HDMI1_BASE + 0x1c8) & 1u, ==, 0u);
    /* HDMI_FIFO_CTL readable/writable */
    writel(HDMI0_BASE + 0x07c, 0x00000001u);
    g_assert_cmphex(readl(HDMI0_BASE + 0x07c) & 1u, ==, 1u);
}

static void test_dvp_regs(void)
{
    writel(DVP_BASE + 0x00, 0x00000003u);
    g_assert_cmphex(readl(DVP_BASE + 0x00), ==, 0x00000003u);
    writel(DVP_BASE + 0x04, 0x00000006u);
    g_assert_cmphex(readl(DVP_BASE + 0x04), ==, 0x00000006u);
}

static void test_iommu_and_hvs_dlist(void)
{
    /* Program a 2-page scattered PTE table in guest RAM at 0x00100000 */
    writel(0x00100000ULL, (1u << 31) | 0x00000102u); /* IOVA 0 -> PA 0x102000 */
    writel(0x00100004ULL, (1u << 31) | 0x00000105u); /* IOVA 1 -> PA 0x105000 */
    writel(IOMMU_PT_ADDR, 0x00100u);
    writel(IOMMU_CTRL, 1u);
    g_assert_cmphex(readl(IOMMU_PT_ADDR), ==, 0x00100u);
    g_assert_cmphex(readl(IOMMU_CTRL), ==, 1u);

    /* Write a 9-word VC6 SCALER6 display list with RGB565 and XRGB8888 (fmt 7) */
    /* Plane 0: RGB565 (fmt 4), VALID | UNITY at (0,0) 4x4 */
    uint32_t p0_ctl0 = (1u << 30) | (1u << 15) | 4u;
    writel(HVS_BASE + 0x4000, p0_ctl0);
    writel(HVS_BASE + 0x4004, 0x00000000u); /* pos0 */
    writel(HVS_BASE + 0x4008, (1u << 30) | (0xffu << 4)); /* ctl2 ALPHA_MODE_FIXED */
    writel(HVS_BASE + 0x400c, (3u << 16) | 3u); /* pos2 src 4x4 */
    writel(HVS_BASE + 0x4010, 0xc0c0c0c0u); /* pos3 context */
    writel(HVS_BASE + 0x4014, 0x00u); /* ptr0 hi */
    writel(HVS_BASE + 0x4018, 0x00102000u); /* ptr1 lo */
    writel(HVS_BASE + 0x401c, 8u); /* pitch */

    /* Plane 1: XRGB8888 via fmt 7 (RGBA8888) + ORDERRGBA=2 (ARGB) + ALPHA_MODE=1 */
    uint32_t p1_ctl0 = (1u << 30) | (1u << 15) | (2u << 13) | 7u;
    writel(HVS_BASE + 0x4020, p1_ctl0);
    writel(HVS_BASE + 0x4024, (1u << 16) | 1u); /* pos0 (1,1) */
    writel(HVS_BASE + 0x4028, (1u << 30) | (0xffu << 4)); /* ctl2 ALPHA_MODE_FIXED */
    writel(HVS_BASE + 0x402c, (1u << 16) | 1u); /* pos2 src 2x2 */
    writel(HVS_BASE + 0x4030, 0xc0c0c0c0u); /* pos3 context */
    writel(HVS_BASE + 0x4034, 0x00u); /* ptr0 hi */
    writel(HVS_BASE + 0x4038, 0x00105000u); /* ptr1 lo */
    writel(HVS_BASE + 0x403c, 8u); /* pitch */

    /* End marker */
    writel(HVS_BASE + 0x4040, 0x80000000u);

    g_assert_cmphex(readl(HVS_BASE + 0x4000), ==, p0_ctl0);
    g_assert_cmphex(readl(HVS_BASE + 0x4020), ==, p1_ctl0);
    g_assert_cmphex(readl(HVS_BASE + 0x4040), ==, 0x80000000u);
}

int main(int argc, char **argv)
{
    int ret;

    g_test_init(&argc, &argv, NULL);
    qtest_start("-machine raspi5b");
    qtest_add_func("/bcm2712-display/iommu-regs", test_iommu_regs);
    qtest_add_func("/bcm2712-display/l2-intcs", test_l2_intcs);
    qtest_add_func("/bcm2712-display/i2c-ddc-edid", test_i2c_ddc_edid);
    qtest_add_func("/bcm2712-display/pv-hvs-hdmi", test_pixelvalve_and_hvs);
    qtest_add_func("/bcm2712-display/dvp-regs", test_dvp_regs);
    qtest_add_func("/bcm2712-display/iommu-and-hvs-dlist",
                   test_iommu_and_hvs_dlist);
    ret = g_test_run();
    qtest_end();
    return ret;
}
