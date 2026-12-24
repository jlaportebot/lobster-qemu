/*
 * Shared by the BCM2712 PCIe and RP1 qtests: bring up pcie2 the way the
 * Linux drivers do (pcie-brcmstb.c, then the PCI core) and reach RP1.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef TESTS_RP1_TEST_H
#define TESTS_RP1_TEST_H

#include "libqtest.h"

#define PCIE1_BASE      0x1000110000ULL
#define PCIE2_BASE      0x1000120000ULL
#define RESET_BASE      0x1001504318ULL
#define MIP0_BASE       0x1000130000ULL
#define MIP1_BASE       0x1000131000ULL
#define GICD_BASE       0x107fff9000ULL

#define PCIE_MISC_CTRL          0x4064
#define PCIE_MISC_PERSTB        0x4
#define PCIE_MISC_STATUS        0x4068
#define PCIE_STATUS_LINK        0x30
#define PCIE_STATUS_RC          0x80
#define PCIE_CFG_INDEX          0x9000
#define PCIE_CFG_DATA           0x8000

/* Where the device tree puts the outbound window and the BARs */
#define PCIE2_OUTBOUND  0x1f00000000ULL
#define RP1_BAR1        PCIE2_OUTBOUND
#define RP1_BAR2        (PCIE2_OUTBOUND + 0x400000)
#define RP1_BAR0        (PCIE2_OUTBOUND + 0x410000)
#define RP1_APBS        (RP1_BAR1 + 0x108000)
#define RP1_APBS_SET    0x800
#define RP1_APBS_CLR    0xc00
#define RP1_VECTORS     61

/* bridge reset of pcie2 is line 0x2c of the reset controller */
static inline void pcie_bridge_reset(QTestState *qts, int line, bool assert)
{
    qtest_writel(qts, RESET_BASE + (line / 32) * 0x18 + (assert ? 0 : 4),
                 1u << (line % 32));
}

static inline void pcie_outbound_window(QTestState *qts, uint64_t base,
                                        int win, uint64_t cpu,
                                        uint64_t pci, uint64_t size)
{
    uint64_t first = cpu >> 20;
    uint64_t last = (cpu + size - 1) >> 20;

    qtest_writel(qts, base + 0x400c + win * 8, pci);
    qtest_writel(qts, base + 0x4010 + win * 8, pci >> 32);
    qtest_writel(qts, base + 0x4070 + win * 4,
                 ((first & 0xfff) << 4) | ((last & 0xfff) << 20));
    qtest_writel(qts, base + 0x4080 + win * 8, first >> 12);
    qtest_writel(qts, base + 0x4084 + win * 8, last >> 12);
}

static inline uint32_t pcie_config_address(QTestState *qts, uint64_t base,
                                           int bus, int reg)
{
    if (!bus) {
        return reg;
    }
    qtest_writel(qts, base + PCIE_CFG_INDEX, bus << 20);
    return PCIE_CFG_DATA + reg;
}

static inline uint32_t pcie_config_read(QTestState *qts, uint64_t base,
                                        int bus, int reg)
{
    return qtest_readl(qts, base + pcie_config_address(qts, base, bus, reg));
}

static inline void pcie_config_write(QTestState *qts, uint64_t base,
                                     int bus, int reg, uint32_t value)
{
    qtest_writel(qts, base + pcie_config_address(qts, base, bus, reg), value);
}

/* One inbound window: BARn and its UBUS remap (BAR1 is n = 1) */
static inline void pcie_inbound_window(QTestState *qts, int n, uint64_t pci,
                                       uint64_t cpu, uint64_t size)
{
    int bar = n <= 3 ? 0x402c + 8 * (n - 1) : 0x40d4 + 8 * (n - 4);
    int remap = n <= 3 ? 0x40ac + 8 * (n - 1) : 0x410c + 8 * (n - 4);
    int log2 = __builtin_ctzll(size);
    int code = log2 < 16 ? log2 - 12 + 0x1c : log2 - 15;

    qtest_writel(qts, PCIE2_BASE + bar, (uint32_t)pci | code);
    qtest_writel(qts, PCIE2_BASE + bar + 4, pci >> 32);
    qtest_writel(qts, PCIE2_BASE + remap, (uint32_t)cpu | 1);
    qtest_writel(qts, PCIE2_BASE + remap + 4, cpu >> 32);
}

/* Link, windows, bus numbers and BARs as a booted kernel leaves them */
static inline void rp1_bring_up(QTestState *qts)
{
    pcie_bridge_reset(qts, 0x2c, true);
    pcie_bridge_reset(qts, 0x2c, false);
    pcie_inbound_window(qts, 1, 0, PCIE2_OUTBOUND, 4 * MiB);
    pcie_inbound_window(qts, 2, 0x1000000000ULL, 0, 64 * GiB);
    pcie_inbound_window(qts, 3, 0xfffffff000ULL, MIP0_BASE, 4 * KiB);
    qtest_writel(qts, PCIE2_BASE + PCIE_MISC_CTRL, PCIE_MISC_PERSTB);
    pcie_outbound_window(qts, PCIE2_BASE, 0, PCIE2_OUTBOUND, 0, 4 * GiB);

    /* root port: buses 0/1/1, 5 MiB memory window at 0, memory and master */
    pcie_config_write(qts, PCIE2_BASE, 0, 0x18, 0x00010100);
    pcie_config_write(qts, PCIE2_BASE, 0, 0x20, 0x00400000);
    pcie_config_write(qts, PCIE2_BASE, 0, 0x04, 0x6);

    pcie_config_write(qts, PCIE2_BASE, 1, 0x10, 0x410000);
    pcie_config_write(qts, PCIE2_BASE, 1, 0x14, 0);
    pcie_config_write(qts, PCIE2_BASE, 1, 0x18, 0x400000);
    pcie_config_write(qts, PCIE2_BASE, 1, 0x04, 0x6);
}

/* Enable MSI-X with vector n writing n to the MIP, as the MIP driver does */
static inline void rp1_msix_setup(QTestState *qts)
{
    for (int n = 0; n < RP1_VECTORS; n++) {
        qtest_writel(qts, RP1_BAR0 + n * 16 + 0, 0xfffff000);
        qtest_writel(qts, RP1_BAR0 + n * 16 + 4, 0xff);
        qtest_writel(qts, RP1_BAR0 + n * 16 + 8, n);
        qtest_writel(qts, RP1_BAR0 + n * 16 + 12, 0);
    }
    pcie_config_write(qts, PCIE2_BASE, 1, 0xb0, 0x80000000);
    qtest_writel(qts, MIP0_BASE + 0x40, 0);
    qtest_writel(qts, MIP0_BASE + 0x50, 0);
}

/* Make an SPI edge triggered and clear it; then read its pending bit */
static inline void gic_watch_spi(QTestState *qts, int spi)
{
    int id = spi + 32;

    /* an SPI that targets no CPU never shows as pending */
    qtest_writeb(qts, GICD_BASE + 0x800 + id, 1);
    qtest_writel(qts, GICD_BASE + 0xc00 + id / 16 * 4, 0xaaaaaaaa);
    qtest_writel(qts, GICD_BASE + 0x280 + id / 32 * 4, 1u << (id % 32));
}

static inline bool gic_spi_pending(QTestState *qts, int spi)
{
    int id = spi + 32;

    return qtest_readl(qts, GICD_BASE + 0x200 + id / 32 * 4) &
           (1u << (id % 32));
}

/* Vector n of RP1 reached the interrupt controller; acknowledge it there */
static inline bool rp1_vector_taken(QTestState *qts, int vector)
{
    bool pending = gic_spi_pending(qts, 128 + vector);

    gic_watch_spi(qts, 128 + vector);
    return pending;
}

#endif
