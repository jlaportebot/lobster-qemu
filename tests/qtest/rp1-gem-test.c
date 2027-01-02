/*
 * QTest testcase for RP1's Ethernet MAC and PHY, as macb_main.c drives them
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include <sys/socket.h>
#include "qemu/units.h"
#include "qemu/bitops.h"
#include "qemu/timer.h"
#include "qemu/bswap.h"
#include "qemu/iov.h"
#include "qemu/sockets.h"
#include "qobject/qdict.h"
#include "rp1-test.h"

#define ETH         (RP1_BAR1 + 0x100000)
#define NCR         0x000
#define NCFGR       0x004
#define DMACFG      0x010
#define TSR         0x014
#define RBQP        0x018
#define TBQP        0x01c
#define RSR         0x020
#define ISR         0x024
#define IER         0x028
#define IMR         0x030
#define MAN         0x034
#define SA1B        0x088
#define SA1T        0x08c
#define MID         0x0fc
#define TSL         0x1d0
#define TI          0x1dc
#define DCFG1       0x280
#define DCFG6       0x294
#define TBQPH       0x4c8
#define RBQPH       0x4d4

#define NCR_RUN     0x1c            /* receive, transmit, MDIO */
#define NCR_TSTART  (1 << 9)
#define NCFGR_RUN   0x01020012      /* FD, promiscuous, RX checksum, FCS */
#define DMA_RUN     0x40180f10      /* 64 bit, 1536 byte buffers, TXCOEN */
#define INT_RCOMP   (1 << 1)
#define INT_TCOMP   (1 << 7)
#define INT_AMBA    (1 << 6)

#define TX_USED     (1u << 31)
#define TX_WRAP     (1u << 30)
#define TX_LAST     (1u << 15)
#define RX_OWNED    1
#define RX_WRAP     2
#define RX_SOF_EOF  0xc000

/* RAM as RP1 sees it, through the inbound window */
#define DMA_RAM     0x1000000000ULL
#define TX_RING     0x100000
#define RX_RING     0x110000
#define TX_BUF      0x200000
#define RX_BUF      0x300000
#define FRAME_LEN   64

#define CFG_ETH     (RP1_APBS + 8 + 4 * 6)
#define IRQ_ENABLE  1
#define IRQ_IACK_EN 8

typedef struct Net {
    QTestState *qts;
    int fd;
} Net;

static Net net_start(const char *extra)
{
    Net n;
    int sv[2];
    struct timeval wait = { .tv_sec = 10 };

    g_assert_cmpint(socketpair(PF_UNIX, SOCK_STREAM, 0, sv), ==, 0);
    setsockopt(sv[0], SOL_SOCKET, SO_RCVTIMEO, &wait, sizeof(wait));
    n.fd = sv[0];
    n.qts = qtest_initf("-machine raspi5b -nic socket,fd=%d,id=net0 %s",
                        sv[1], extra);
    close(sv[1]);
    return n;
}

static void net_stop(Net n)
{
    qtest_quit(n.qts);
    close(n.fd);
}

static void eth_write(Net n, int reg, uint32_t value)
{
    qtest_writel(n.qts, ETH + reg, value);
}

static uint32_t eth_read(Net n, int reg)
{
    return qtest_readl(n.qts, ETH + reg);
}

static void put_desc(Net n, uint64_t ring, int i, uint32_t w0, uint32_t ctrl)
{
    qtest_writel(n.qts, ring + 16 * i + 4, ctrl);
    qtest_writel(n.qts, ring + 16 * i + 8, DMA_RAM >> 32);
    qtest_writel(n.qts, ring + 16 * i, w0);
}

static void tx_desc(Net n, int i, uint64_t buf, uint32_t ctrl)
{
    put_desc(n, TX_RING, i, buf, ctrl);
}

static void rx_desc(Net n, int i, uint32_t flags)
{
    put_desc(n, RX_RING, i, (RX_BUF + i * 0x1000) | flags, 0);
}

static uint32_t desc_word(Net n, uint64_t ring, int i, int word)
{
    return qtest_readl(n.qts, ring + 16 * i + 4 * word);
}

/* What macb_open() leaves behind, with a ring of @rx receive buffers */
static void eth_start(Net n, int rx)
{
    rp1_bring_up(n.qts);
    rp1_msix_setup(n.qts);
    for (int i = 0; i < rx; i++) {
        rx_desc(n, i, i == rx - 1 ? RX_WRAP : 0);
    }
    tx_desc(n, 0, 0, TX_USED | TX_WRAP);
    eth_write(n, NCFGR, NCFGR_RUN);
    eth_write(n, DMACFG, DMA_RUN);
    eth_write(n, RBQP, RX_RING);
    eth_write(n, RBQPH, DMA_RAM >> 32);
    eth_write(n, TBQP, TX_RING);
    eth_write(n, TBQPH, DMA_RAM >> 32);
    eth_write(n, NCR, NCR_RUN);
}

static void eth_kick(Net n)
{
    eth_write(n, NCR, NCR_RUN | NCR_TSTART);
}

static void fill_frame(uint8_t *frame, int len, int seed)
{
    for (int i = 0; i < len; i++) {
        frame[i] = i + seed;
    }
    memset(frame, 0xff, 6);
    stw_be_p(frame + 12, 0x88b5);   /* local experimental EtherType */
}

static uint16_t ip_checksum(const uint8_t *header)
{
    uint32_t sum = 0;

    for (int i = 0; i < 20; i += 2) {
        sum += lduw_be_p(header + i);
    }
    sum = (sum & 0xffff) + (sum >> 16);
    return ~(sum + (sum >> 16));
}

/* An IPv4 UDP datagram of FRAME_LEN bytes with a wrong checksum */
static void udp_frame(uint8_t *f)
{
    memset(f, 0, FRAME_LEN);
    memset(f, 0xff, 6);
    stw_be_p(f + 12, 0x0800);
    f[14] = 0x45;
    stw_be_p(f + 16, FRAME_LEN - 14);
    f[22] = 64;
    f[23] = 17;
    stl_be_p(f + 26, 0x0a000001);
    stl_be_p(f + 30, 0x0a000002);
    stw_be_p(f + 24, ip_checksum(f + 14));
    stw_be_p(f + 34, 1234);
    stw_be_p(f + 36, 5678);
    stw_be_p(f + 38, FRAME_LEN - 34);
    stw_be_p(f + 40, 0x1111);
    f[42] = 0x5a;
}

static void wire_send(Net n, const uint8_t *frame, int len)
{
    uint32_t size = htonl(len);
    struct iovec iov[] = {
        { .iov_base = &size, .iov_len = sizeof(size) },
        { .iov_base = (void *)frame, .iov_len = len },
    };

    g_assert_cmpint(iov_send(n.fd, iov, 2, 0, sizeof(size) + len), ==,
                    sizeof(size) + len);
}

static int wire_recv(Net n, uint8_t *frame, int max)
{
    uint32_t size;

    g_assert_cmpint(recv(n.fd, &size, sizeof(size), MSG_WAITALL), ==, 4);
    size = ntohl(size);
    g_assert_cmpint(size, <=, max);
    g_assert_cmpint(recv(n.fd, frame, size, MSG_WAITALL), ==, size);
    return size;
}

static bool wire_quiet(Net n)
{
    uint8_t byte;

    qtest_qmp_assert_success(n.qts, "{ 'execute': 'query-status' }");
    return recv(n.fd, &byte, 1, MSG_DONTWAIT) < 0;
}

/* The receive side runs from the main loop: wait for what it does */
static void wait_bits(Net n, uint64_t addr, uint32_t bits)
{
    for (int i = 0; i < 1000; i++) {
        if (qtest_readl(n.qts, addr) & bits) {
            return;
        }
        g_usleep(5000);
    }
    g_assert_cmphex(qtest_readl(n.qts, addr) & bits, !=, 0);
}

static void assert_rx(Net n, int i, const uint8_t *frame, int len)
{
    g_autofree uint8_t *got = g_malloc(len);

    wait_bits(n, RX_RING + 16 * i, RX_OWNED);
    g_assert_cmphex(desc_word(n, RX_RING, i, 1) & RX_SOF_EOF, ==, RX_SOF_EOF);
    g_assert_cmpint(desc_word(n, RX_RING, i, 1) & 0x1fff, ==, len);
    qtest_memread(n.qts, RX_BUF + i * 0x1000, got, len);
    g_assert_cmpmem(got, len, frame, len);
}

static void send_one(Net n, int i, const uint8_t *frame, int len,
                     uint32_t ctrl)
{
    qtest_memwrite(n.qts, TX_BUF, frame, len);
    tx_desc(n, i, TX_BUF, TX_LAST | len | ctrl);
    eth_kick(n);
}

static void test_probe(void)
{
    Net n = net_start("");

    eth_start(n, 1);
    g_assert_cmphex(eth_read(n, MID), ==, 0x00070109);
    g_assert_cmphex(eth_read(n, DCFG1), ==, 0x08508513);
    /* one queue, 64 bit addresses, no large send offload */
    g_assert_cmphex(eth_read(n, DCFG6), ==, 0x00820000);
    g_assert_cmphex(eth_read(n, IMR), ==, 0x07ffffff);
    net_stop(n);
}

static uint16_t mdio(Net n, int phy, int reg, int write, uint16_t value)
{
    eth_write(n, MAN, 1u << 30 | (write ? 1 : 2) << 28 | phy << 23 |
              reg << 18 | 2 << 16 | value);
    return eth_read(n, MAN);
}

#define GPIO        (RP1_BAR1 + 0x0d0000)
#define GPIO32_CTRL (GPIO + 0x4000 + 4 + 8 * 4)
#define PAD32_CLR   (GPIO + 0x20000 + 0x4000 + 4 + 4 * 4 + 0x3000)
#define RIO1_OUT    (GPIO + 0x10000 + 0x4000)
#define RIO1_OE     (GPIO + 0x10000 + 0x4004)

static void test_phy(void)
{
    Net n = net_start("");

    eth_start(n, 1);
    g_assert_cmphex(mdio(n, 1, 2, 0, 0), ==, 0x600d);
    g_assert_cmphex(mdio(n, 1, 3, 0, 0), ==, 0x84a2);
    g_assert_cmphex(mdio(n, 0, 2, 0, 0), ==, 0xffff);
    /* link, autonegotiation complete, partner at 1000/full */
    g_assert_cmphex(mdio(n, 1, 1, 0, 0), ==, 0x796d);
    g_assert_cmphex(mdio(n, 1, 10, 0, 0) & 0x0800, ==, 0x0800);

    qtest_qmp_assert_success(n.qts, "{ 'execute': 'set_link', 'arguments':"
                             " { 'name': 'net0', 'up': false } }");
    g_assert_cmphex(mdio(n, 1, 1, 0, 0) & 0x24, ==, 0);
    g_assert_cmphex(mdio(n, 1, 10, 0, 0), ==, 0);
    qtest_qmp_assert_success(n.qts, "{ 'execute': 'set_link', 'arguments':"
                             " { 'name': 'net0', 'up': true } }");
    g_assert_cmphex(mdio(n, 1, 1, 0, 0) & 0x24, ==, 0x24);

    /* power down takes the link, a software reset brings the defaults back */
    mdio(n, 1, 0, 1, 0x0800);
    g_assert_cmphex(mdio(n, 1, 1, 0, 0) & 0x04, ==, 0);
    mdio(n, 1, 0, 1, 0x8000);
    g_assert_cmphex(mdio(n, 1, 0, 0, 0), ==, 0x1140);

    /* GPIO 32 low holds the PHY in reset */
    qtest_writel(n.qts, PAD32_CLR, 0x80);  /* output not disabled */
    qtest_writel(n.qts, GPIO32_CTRL, 5);
    qtest_writel(n.qts, RIO1_OUT, 0);
    qtest_writel(n.qts, RIO1_OE, 1 << 4);
    g_assert_cmphex(mdio(n, 1, 2, 0, 0), ==, 0xffff);
    qtest_writel(n.qts, RIO1_OUT, 1 << 4);
    g_assert_cmphex(mdio(n, 1, 2, 0, 0), ==, 0x600d);
    net_stop(n);
}

static void test_transmit(void)
{
    Net n = net_start("");
    uint8_t frame[FRAME_LEN], got[2 * FRAME_LEN];

    eth_start(n, 1);
    fill_frame(frame, FRAME_LEN, 1);
    qtest_writel(n.qts, CFG_ETH, IRQ_IACK_EN | IRQ_ENABLE);
    gic_watch_spi(n.qts, 128 + 6);
    eth_write(n, IER, INT_TCOMP);

    /* two descriptors, the second one wraps */
    qtest_memwrite(n.qts, TX_BUF, frame, FRAME_LEN);
    tx_desc(n, 1, TX_BUF + 20, TX_LAST | TX_WRAP | (FRAME_LEN - 20));
    tx_desc(n, 0, TX_BUF, 20);
    eth_kick(n);
    g_assert_cmpint(wire_recv(n, got, sizeof(got)), ==, FRAME_LEN);
    g_assert_cmpmem(got, FRAME_LEN, frame, FRAME_LEN);
    /* only the first descriptor comes back, and the pointer has wrapped */
    g_assert_cmphex(desc_word(n, TX_RING, 0, 1), ==, TX_USED | 20);
    g_assert_cmphex(desc_word(n, TX_RING, 1, 1) & TX_USED, ==, 0);
    g_assert_cmphex(eth_read(n, TBQP), ==, TX_RING);

    /* vector 6 is a level: IACK sends it again until the status is cleared */
    g_assert_true(rp1_vector_taken(n.qts, 6));
    g_assert_cmphex(eth_read(n, ISR) & INT_TCOMP, ==, INT_TCOMP);
    g_assert_cmphex(eth_read(n, ISR) & INT_TCOMP, ==, INT_TCOMP);
    qtest_writel(n.qts, CFG_ETH + RP1_APBS_SET, 4);
    g_assert_true(rp1_vector_taken(n.qts, 6));
    eth_write(n, ISR, ~0u);
    qtest_writel(n.qts, CFG_ETH + RP1_APBS_SET, 4);
    g_assert_false(gic_spi_pending(n.qts, 128 + 6));
    net_stop(n);
}

static void test_receive_wrap(void)
{
    Net n = net_start("");
    uint8_t frame[FRAME_LEN];

    eth_start(n, 2);
    for (int i = 0; i < 5; i++) {
        fill_frame(frame, FRAME_LEN, i);
        wire_send(n, frame, FRAME_LEN);
        assert_rx(n, i % 2, frame, FRAME_LEN);
        rx_desc(n, i % 2, i % 2 ? RX_WRAP : 0);
    }
    g_assert_cmphex(eth_read(n, ISR) & INT_RCOMP, ==, INT_RCOMP);
    net_stop(n);
}

/* No free descriptor: reported, and the frame arrives once there is one */
static void test_no_buffer(void)
{
    Net n = net_start("");
    uint8_t frame[FRAME_LEN];

    eth_start(n, 1);
    rx_desc(n, 0, RX_OWNED | RX_WRAP);
    fill_frame(frame, FRAME_LEN, 7);
    wire_send(n, frame, FRAME_LEN);
    wait_bits(n, ETH + RSR, 1);
    g_assert_cmphex(desc_word(n, RX_RING, 0, 1), ==, 0);
    eth_write(n, RSR, 0xf);
    rx_desc(n, 0, RX_WRAP);
    eth_write(n, IER, INT_RCOMP);
    assert_rx(n, 0, frame, FRAME_LEN);
    net_stop(n);
}

static void test_checksum_offload(void)
{
    Net n = net_start("");
    uint8_t frame[FRAME_LEN], got[2 * FRAME_LEN];

    eth_start(n, 2);
    udp_frame(frame);
    send_one(n, 0, frame, FRAME_LEN, TX_WRAP);
    g_assert_cmpint(wire_recv(n, got, sizeof(got)), ==, FRAME_LEN);
    g_assert_cmphex(lduw_be_p(got + 40), !=, 0x1111);

    /* a frame with its FCS already there is sent as it is, without the FCS */
    send_one(n, 0, frame, FRAME_LEN, TX_WRAP | 1 << 16);
    g_assert_cmpint(wire_recv(n, got, sizeof(got)), ==, FRAME_LEN - 4);
    g_assert_cmphex(lduw_be_p(got + 40), ==, 0x1111);

    /* receive: a wrong checksum is dropped, a right one marked as UDP */
    wire_send(n, frame, FRAME_LEN);
    send_one(n, 0, frame, FRAME_LEN, TX_WRAP);
    wire_recv(n, got, sizeof(got));
    wire_send(n, got, FRAME_LEN);
    assert_rx(n, 0, got, FRAME_LEN);
    g_assert_cmphex(extract32(desc_word(n, RX_RING, 0, 1), 22, 2), ==, 3);
    net_stop(n);
}

/* Rings a driver should never make must neither hang nor crash QEMU */
static void test_bad_rings(void)
{
    Net n = net_start("");
    uint8_t frame[FRAME_LEN];

    eth_start(n, 1);
    /* no buffer length */
    tx_desc(n, 0, TX_BUF, TX_LAST | TX_WRAP);
    eth_kick(n);
    /* a ring of one descriptor which never ends the frame */
    tx_desc(n, 0, TX_BUF, TX_WRAP | 0x3fff);
    eth_kick(n);
    g_assert_cmphex(eth_read(n, TSR) & (1 << 4), ==, 0);
    /* a frame of more than 16 KiB */
    for (int i = 0; i < 4; i++) {
        tx_desc(n, i, TX_BUF, 0x2000 | (i == 3 ? TX_LAST | TX_WRAP : 0));
    }
    eth_write(n, ISR, ~0u);
    eth_write(n, IER, INT_AMBA);
    eth_kick(n);
    g_assert_cmphex(eth_read(n, ISR) & INT_AMBA, ==, INT_AMBA);
    g_assert_true(wire_quiet(n));

    /* rings in a hole of the address space */
    eth_write(n, NCR, 0);
    eth_write(n, TBQPH, 0x20);
    eth_write(n, RBQPH, 0x20);
    eth_write(n, TBQP, TX_RING);
    eth_write(n, NCR, NCR_RUN | NCR_TSTART);
    fill_frame(frame, FRAME_LEN, 3);
    wire_send(n, frame, FRAME_LEN);
    wait_bits(n, ETH + RSR, 1);
    g_assert_true(wire_quiet(n));
    net_stop(n);
}

/* More ready descriptors than one register write handles */
static void test_long_ring(void)
{
    const int count = 3000;
    Net n = net_start("");
    uint8_t frame[FRAME_LEN], got[FRAME_LEN];

    eth_start(n, 1);
    fill_frame(frame, FRAME_LEN, 9);
    qtest_memwrite(n.qts, TX_BUF, frame, FRAME_LEN);
    for (int i = 0; i < count; i++) {
        tx_desc(n, i, TX_BUF, TX_LAST | FRAME_LEN);
    }
    tx_desc(n, count, 0, TX_USED | TX_WRAP);
    eth_kick(n);
    for (int i = 0; i < count; i++) {
        g_assert_cmpint(wire_recv(n, got, sizeof(got)), ==, FRAME_LEN);
    }
    g_assert_cmphex(desc_word(n, TX_RING, count - 1, 1) & TX_USED, ==,
                    TX_USED);
    net_stop(n);
}

static void test_timer(void)
{
    Net n = net_start("");
    uint32_t before;

    eth_start(n, 1);
    eth_write(n, TSL, 100);
    eth_write(n, TI, 20);           /* 20 ns a tick at 50 MHz */
    before = eth_read(n, TSL);
    qtest_clock_step(n.qts, 3 * NANOSECONDS_PER_SECOND);
    g_assert_cmpint(eth_read(n, TSL) - before, ==, 3);
    net_stop(n);
}

static void test_reset(void)
{
    Net n = net_start("");
    uint8_t frame[FRAME_LEN];

    eth_start(n, 1);
    rx_desc(n, 0, RX_OWNED | RX_WRAP);
    fill_frame(frame, FRAME_LEN, 5);
    wire_send(n, frame, FRAME_LEN);     /* waits for a buffer */
    wait_bits(n, ETH + RSR, 1);
    qtest_system_reset(n.qts);
    rp1_bring_up(n.qts);
    g_assert_cmphex(eth_read(n, NCR), ==, 0);
    g_assert_cmphex(eth_read(n, RBQP), ==, 0);
    g_assert_cmphex(eth_read(n, IMR), ==, 0x07ffffff);
    g_assert_cmphex(desc_word(n, RX_RING, 0, 1), ==, 0);
    eth_start(n, 1);
    fill_frame(frame, FRAME_LEN, 6);
    wire_send(n, frame, FRAME_LEN);
    /* the frame that waited may still come first */
    wait_bits(n, RX_RING, RX_OWNED);
    net_stop(n);
}

static void migrate(QTestState *from, const char *path)
{
    g_autofree char *uri = g_strdup_printf("exec:cat > %s", path);
    QDict *rsp;
    bool done = false;

    qtest_qmp_assert_success(from, "{ 'execute': 'migrate',"
                             " 'arguments': { 'uri': %s } }", uri);
    while (!done) {
        rsp = qtest_qmp_assert_success_ref(from,
                                           "{ 'execute': 'query-migrate' }");
        g_assert_cmpstr(qdict_get_str(rsp, "status"), !=, "failed");
        done = g_str_equal(qdict_get_str(rsp, "status"), "completed");
        qobject_unref(rsp);
        g_usleep(10000);
    }
}

static void test_migration(void)
{
    g_autofree char *path = g_strdup_printf("%s/rp1-gem-%d", g_get_tmp_dir(),
                                            getpid());
    g_autofree char *in = g_strdup_printf("-incoming 'exec:cat %s'", path);
    Net from = net_start(""), to;
    uint8_t frame[FRAME_LEN], got[2 * FRAME_LEN];

    eth_start(from, 2);
    fill_frame(frame, FRAME_LEN, 11);
    wire_send(from, frame, FRAME_LEN);
    assert_rx(from, 0, frame, FRAME_LEN);
    rx_desc(from, 1, RX_OWNED | RX_WRAP);
    wire_send(from, frame, FRAME_LEN);  /* queued: no buffer */
    wait_bits(from, ETH + RSR, 1);
    eth_write(from, TI, 20);
    mdio(from, 1, 9, 1, 0x0200);
    migrate(from.qts, path);
    net_stop(from);

    to = net_start(in);
    qtest_qmp_eventwait(to.qts, "RESUME");
    g_assert_cmphex(eth_read(to, MID), ==, 0x00070109);
    g_assert_cmphex(eth_read(to, TI), ==, 20);
    g_assert_cmphex(mdio(to, 1, 9, 0, 0), ==, 0x0200);
    /* the receive ring continues where it was, the transmit ring works */
    rx_desc(to, 1, RX_WRAP);
    fill_frame(frame, FRAME_LEN, 12);
    wire_send(to, frame, FRAME_LEN);
    assert_rx(to, 1, frame, FRAME_LEN);
    send_one(to, 0, frame, FRAME_LEN, TX_WRAP);
    /* skip QEMU's own announcements after a migration (RARP) */
    while (wire_recv(to, got, sizeof(got)) != FRAME_LEN) {
        g_assert_cmphex(lduw_be_p(got + 12), ==, 0x8035);
    }
    g_assert_cmpmem(got, FRAME_LEN, frame, FRAME_LEN);
    net_stop(to);
    unlink(path);
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);
    qtest_add_func("/rp1-gem/probe", test_probe);
    qtest_add_func("/rp1-gem/phy", test_phy);
    qtest_add_func("/rp1-gem/transmit", test_transmit);
    qtest_add_func("/rp1-gem/receive-wrap", test_receive_wrap);
    qtest_add_func("/rp1-gem/no-buffer", test_no_buffer);
    qtest_add_func("/rp1-gem/checksum-offload", test_checksum_offload);
    qtest_add_func("/rp1-gem/bad-rings", test_bad_rings);
    qtest_add_func("/rp1-gem/long-ring", test_long_ring);
    qtest_add_func("/rp1-gem/timer", test_timer);
    qtest_add_func("/rp1-gem/reset", test_reset);
    qtest_add_func("/rp1-gem/migration", test_migration);
    return g_test_run();
}
