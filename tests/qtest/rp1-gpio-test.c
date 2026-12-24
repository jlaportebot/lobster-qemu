/*
 * QTest testcase for the RP1 GPIO, as pinctrl-rp1.c drives it
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/units.h"
#include "rp1-test.h"

#define GPIO_PATH "/machine/soc/rp1/gpio"
#define IO(bank)    (RP1_BAR1 + 0xd0000 + (bank) * 0x4000)
#define RIO(bank)   (RP1_BAR1 + 0xe0000 + (bank) * 0x4000)
#define PADS(bank)  (RP1_BAR1 + 0xf0000 + (bank) * 0x4000)
#define CTRL(pin)   (IO(0) + 8 * (pin) + 4)
#define STATUS(pin) (IO(0) + 8 * (pin))
#define PAD(pin)    (PADS(0) + 4 + 4 * (pin))
#define RIO_OUT     0x0
#define RIO_OE      0x4
#define RIO_IN      0x8
#define INTE        0x11c
#define INTS        0x124
#define SET         0x2000
#define CLR         0x3000
#define FSEL_RIO    5
#define IN_ENABLE   0x40
#define IRQ_RISING  (1u << 21)
#define IRQ_HIGH    (1u << 23)
#define IRQRESET    (1u << 28)
#define IACK_EN     8

static void gpio_mode(QTestState *qts, int pin, bool output)
{
    qtest_writel(qts, PAD(pin) + SET, IN_ENABLE);
    qtest_writel(qts, PAD(pin) + CLR, 0x80); /* output not disabled */
    qtest_writel(qts, CTRL(pin), FSEL_RIO);
    qtest_writel(qts, RIO(0) + RIO_OE + (output ? SET : CLR), 1u << pin);
}

static bool level(QTestState *qts, int pin)
{
    return qtest_readl(qts, RIO(0) + RIO_IN) & (1u << pin);
}

static void test_output_and_input(void)
{
    QTestState *qts = qtest_init("-machine raspi5b");

    rp1_bring_up(qts);
    qtest_irq_intercept_out_named(qts, GPIO_PATH, "out");
    gpio_mode(qts, 4, true);
    qtest_writel(qts, RIO(0) + RIO_OUT + SET, 1u << 4);
    g_assert_true(qtest_get_irq(qts, 4));
    g_assert_true(level(qts, 4));
    qtest_writel(qts, RIO(0) + RIO_OUT + CLR, 1u << 4);
    g_assert_false(qtest_get_irq(qts, 4));
    g_assert_false(level(qts, 4));

    /* an input follows the pin, else its pull resistor */
    gpio_mode(qts, 17, false);
    qtest_writel(qts, PAD(17) + CLR, 0xc);
    qtest_writel(qts, PAD(17) + SET, 0x8); /* pull up */
    g_assert_true(level(qts, 17));
    qtest_set_irq_in(qts, GPIO_PATH, "in", 17, 0);
    g_assert_false(level(qts, 17));
    qtest_set_irq_in(qts, GPIO_PATH, "in", 17, 1);
    g_assert_true(level(qts, 17));

    /* reset returns the pins to nothing driven */
    qtest_system_reset(qts);
    rp1_bring_up(qts);
    g_assert_cmphex(qtest_readl(qts, CTRL(4)) & 0x1f, ==, 0x1f);
    g_assert_cmphex(qtest_readl(qts, RIO(0) + RIO_OE), ==, 0);
    qtest_quit(qts);
}

/* Bank 1 starts at GPIO 28, bank 2 at GPIO 34 */
static void test_banks(void)
{
    QTestState *qts = qtest_init("-machine raspi5b");

    rp1_bring_up(qts);
    qtest_irq_intercept_out_named(qts, GPIO_PATH, "out");
    qtest_writel(qts, PADS(1) + 4 + 4 * 4, IN_ENABLE);
    qtest_writel(qts, IO(1) + 8 * 4 + 4, FSEL_RIO);
    qtest_writel(qts, RIO(1) + RIO_OE, 1u << 4);
    qtest_writel(qts, RIO(1) + RIO_OUT, 1u << 4);
    g_assert_true(qtest_get_irq(qts, 32));
    qtest_writel(qts, PADS(2) + 4, IN_ENABLE);
    qtest_writel(qts, IO(2) + 4, FSEL_RIO);
    qtest_writel(qts, RIO(2) + RIO_OE, 1);
    qtest_writel(qts, RIO(2) + RIO_OUT, 1);
    g_assert_true(qtest_get_irq(qts, 34));
    qtest_quit(qts);
}

/* bank interrupt: MSI-X vector 0, level with IACK as the RP1 driver sets it */
static void test_interrupts(void)
{
    QTestState *qts = qtest_init("-machine raspi5b");

    rp1_bring_up(qts);
    rp1_msix_setup(qts);
    gic_watch_spi(qts, 128);
    qtest_writel(qts, RP1_APBS + 8, IACK_EN | 1);

    gpio_mode(qts, 5, false);
    qtest_set_irq_in(qts, GPIO_PATH, "in", 5, 0);
    qtest_writel(qts, CTRL(5) + SET, IRQRESET);
    qtest_writel(qts, CTRL(5) + SET, IRQ_RISING);
    qtest_writel(qts, IO(0) + INTE + SET, 1u << 5);
    g_assert_false(gic_spi_pending(qts, 128));

    qtest_set_irq_in(qts, GPIO_PATH, "in", 5, 1);
    g_assert_true(rp1_vector_taken(qts, 0));
    g_assert_cmphex(qtest_readl(qts, IO(0) + INTS), ==, 1u << 5);
    g_assert_cmphex(qtest_readl(qts, STATUS(5)) & IRQ_RISING, ==, IRQ_RISING);

    /* the latched edge is cleared by IRQRESET, not by the pin */
    qtest_set_irq_in(qts, GPIO_PATH, "in", 5, 0);
    g_assert_cmphex(qtest_readl(qts, IO(0) + INTS), ==, 1u << 5);
    qtest_writel(qts, CTRL(5) + SET, IRQRESET);
    g_assert_cmphex(qtest_readl(qts, IO(0) + INTS), ==, 0);

    /* level high */
    qtest_writel(qts, CTRL(5) + CLR, IRQ_RISING);
    qtest_writel(qts, CTRL(5) + SET, IRQ_HIGH);
    qtest_set_irq_in(qts, GPIO_PATH, "in", 5, 1);
    g_assert_cmphex(qtest_readl(qts, IO(0) + INTS), ==, 1u << 5);
    qtest_set_irq_in(qts, GPIO_PATH, "in", 5, 0);
    g_assert_cmphex(qtest_readl(qts, IO(0) + INTS), ==, 0);
    qtest_quit(qts);
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);
    qtest_add_func("/rp1-gpio/output-input", test_output_and_input);
    qtest_add_func("/rp1-gpio/banks", test_banks);
    qtest_add_func("/rp1-gpio/interrupts", test_interrupts);
    return g_test_run();
}
