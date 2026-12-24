/*
 * QTest testcase for the BCM2712 temperature sensor
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "libqtest-single.h"

#define TEMP_STATUS   0x107d542200ULL
#define VALID         ((1u << 16) | (1u << 10))

/* As bcm2711_thermal does it, with the coefficients of the Pi 5 tree */
static void assert_temperature(void)
{
    uint32_t status = readl(TEMP_STATUS);
    int millicelsius = 450000 - 550 * (int)(status & 0x3ff);

    g_assert_cmphex(status & VALID, !=, 0);
    g_assert_cmpint(millicelsius, >, 20000);
    g_assert_cmpint(millicelsius, <, 50000);
}

static void test_temperature(void)
{
    qtest_start("-machine raspi5b");
    assert_temperature();
    assert_temperature(); /* the driver polls every second */
    qtest_system_reset(global_qtest);
    assert_temperature();
    qtest_end();
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);
    qtest_add_func("/bcm2712-avs/temperature", test_temperature);
    return g_test_run();
}
