/*
 * QTest for BCM2712 rpi-rtc mailbox tags and pwr_button GPIO / L2 INTC.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "libqtest.h"

#define MBOX_BASE         0x107c013880ULL
#define MBOX_READ         (MBOX_BASE + 0x00)
#define MBOX_STATUS       (MBOX_BASE + 0x18)
#define MBOX_WRITE        (MBOX_BASE + 0x20)
#define MBOX_EMPTY        (1u << 30)
#define MBOX_CHAN_PROP    8

#define L2_INTC_BASE      0x107d508400ULL
#define L2_CPU_STATUS     (L2_INTC_BASE + 0x00)
#define L2_CPU_MASK_CLR   (L2_INTC_BASE + 0x0c)

#define GPIO0_BASE        0x107d508500ULL
#define GIO_DATA          (GPIO0_BASE + 0x04)
#define GIO_IODIR         (GPIO0_BASE + 0x08)
#define GIO_EC            (GPIO0_BASE + 0x0c)
#define GIO_EI            (GPIO0_BASE + 0x10)
#define GIO_MASK          (GPIO0_BASE + 0x14)
#define GIO_LEVEL         (GPIO0_BASE + 0x18)
#define GIO_STAT          (GPIO0_BASE + 0x1c)
#define PWR_GPIO_BIT      (1u << 20)

#define TAG_GET_RTC_REG   0x00030087
#define TAG_SET_RTC_REG   0x00038087
#define RTC_TIME          0
#define RTC_ALARM         1
#define RTC_BBAT_MIN      5
#define RTC_BBAT_MAX      6
#define RTC_BBAT_VOLTS    7
#define EPOCH_2026_01_01  1767225600u

#define PROP_BUF_ADDR     0x00100000ULL

static uint32_t mbox_rtc_call(QTestState *qts, uint32_t tag,
                              uint32_t reg_id, uint32_t val)
{
    uint32_t msg[8] = {
        32, 0, tag, 8, 8, reg_id, val, 0
    };
    uint32_t resp;

    for (size_t i = 0; i < ARRAY_SIZE(msg); i++) {
        qtest_writel(qts, PROP_BUF_ADDR + i * 4, msg[i]);
    }
    qtest_writel(qts, MBOX_WRITE, (uint32_t)PROP_BUF_ADDR | MBOX_CHAN_PROP);
    g_assert_cmpuint(qtest_readl(qts, MBOX_STATUS) & MBOX_EMPTY, ==, 0);
    resp = qtest_readl(qts, MBOX_READ);
    g_assert_cmpuint(resp, ==, (uint32_t)PROP_BUF_ADDR | MBOX_CHAN_PROP);
    return qtest_readl(qts, PROP_BUF_ADDR + 24);
}

static void test_rpi_rtc(void)
{
    QTestState *qts = qtest_init("-machine raspi5b -m 4G");
    uint32_t now, target, back;

    now = mbox_rtc_call(qts, TAG_GET_RTC_REG, RTC_TIME, 0);
    g_assert_cmpuint(now, >=, EPOCH_2026_01_01);

    g_assert_cmpuint(mbox_rtc_call(qts, TAG_GET_RTC_REG, RTC_BBAT_MIN, 0),
                     ==, 1300000);
    g_assert_cmpuint(mbox_rtc_call(qts, TAG_GET_RTC_REG, RTC_BBAT_MAX, 0),
                     ==, 4400000);
    g_assert_cmpuint(mbox_rtc_call(qts, TAG_GET_RTC_REG, RTC_BBAT_VOLTS, 0),
                     ==, 3000000);

    target = EPOCH_2026_01_01 + 86400u;
    mbox_rtc_call(qts, TAG_SET_RTC_REG, RTC_TIME, target);
    back = mbox_rtc_call(qts, TAG_GET_RTC_REG, RTC_TIME, 0);
    g_assert_cmpuint(back, >=, target);
    g_assert_cmpuint(back, <=, target + 5);

    mbox_rtc_call(qts, TAG_SET_RTC_REG, RTC_ALARM, 123456u);
    g_assert_cmpuint(mbox_rtc_call(qts, TAG_GET_RTC_REG, RTC_ALARM, 0),
                     ==, 123456u);

    qtest_quit(qts);
}

static void test_pwr_button(void)
{
    QTestState *qts = qtest_init("-machine raspi5b -m 4G");

    /* Configure gpio0 line 20 as input with both-edge IRQ unmasked */
    qtest_writel(qts, GIO_IODIR, UINT32_MAX);
    qtest_writel(qts, GIO_LEVEL, 0);
    qtest_writel(qts, GIO_EC, 0);
    qtest_writel(qts, GIO_EI, PWR_GPIO_BIT);
    qtest_writel(qts, GIO_STAT, PWR_GPIO_BIT);
    qtest_writel(qts, GIO_MASK, PWR_GPIO_BIT);
    qtest_writel(qts, L2_CPU_MASK_CLR, 1u);

    /* Active-low idle high */
    g_assert_cmpuint(qtest_readl(qts, GIO_DATA) & PWR_GPIO_BIT, !=, 0);
    g_assert_cmpuint(qtest_readl(qts, L2_CPU_STATUS) & 1u, ==, 0);

    /* QMP system_powerdown presses button (low) and raises GPIO + L2 IRQ */
    qtest_qmp_assert_success(qts, "{ 'execute': 'system_powerdown' }");
    g_assert_cmpuint(qtest_readl(qts, GIO_DATA) & PWR_GPIO_BIT, ==, 0);
    g_assert_cmpuint(qtest_readl(qts, GIO_STAT) & PWR_GPIO_BIT, !=, 0);
    g_assert_cmpuint(qtest_readl(qts, L2_CPU_STATUS) & 1u, !=, 0);

    /* Advance 100 ms virtual time: button releases back high */
    qtest_clock_step(qts, 100LL * 1000 * 1000);
    g_assert_cmpuint(qtest_readl(qts, GIO_DATA) & PWR_GPIO_BIT, !=, 0);

    qtest_quit(qts);
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);
    qtest_add_func("/bcm2712/rtc", test_rpi_rtc);
    qtest_add_func("/bcm2712/pwr_button", test_pwr_button);
    return g_test_run();
}
