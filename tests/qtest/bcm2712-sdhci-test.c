/*
 * QTest: data transfers of the raspi5b SD slot (mmc@fff000)
 *
 * The expectations are independent of how the controller and the card move the
 * data, so the bulk paths must give what the byte-at-a-time paths gave.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qobject/qdict.h"
#include "libqtest.h"
#include "qemu/bswap.h"
#include "qemu/units.h"

#define SDHCI_BASE      0x1000fff000ULL
#define R_SDMA          0x00
#define R_BLKSIZE       0x04
#define R_ARG           0x08
#define R_TRNMOD        0x0c
#define R_CMD           0x0e
#define R_RSP           0x10
#define R_HOSTCTL1      0x28
#define R_PWRCON        0x29
#define R_CLKCON        0x2c
#define R_NORINTSTS     0x30
#define R_ERRINTSTS     0x32
#define R_NORINTSTSEN   0x34
#define R_ERRINTSTSEN   0x36
#define R_ADMA          0x58

#define RESET_CMD       0x02
#define RSP_136         0x01
#define RSP_48          0x02
#define RSP_48_BUSY     0x03
#define CMD_DATA        0x20

#define TRN_DMA         0x01
#define TRN_BLKCNT      0x02
#define TRN_ACMD12      0x04
#define TRN_READ        0x10
#define TRN_MULTI       0x20

#define INT_TRSCMP      0x02
#define INT_DMA         0x08
#define HOSTCTL_SDMA    0x00
#define HOSTCTL_ADMA2_64 0x18
#define ADMA_VALID      0x01
#define ADMA_END        0x02
#define ADMA_TRAN       0x20
#define ADMA_LINK       0x30
#define ADMA_DESC_BYTES 12

#define BLOCK           512
#define DESC_ADDR       0x00100000
#define BUF_ADDR        0x01000000
#define SEGMENT_GAP     0x333 /* keeps segments apart and unaligned */
#define SPLIT_BLOCKS    400
#define STEP_NS         1000000
#define SDMA_BOUNDARY_512K 0x7000
#define SDSC_BYTES      (64 * MiB)
#define SDHC_BYTES      (4 * GiB)
#define CARD_ADDRESS_ERROR (1u << 30)

typedef struct Card {
    QTestState *qts;
    char *path;
    uint64_t bytes;
    uint32_t rca;
    bool manual_stop; /* no Auto CMD12: the test reads the status first */
} Card;

/* Wait until an outgoing or incoming migration has completed */
static void wait_migration(QTestState *qts)
{
    for (int i = 0; i < 1000; i++) {
        QDict *reply = qtest_qmp(qts, "{'execute': 'query-migrate'}");
        QDict *result = qdict_get_qdict(reply, "return");
        const char *status = qdict_get_try_str(result, "status");
        bool done = status && g_str_equal(status, "completed");

        g_assert(!status || !g_str_equal(status, "failed"));
        qobject_unref(reply);
        if (done) {
            return;
        }
        g_usleep(10000);
    }
    g_assert_not_reached();
}

static uint32_t command(Card *card, int cmd, uint32_t arg, int flags)
{
    qtest_writel(card->qts, SDHCI_BASE + R_ARG, arg);
    qtest_writew(card->qts, SDHCI_BASE + R_CMD, (cmd << 8) | flags);
    return qtest_readl(card->qts, SDHCI_BASE + R_RSP);
}

static void card_init(Card *card);

/* @drive is a format string with one %s for the image path */
static void card_start_drive(Card *card, uint64_t bytes, const char *drive)
{
    g_autoptr(GError) error = NULL;
    int fd = g_file_open_tmp("bcm2712-sd-XXXXXX", &card->path, &error);
    g_autofree char *option = NULL;

    g_assert_no_error(error);
    g_assert_cmpint(ftruncate(fd, bytes), ==, 0);
    close(fd);
    card->bytes = bytes;
    card->manual_stop = false;
    option = g_strdup_printf(drive, card->path);
    card->qts = qtest_initf("-machine raspi5b -drive if=sd,id=sd0,%s", option);
    card_init(card);
}

static void card_start(Card *card, uint64_t bytes)
{
    card_start_drive(card, bytes, "format=raw,file=%s");
}

/* Power the controller up and select the card */
static void card_init(Card *card)
{
    uint32_t ocr = 0;

    qtest_writew(card->qts, SDHCI_BASE + R_CLKCON, 0x0007);
    qtest_writeb(card->qts, SDHCI_BASE + R_PWRCON, 0x0f);
    qtest_writew(card->qts, SDHCI_BASE + R_NORINTSTSEN, 0x01ff);
    qtest_writew(card->qts, SDHCI_BASE + R_ERRINTSTSEN, 0xffff);
    command(card, 0, 0, 0);
    command(card, 8, 0x1aa, RSP_48);
    for (int i = 0; i < 100 && !(ocr & 0x80000000u); i++) {
        command(card, 55, 0, RSP_48);
        ocr = command(card, 41, 0x40ff8000, RSP_48);
    }
    g_assert(ocr & 0x80000000u);
    command(card, 2, 0, RSP_136);
    card->rca = command(card, 3, 0, RSP_48) & 0xffff0000u;
    command(card, 7, card->rca, RSP_48_BUSY);
    command(card, 16, BLOCK, RSP_48);
}

static void card_stop(Card *card)
{
    qtest_quit(card->qts);
    unlink(card->path);
    g_free(card->path);
}

static uint32_t card_arg(Card *card, uint64_t block)
{
    return card->bytes > 2 * GiB ? block : block * BLOCK;
}

static uint32_t card_status(Card *card)
{
    return command(card, 13, card->rca, RSP_48);
}

static uint32_t segment_bytes(uint32_t size)
{
    return size ? size : 64 * KiB; /* a descriptor length of 0 means 64 KiB */
}

/* Write an ADMA2 table for consecutive segments of the given sizes */
static void set_descriptors(Card *card, const uint32_t *sizes, int count)
{
    uint64_t addr = BUF_ADDR;

    for (int i = 0; i < count; i++) {
        uint8_t desc[ADMA_DESC_BYTES] = { ADMA_VALID | ADMA_TRAN };

        desc[0] |= i == count - 1 ? ADMA_END : 0;
        stw_le_p(desc + 2, sizes[i]);
        stq_le_p(desc + 4, addr);
        qtest_memwrite(card->qts, DESC_ADDR + i * sizeof(desc), desc,
                       sizeof(desc));
        addr += segment_bytes(sizes[i]) + SEGMENT_GAP;
    }
}

/* Copy between a flat host buffer and the scattered guest segments */
static void copy_segments(Card *card, const uint32_t *sizes, int count,
                          uint8_t *data, bool to_guest)
{
    uint64_t addr = BUF_ADDR;

    for (int i = 0; i < count; i++) {
        uint32_t size = segment_bytes(sizes[i]);

        if (to_guest) {
            qtest_memwrite(card->qts, addr, data, size);
        } else {
            qtest_memread(card->qts, addr, data, size);
        }
        data += size;
        addr += size + SEGMENT_GAP;
    }
}

#define SLOW_LIMIT_US (30 * G_USEC_PER_SEC)

/*
 * Wait for one of the status bits in @mask.  A long ADMA table continues on a
 * timer, so the virtual clock has to move; the card I/O takes host time, so
 * the deadline is a real one.
 */
static uint16_t wait_status(Card *card, uint16_t mask)
{
    const int64_t deadline = g_get_monotonic_time() + SLOW_LIMIT_US;
    uint16_t status = 0;

    while (!(status & mask) && g_get_monotonic_time() < deadline) {
        qtest_clock_step(card->qts, STEP_NS);
        status = qtest_readw(card->qts, SDHCI_BASE + R_NORINTSTS);
    }
    return status;
}

static void wait_complete(Card *card)
{
    g_assert(wait_status(card, INT_TRSCMP) & INT_TRSCMP);
}

static void transfer_start(Card *card, uint64_t block, uint32_t blocks,
                           bool read, uint8_t hostctl, uint16_t blksize)
{
    uint16_t mode = TRN_DMA | TRN_BLKCNT | TRN_MULTI |
                    (card->manual_stop ? 0 : TRN_ACMD12) |
                    (read ? TRN_READ : 0);
    int cmd = read ? 18 : 25;

    qtest_writew(card->qts, SDHCI_BASE + R_NORINTSTS, 0xffff);
    qtest_writew(card->qts, SDHCI_BASE + R_ERRINTSTS, 0xffff);
    qtest_writeb(card->qts, SDHCI_BASE + R_HOSTCTL1, hostctl);
    qtest_writew(card->qts, SDHCI_BASE + R_BLKSIZE, blksize);
    qtest_writew(card->qts, SDHCI_BASE + R_BLKSIZE + 2, blocks);
    qtest_writel(card->qts, SDHCI_BASE + R_ARG, card_arg(card, block));
    qtest_writel(card->qts, SDHCI_BASE + R_TRNMOD,
                 mode | (((cmd << 8) | RSP_48 | CMD_DATA) << 16));
}

static void adma_transfer(Card *card, uint64_t block, const uint32_t *sizes,
                          int count, uint8_t *data, bool read)
{
    uint32_t total = 0;

    for (int i = 0; i < count; i++) {
        total += segment_bytes(sizes[i]);
    }
    g_assert_cmpuint(total % BLOCK, ==, 0);
    set_descriptors(card, sizes, count);
    if (!read) {
        copy_segments(card, sizes, count, data, true);
    }
    qtest_writel(card->qts, SDHCI_BASE + R_ADMA, DESC_ADDR);
    qtest_writel(card->qts, SDHCI_BASE + R_ADMA + 4, 0);
    transfer_start(card, block, total / BLOCK, read, HOSTCTL_ADMA2_64,
                   BLOCK);
    wait_complete(card);
    g_assert_cmphex(qtest_readw(card->qts, SDHCI_BASE + R_ERRINTSTS), ==, 0);
    if (read) {
        copy_segments(card, sizes, count, data, false);
    }
}

static uint8_t *pattern(size_t length, uint32_t seed)
{
    uint8_t *data = g_malloc(length);
    g_autoptr(GRand) rand = g_rand_new_with_seed(seed);

    for (size_t i = 0; i < length; i++) {
        data[i] = g_rand_int(rand);
    }
    return data;
}

static void assert_file(Card *card, uint64_t offset, const uint8_t *want,
                        size_t length)
{
    g_autofree uint8_t *got = g_malloc(length);
    int fd = open(card->path, O_RDONLY);

    g_assert_cmpint(fd, >=, 0);
    g_assert_cmpint(pread(fd, got, length, offset), ==, length);
    close(fd);
    g_assert(memcmp(got, want, length) == 0);
}

/* Append the segment that brings the table to @length bytes */
static int complete_table(uint32_t *sizes, const uint32_t *head, int count,
                          size_t length)
{
    size_t used = 0;

    for (int i = 0; i < count; i++) {
        sizes[i] = head[i];
        used += segment_bytes(head[i]);
    }
    g_assert_cmpuint(used, <, length);
    g_assert_cmpuint(length - used, <, 64 * KiB);
    sizes[count] = length - used;
    return count + 1;
}

/* Descriptors that split blocks, exceed the bounce buffer and end unaligned */
static void test_adma_split(const void *opaque)
{
    static const uint32_t out[] = { 1, 511, 700, 0, 4, 60000, 1028, 0,
                                    1536, 1000, 776 };
    static const uint32_t in[] = { 512, 3, 65535, 2, 0, 30000, 35000, 556 };
    const size_t length = SPLIT_BLOCKS * BLOCK;
    uint32_t write_sizes[G_N_ELEMENTS(out) + 1];
    uint32_t read_sizes[G_N_ELEMENTS(in) + 1];
    g_autofree uint8_t *sent = pattern(length, 1);
    g_autofree uint8_t *got = g_malloc0(length);
    int writes = complete_table(write_sizes, out, G_N_ELEMENTS(out), length);
    int reads = complete_table(read_sizes, in, G_N_ELEMENTS(in), length);
    Card card;

    card_start(&card, *(const uint64_t *)opaque);
    adma_transfer(&card, 5, write_sizes, writes, sent, false);
    adma_transfer(&card, 5, read_sizes, reads, got, true);
    g_assert(memcmp(got, sent, length) == 0);
    g_assert_cmphex(card_status(&card) & CARD_ADDRESS_ERROR, ==, 0);
    assert_file(&card, 5 * BLOCK, sent, length);
    card_stop(&card);
}

static void sdma_transfer(Card *card, uint64_t addr, uint32_t blocks,
                          bool read)
{
    qtest_writel(card->qts, SDHCI_BASE + R_SDMA, addr);
    transfer_start(card, 9, blocks, read, HOSTCTL_SDMA,
                   BLOCK | SDMA_BOUNDARY_512K);
    wait_complete(card);
}

/*
 * With a 4 KiB buffer boundary the transfer stops after eight blocks.  (This
 * model ignores the address write that would resume it, so no resume here.)
 */
static void check_boundary_stop(Card *card, uint32_t blocks,
                                const uint8_t *want)
{
    const uint32_t boundary = 4 * KiB;
    g_autofree uint8_t *got = g_malloc(2 * boundary);
    g_autofree uint8_t *zero = g_malloc0(boundary);

    qtest_memset(card->qts, BUF_ADDR, 0, 2 * boundary);
    qtest_writel(card->qts, SDHCI_BASE + R_SDMA, BUF_ADDR);
    transfer_start(card, 9, blocks, true, HOSTCTL_SDMA, BLOCK);
    g_assert_cmphex(wait_status(card, INT_DMA | INT_TRSCMP) &
                    (INT_DMA | INT_TRSCMP), ==, INT_DMA);
    g_assert_cmpuint(qtest_readw(card->qts, SDHCI_BASE + R_BLKSIZE + 2), ==,
                     blocks - boundary / BLOCK);
    g_assert_cmphex(qtest_readl(card->qts, SDHCI_BASE + R_SDMA), ==,
                    BUF_ADDR + boundary);
    qtest_memread(card->qts, BUF_ADDR, got, 2 * boundary);
    g_assert(memcmp(got, want, boundary) == 0);
    g_assert(memcmp(got + boundary, zero, boundary) == 0);
}

/* Starting on the boundary and off it take different paths in the model */
static void test_sdma(const void *opaque)
{
    const uint32_t blocks = 40, starts[] = { 0, 0x1234 };
    const size_t length = blocks * BLOCK;
    g_autofree uint8_t *sent = pattern(length, 2);
    Card card;

    card_start(&card, *(const uint64_t *)opaque);
    for (int i = 0; i < G_N_ELEMENTS(starts); i++) {
        g_autofree uint8_t *got = g_malloc0(length);
        uint64_t back = BUF_ADDR + MiB + starts[i];

        qtest_memwrite(card.qts, BUF_ADDR + starts[i], sent, length);
        sdma_transfer(&card, BUF_ADDR + starts[i], blocks, false);
        sdma_transfer(&card, back, blocks, true);
        qtest_memread(card.qts, back, got, length);
        g_assert(memcmp(got, sent, length) == 0);
        assert_file(&card, 9 * BLOCK, sent, length);
    }
    check_boundary_stop(&card, blocks, sent);
    card_stop(&card);
}


/* A register block that refuses these accesses: DMA to it fails */
#define BAD_SDMA_ADDR   0x7d508502
#define R_BLKCNT        (R_BLKSIZE + 2)
#define R_PRNSTS        0x24
#define PRNSTS_BUSY     0x306 /* data inhibit, DAT active, reading, writing */
#define INT_ERR         0x8000
#define ERR_ADMA        0x0200

/* The transfer is over, the error is flagged and nothing more happens */
static void assert_dma_error(Card *card, uint32_t blocks_left)
{
    /* A card read is in flight for a moment; bounded, like wait_complete() */
    for (int i = 0; i < 1000 &&
         !(qtest_readw(card->qts, SDHCI_BASE + R_NORINTSTS) & INT_ERR); i++) {
        qtest_clock_step(card->qts, STEP_NS);
    }
    g_assert_cmphex(qtest_readw(card->qts, SDHCI_BASE + R_NORINTSTS) &
                    (INT_ERR | INT_TRSCMP), ==, INT_ERR);
    g_assert_cmphex(qtest_readw(card->qts, SDHCI_BASE + R_ERRINTSTS), ==,
                    ERR_ADMA);
    g_assert_cmphex(qtest_readl(card->qts, SDHCI_BASE + R_PRNSTS) &
                    PRNSTS_BUSY, ==, 0);
    g_assert_cmpuint(qtest_readw(card->qts, SDHCI_BASE + R_BLKCNT), ==,
                     blocks_left);
    qtest_clock_step(card->qts, STEP_NS);
    g_assert_cmphex(qtest_readw(card->qts, SDHCI_BASE + R_NORINTSTS) &
                    INT_TRSCMP, ==, 0);
}

static void test_sdma_error(void)
{
    g_autofree uint8_t *zero = g_malloc0(8 * BLOCK);
    Card card;

    card_start(&card, SDHC_BYTES);
    for (int read = 0; read <= 1; read++) {
        for (int blocks = 1; blocks <= 8; blocks += 7) {
            qtest_writel(card.qts, SDHCI_BASE + R_SDMA, BAD_SDMA_ADDR);
            transfer_start(&card, 9, blocks, read, HOSTCTL_SDMA,
                           BLOCK | SDMA_BOUNDARY_512K);
            assert_dma_error(&card, blocks);
            g_assert_cmphex(qtest_readl(card.qts, SDHCI_BASE + R_SDMA), ==,
                            BAD_SDMA_ADDR);
            command(&card, 12, 0, RSP_48_BUSY);
        }
    }
    assert_file(&card, 9 * BLOCK, zero, 8 * BLOCK);
    card_stop(&card);
}

/* The second of three descriptors points outside RAM */
static void test_adma_error(const void *opaque)
{
    static const uint32_t sizes[] = { 4 * BLOCK, 4 * BLOCK, 4 * BLOCK };
    const bool read = (uintptr_t)opaque;
    g_autofree uint8_t *data = pattern(12 * BLOCK, 9);
    g_autofree uint8_t *got = g_malloc(12 * BLOCK);
    g_autofree uint8_t *zero = g_malloc0(12 * BLOCK);
    uint64_t bad = cpu_to_le64(SDHCI_BASE);
    Card card;

    card_start(&card, SDHC_BYTES);
    set_descriptors(&card, sizes, 3);
    qtest_memwrite(card.qts, DESC_ADDR + ADMA_DESC_BYTES + 4, &bad, 8);
    if (!read) {
        copy_segments(&card, sizes, 3, data, true);
    }
    qtest_writel(card.qts, SDHCI_BASE + R_ADMA, DESC_ADDR);
    qtest_writel(card.qts, SDHCI_BASE + R_ADMA + 4, 0);
    transfer_start(&card, 9, 12, read, HOSTCTL_ADMA2_64, BLOCK);
    assert_dma_error(&card, 8);
    g_assert_cmphex(qtest_readl(card.qts, SDHCI_BASE + R_ADMA), ==,
                    DESC_ADDR + ADMA_DESC_BYTES);
    if (read) {
        /* the third segment was never filled */
        copy_segments(&card, sizes, 1, got, false);
        qtest_memread(card.qts, BUF_ADDR + 2 * (4 * BLOCK + SEGMENT_GAP),
                      got + 4 * BLOCK, 4 * BLOCK);
        g_assert(memcmp(got + 4 * BLOCK, zero, 4 * BLOCK) == 0);
    } else {
        assert_file(&card, 9 * BLOCK, data, 4 * BLOCK);
        assert_file(&card, 13 * BLOCK, zero, 8 * BLOCK);
    }
    card_stop(&card);
}

static void add_dma_error_tests(void)
{
    qtest_add_func("/bcm2712-sdhci/dma-error/sdma", test_sdma_error);
    qtest_add_data_func("/bcm2712-sdhci/dma-error/adma-write",
                        (void *)0, test_adma_error);
    qtest_add_data_func("/bcm2712-sdhci/dma-error/adma-read",
                        (void *)1, test_adma_error);
}
static void stop_past_end(Card *card)
{
    g_assert(card_status(card) & CARD_ADDRESS_ERROR);
    command(card, 12, 0, RSP_48_BUSY);
}

/* The last block transfers; what lies beyond raises ADDRESS_ERROR */
static void test_past_end(const void *opaque)
{
    static const uint32_t sizes[] = { 4 * BLOCK };
    const uint64_t bytes = *(const uint64_t *)opaque;
    const uint64_t last = bytes / BLOCK - 1;
    g_autofree uint8_t *sent = pattern(4 * BLOCK, 7);
    g_autofree uint8_t *got = g_malloc(4 * BLOCK);
    g_autofree uint8_t *zero = g_malloc0(4 * BLOCK);
    struct stat st;
    Card card;

    card_start(&card, bytes);
    card.manual_stop = true;
    adma_transfer(&card, last, sizes, 1, sent, false);
    stop_past_end(&card);
    assert_file(&card, last * BLOCK, sent, BLOCK);
    g_assert_cmpint(stat(card.path, &st), ==, 0);
    g_assert_cmpuint(st.st_size, ==, bytes);

    memset(got, 0xaa, 4 * BLOCK);
    adma_transfer(&card, last, sizes, 1, got, true);
    stop_past_end(&card);
    g_assert(memcmp(got, sent, BLOCK) == 0);
    g_assert(memcmp(got + BLOCK, zero, 3 * BLOCK) == 0);
    card_stop(&card);
}

/* CMD23 ends the card's transfer before the host's block count is used up */
/* CMD32, CMD33 and CMD38: erased blocks read as 0, their neighbours stay */
static void test_erase(const void *opaque)
{
    const uint32_t sizes[] = { 8 * BLOCK };
    g_autofree uint8_t *data = pattern(8 * BLOCK, 7);
    Card card;

    card_start(&card, *(const uint64_t *)opaque);
    adma_transfer(&card, 8, sizes, 1, data, false);
    command(&card, 32, card_arg(&card, 10), RSP_48);
    command(&card, 33, card_arg(&card, 13), RSP_48);
    qtest_writew(card.qts, SDHCI_BASE + R_NORINTSTS, 0xffff);
    command(&card, 38, 0, RSP_48_BUSY);
    /* The card is busy until then, as a driver knows */
    wait_complete(&card);
    memset(data + 2 * BLOCK, 0, 4 * BLOCK);
    assert_file(&card, 8 * BLOCK, data, 8 * BLOCK);
    card_stop(&card);
}

static void test_block_count(const void *opaque)
{
    static const uint32_t sizes[] = { 4 * BLOCK };
    g_autofree uint8_t *first = pattern(4 * BLOCK, 11);
    g_autofree uint8_t *second = pattern(4 * BLOCK, 12);
    g_autofree uint8_t *got = g_malloc(4 * BLOCK);
    g_autofree uint8_t *zero = g_malloc0(4 * BLOCK);
    Card card;

    card_start(&card, *(const uint64_t *)opaque);
    adma_transfer(&card, 100, sizes, 1, first, false);

    command(&card, 23, 2, RSP_48);
    adma_transfer(&card, 100, sizes, 1, second, false);
    assert_file(&card, 100 * BLOCK, second, 2 * BLOCK);
    assert_file(&card, 102 * BLOCK, first + 2 * BLOCK, 2 * BLOCK);

    command(&card, 23, 2, RSP_48);
    adma_transfer(&card, 100, sizes, 1, got, true);
    g_assert(memcmp(got, second, 2 * BLOCK) == 0);
    g_assert(memcmp(got + 2 * BLOCK, zero, 2 * BLOCK) == 0);
    card_stop(&card);
}

/*
 * Asynchronous transfers.  Under qtest the block layer's throttle runs on the
 * virtual clock, so a throttled request stays pending until the test steps the
 * clock: a controller that waits for it inside a register access hangs here.
 */
#define SLOW_DRIVE "format=raw,file=%s,throttling.iops-total=1"
#define SLOW_STEP_NS (100 * 1000 * 1000)
#define PRNSTS_CMD_INHIBIT  (1u << 0)
#define PRNSTS_DATA_INHIBIT (1u << 1)
#define PRNSTS_DAT_ACTIVE   (1u << 2)
#define PRNSTS_DAT0         (1u << 20)
#define INT_CMDCMP      0x01
#define ERR_DATA_CRC    0x0020
#define RESET_DATA      0x04
#define RESET_ALL       0x01
#define R_SWRST         0x2f
#define QMP_LIMIT_US    50000
#define PENDING_BLOCKS  64
#define PENDING_FIRST   128

static const uint32_t pending_sizes[] = { 8 * KiB, 8 * KiB, 8 * KiB, 8 * KiB };

static uint16_t interrupts(Card *card)
{
    return qtest_readw(card->qts, SDHCI_BASE + R_NORINTSTS);
}

static uint32_t present_state(Card *card)
{
    return qtest_readl(card->qts, SDHCI_BASE + R_PRNSTS);
}

/*
 * The throttle runs on the virtual clock, but the request behind it needs real
 * time on the host: step the one and give the other, up to a real deadline.
 */
static void wait_slow(Card *card, uint16_t wanted)
{
    const int64_t deadline = g_get_monotonic_time() + SLOW_LIMIT_US;

    while ((interrupts(card) & wanted) != wanted &&
           g_get_monotonic_time() < deadline) {
        qtest_clock_step(card->qts, SLOW_STEP_NS);
        g_usleep(1000);
    }
    g_assert_cmphex(interrupts(card) & wanted, ==, wanted);
}

static void spend_budget(Card *card);

/*
 * Start a four descriptor write that the throttle keeps in flight.  On a new
 * SLOW_DRIVE its first request passes at once; call spend_budget() first where
 * no block of the transfer may be counted before the clock is stepped.
 */
static uint8_t *start_pending_write(Card *card)
{
    uint8_t *data = pattern(PENDING_BLOCKS * BLOCK, 11);

    set_descriptors(card, pending_sizes, G_N_ELEMENTS(pending_sizes));
    copy_segments(card, pending_sizes, G_N_ELEMENTS(pending_sizes), data, true);
    qtest_writel(card->qts, SDHCI_BASE + R_ADMA, DESC_ADDR);
    qtest_writel(card->qts, SDHCI_BASE + R_ADMA + 4, 0);
    transfer_start(card, PENDING_FIRST, PENDING_BLOCKS, false,
                   HOSTCTL_ADMA2_64, BLOCK);
    return data;
}

static void assert_pending(Card *card)
{
    g_assert_cmphex(present_state(card) &
                    (PRNSTS_DATA_INHIBIT | PRNSTS_DAT_ACTIVE | PRNSTS_DAT0),
                    ==, PRNSTS_DATA_INHIBIT | PRNSTS_DAT_ACTIVE);
    g_assert_cmphex(interrupts(card) & INT_TRSCMP, ==, 0);
}

static void assert_idle(Card *card)
{
    g_assert_cmphex(present_state(card) &
                    (PRNSTS_DATA_INHIBIT | PRNSTS_DAT_ACTIVE), ==, 0);
}

/* A fresh transfer works, and nothing late disturbs it */
static void assert_usable(Card *card)
{
    g_autofree uint8_t *data = pattern(8 * BLOCK, 5);
    static const uint32_t sizes[] = { 8 * BLOCK };

    set_descriptors(card, sizes, 1);
    copy_segments(card, sizes, 1, data, true);
    qtest_writel(card->qts, SDHCI_BASE + R_ADMA, DESC_ADDR);
    transfer_start(card, 512, 8, false, HOSTCTL_ADMA2_64, BLOCK);
    wait_slow(card, INT_TRSCMP);
    g_assert_cmphex(qtest_readw(card->qts, SDHCI_BASE + R_ERRINTSTS), ==, 0);
    assert_file(card, 512 * BLOCK, data, 8 * BLOCK);
}

static void assert_qmp_quick(QTestState *qts)
{
    int64_t began = g_get_monotonic_time();

    qtest_qmp_assert_success(qts, "{'execute': 'query-status'}");
    g_assert_cmpint(g_get_monotonic_time() - began, <, QMP_LIMIT_US);
}

static void test_async_pending(void)
{
    g_autofree uint8_t *data = NULL;
    Card card;

    card_start_drive(&card, SDHC_BYTES, SLOW_DRIVE);
    data = start_pending_write(&card);
    assert_pending(&card);
    assert_qmp_quick(card.qts);
    wait_slow(&card, INT_TRSCMP);
    assert_idle(&card);
    assert_file(&card, PENDING_FIRST * BLOCK, data, PENDING_BLOCKS * BLOCK);
    card_stop(&card);
}

static void test_async_reset(const void *opaque)
{
    const uint8_t which = (uintptr_t)opaque;
    g_autofree uint8_t *data = NULL;
    Card card;

    card_start_drive(&card, SDHC_BYTES, SLOW_DRIVE);
    data = start_pending_write(&card);
    assert_pending(&card);
    qtest_writeb(card.qts, SDHCI_BASE + R_SWRST, which);
    assert_idle(&card);
    g_assert_cmphex(interrupts(&card) & (INT_TRSCMP | INT_DMA), ==, 0);
    qtest_clock_step(card.qts, 10LL * SLOW_STEP_NS);
    g_assert_cmphex(interrupts(&card) & (INT_TRSCMP | INT_DMA), ==, 0);
    if (which == RESET_ALL) {
        card_init(&card);
    } else {
        command(&card, 12, 0, RSP_48_BUSY);
    }
    assert_usable(&card);
    card_stop(&card);
}

static void test_async_system_reset(void)
{
    g_autofree uint8_t *data = NULL;
    Card card;

    card_start_drive(&card, SDHC_BYTES, SLOW_DRIVE);
    data = start_pending_write(&card);
    assert_pending(&card);
    qtest_system_reset(card.qts);
    g_assert_cmphex(interrupts(&card), ==, 0);
    card_init(&card);
    assert_usable(&card);
    card_stop(&card);
}

/* CMD13 waits for the transfer; CMD12 ends it */
static void test_async_command(void)
{
    g_autofree uint8_t *data = NULL;
    g_autofree uint8_t *more = NULL;
    Card card;

    card_start_drive(&card, SDHC_BYTES, SLOW_DRIVE);
    data = start_pending_write(&card);
    card_status(&card);
    assert_file(&card, PENDING_FIRST * BLOCK, data, PENDING_BLOCKS * BLOCK);
    assert_usable(&card);
    more = start_pending_write(&card);
    assert_pending(&card);
    command(&card, 12, 0, RSP_48_BUSY);
    assert_idle(&card);
    assert_usable(&card);
    card_stop(&card);
}

/* The host fails a write in the middle of the table */
static void test_async_io_error(void)
{
    g_autofree uint8_t *data = NULL;
    Card card;

    card_start_drive(&card, SDHC_BYTES,
                     "driver=raw,file.driver=blkdebug,"
                     "file.image.filename=%s,"
                     "file.inject-error.0.event=write_aio,"
                     "file.inject-error.0.sector=160");
    data = start_pending_write(&card);
    wait_slow(&card, INT_ERR);
    g_assert_cmphex(qtest_readw(card.qts, SDHCI_BASE + R_ERRINTSTS), ==,
                    ERR_DATA_CRC);
    g_assert_cmphex(interrupts(&card) & INT_TRSCMP, ==, 0);
    /* stopped at the third descriptor, the one that covers block 160 */
    g_assert_cmphex(qtest_readl(card.qts, SDHCI_BASE + R_ADMA), ==,
                    DESC_ADDR + 2 * ADMA_DESC_BYTES);
    assert_file(&card, PENDING_FIRST * BLOCK, data, 32 * BLOCK);
    card_stop(&card);
}

/* Stopping the machine finishes the request: the state is at rest */
static void test_async_stop_and_migrate(void)
{
    g_autofree char *file = NULL;
    g_autofree char *uri = NULL;
    g_autofree uint8_t *data = NULL;
    Card card;
    int fd = g_file_open_tmp("bcm2712-mig-XXXXXX", &file, NULL);

    close(fd);
    uri = g_strdup_printf("file:%s", file);
    card_start_drive(&card, SDHC_BYTES, SLOW_DRIVE);
    data = start_pending_write(&card);
    assert_pending(&card);
    qtest_qmp_assert_success(card.qts, "{'execute': 'stop'}");
    assert_file(&card, PENDING_FIRST * BLOCK, data, PENDING_BLOCKS * BLOCK);
    qtest_qmp_assert_success(card.qts, "{'execute': 'migrate',"
                             " 'arguments': {'uri': %s}}", uri);
    wait_migration(card.qts);
    qtest_quit(card.qts);

    card.qts = qtest_initf("-machine raspi5b -drive if=sd,id=sd0,"
                           "format=raw,file=%s -incoming %s", card.path, uri);
    wait_migration(card.qts);
    g_assert_cmphex(interrupts(&card) & INT_TRSCMP, ==, INT_TRSCMP);
    assert_idle(&card);
    qtest_qmp_assert_success(card.qts, "{'execute': 'cont'}");
    assert_usable(&card);
    unlink(file);
    card_stop(&card);
}

#define PRNSTS_CARD     (1u << 16)
#define INT_REMOVE      0x80

/* The card is gone: the transfer ended with an error and nothing follows */
static void assert_removed(Card *card)
{
    for (int i = 0; i < 2; i++) {
        g_assert_cmphex(present_state(card) &
                        (PRNSTS_CARD | PRNSTS_CMD_INHIBIT | PRNSTS_BUSY),
                        ==, 0);
        g_assert_cmphex(interrupts(card) &
                        (INT_REMOVE | INT_ERR | INT_TRSCMP | INT_DMA),
                        ==, INT_REMOVE | INT_ERR);
        g_assert_cmphex(qtest_readw(card->qts, SDHCI_BASE + R_ERRINTSTS), ==,
                        ERR_DATA_CRC);
        g_assert_cmpuint(qtest_readw(card->qts, SDHCI_BASE + R_BLKCNT), ==,
                         PENDING_BLOCKS);
        qtest_clock_step(card->qts, 10LL * SLOW_STEP_NS);
    }
}

static void test_async_eject(void)
{
    g_autofree uint8_t *data = NULL;
    Card card;

    card_start_drive(&card, SDHC_BYTES, SLOW_DRIVE);
    spend_budget(&card);
    data = start_pending_write(&card);
    assert_pending(&card);
    g_assert_cmpuint(qtest_readw(card.qts, SDHCI_BASE + R_BLKCNT), ==,
                     PENDING_BLOCKS);
    qtest_qmp_assert_success(card.qts, "{'execute': 'eject', 'arguments':"
                             " {'device': 'sd0', 'force': true}}");
    assert_removed(&card);
    assert_qmp_quick(card.qts);
    card_stop(&card);
}

/* The same under a multi block read: guest memory stays as it was */
static void test_async_eject_read(void)
{
    const size_t length = PENDING_BLOCKS * BLOCK;
    g_autofree uint8_t *data = pattern(length, 39);
    g_autofree uint8_t *zero = g_malloc0(length);
    g_autofree uint8_t *got = g_malloc(length);
    Card card;
    int fd;

    card_start_drive(&card, SDHC_BYTES, SLOW_DRIVE);
    fd = open(card.path, O_WRONLY);
    g_assert_cmpint(fd, >=, 0);
    g_assert_cmpint(pwrite(fd, data, length, PENDING_FIRST * BLOCK), ==,
                    length);
    close(fd);
    spend_budget(&card);
    set_descriptors(&card, pending_sizes, G_N_ELEMENTS(pending_sizes));
    copy_segments(&card, pending_sizes, G_N_ELEMENTS(pending_sizes), zero,
                  true);
    qtest_writel(card.qts, SDHCI_BASE + R_ADMA, DESC_ADDR);
    qtest_writel(card.qts, SDHCI_BASE + R_ADMA + 4, 0);
    transfer_start(&card, PENDING_FIRST, PENDING_BLOCKS, true,
                   HOSTCTL_ADMA2_64, BLOCK);
    /* a read does not hold DAT0 low, unlike what assert_pending() expects */
    g_assert_cmphex(present_state(&card) &
                    (PRNSTS_DATA_INHIBIT | PRNSTS_DAT_ACTIVE),
                    ==, PRNSTS_DATA_INHIBIT | PRNSTS_DAT_ACTIVE);
    g_assert_cmphex(interrupts(&card) & INT_TRSCMP, ==, 0);
    qtest_qmp_assert_success(card.qts, "{'execute': 'eject', 'arguments':"
                             " {'device': 'sd0', 'force': true}}");
    assert_removed(&card);
    copy_segments(&card, pending_sizes, G_N_ELEMENTS(pending_sizes), got,
                  false);
    g_assert(memcmp(got, zero, length) == 0);
    card_stop(&card);
}

static void test_async_quit(void)
{
    g_autofree uint8_t *data = NULL;
    Card card;

    card_start_drive(&card, SDHC_BYTES, SLOW_DRIVE);
    data = start_pending_write(&card);
    assert_pending(&card);
    card_stop(&card); /* qtest_quit() checks that QEMU exits cleanly */
}

/* A table that links to itself is walked a few descriptors at a time */
static void test_async_descriptor_loop(void)
{
    uint8_t link[ADMA_DESC_BYTES] = { ADMA_VALID | ADMA_LINK };
    Card card;

    card_start_drive(&card, SDHC_BYTES, SLOW_DRIVE);
    stq_le_p(link + 4, DESC_ADDR);
    qtest_memwrite(card.qts, DESC_ADDR, link, sizeof(link));
    qtest_writel(card.qts, SDHCI_BASE + R_ADMA, DESC_ADDR);
    qtest_writel(card.qts, SDHCI_BASE + R_ADMA + 4, 0);
    transfer_start(&card, 0, 8, false, HOSTCTL_ADMA2_64, BLOCK);
    qtest_clock_step(card.qts, STEP_NS);
    assert_qmp_quick(card.qts);
    qtest_writeb(card.qts, SDHCI_BASE + R_SWRST, RESET_DATA);
    command(&card, 12, 0, RSP_48_BUSY);
    assert_usable(&card);
    card_stop(&card);
}

static void test_async_erase(void)
{
    g_autofree uint8_t *data = pattern(8 * BLOCK, 7);
    g_autofree uint8_t *zero = g_malloc0(8 * BLOCK);
    static const uint32_t sizes[] = { 8 * BLOCK };
    Card card;

    card_start_drive(&card, SDHC_BYTES, SLOW_DRIVE);
    set_descriptors(&card, sizes, 1);
    copy_segments(&card, sizes, 1, data, true);
    qtest_writel(card.qts, SDHCI_BASE + R_ADMA, DESC_ADDR);
    transfer_start(&card, 8, 8, false, HOSTCTL_ADMA2_64, BLOCK);
    wait_slow(&card, INT_TRSCMP);
    command(&card, 32, 8, RSP_48);
    command(&card, 33, 15, RSP_48);
    qtest_writew(card.qts, SDHCI_BASE + R_NORINTSTS, 0xffff);
    command(&card, 38, 0, RSP_48_BUSY);
    g_assert_cmphex(present_state(&card) & (PRNSTS_CMD_INHIBIT | PRNSTS_DAT0),
                    ==, PRNSTS_CMD_INHIBIT);
    g_assert_cmphex(interrupts(&card) & (INT_CMDCMP | INT_TRSCMP), ==, 0);
    assert_qmp_quick(card.qts);
    wait_slow(&card, INT_CMDCMP | INT_TRSCMP);
    g_assert_cmphex(present_state(&card) & (PRNSTS_CMD_INHIBIT | PRNSTS_DAT0),
                    ==, PRNSTS_DAT0);
    assert_file(&card, 8 * BLOCK, zero, 8 * BLOCK);
    card_stop(&card);
}

static void wait_idle(Card *card)
{
    const int64_t deadline = g_get_monotonic_time() + SLOW_LIMIT_US;
    const uint32_t busy = PRNSTS_CMD_INHIBIT | PRNSTS_DATA_INHIBIT;

    while ((present_state(card) & busy) &&
           g_get_monotonic_time() < deadline) {
        qtest_clock_step(card->qts, SLOW_STEP_NS);
        g_usleep(1000);
    }
    g_assert_cmphex(present_state(card) & busy, ==, 0);
}

/* Write eight blocks of @data at block 8 */
static void write_eight(Card *card, uint8_t *data)
{
    static const uint32_t sizes[] = { 8 * BLOCK };

    set_descriptors(card, sizes, 1);
    copy_segments(card, sizes, 1, data, true);
    qtest_writel(card->qts, SDHCI_BASE + R_ADMA, DESC_ADDR);
    transfer_start(card, 8, 8, false, HOSTCTL_ADMA2_64, BLOCK);
}

static void erase_start(Card *card, uint64_t first, uint64_t last)
{
    command(card, 32, card_arg(card, first), RSP_48);
    command(card, 33, card_arg(card, last), RSP_48);
    qtest_writew(card->qts, SDHCI_BASE + R_NORINTSTS, 0xffff);
    command(card, 38, 0, RSP_48_BUSY);
}

/* A write issued while the card still erases lands after the erase */
static void test_async_erase_order(void)
{
    g_autofree uint8_t *old = pattern(8 * BLOCK, 21);
    g_autofree uint8_t *new = pattern(8 * BLOCK, 22);
    g_autofree uint8_t *zero = g_malloc0(8 * BLOCK);
    Card card;

    card_start_drive(&card, SDHC_BYTES, SLOW_DRIVE);
    write_eight(&card, old);
    wait_slow(&card, INT_TRSCMP);
    erase_start(&card, 8, 23);
    g_assert_cmphex(present_state(&card) & PRNSTS_CMD_INHIBIT, !=, 0);
    write_eight(&card, new);
    wait_idle(&card);
    assert_file(&card, 8 * BLOCK, new, 8 * BLOCK);
    assert_file(&card, 16 * BLOCK, zero, 8 * BLOCK);
    card_stop(&card);
}

/* A CMD line reset leaves a data transfer alone */
static void test_async_reset_cmd(void)
{
    g_autofree uint8_t *data = NULL;
    Card card;

    card_start_drive(&card, SDHC_BYTES, SLOW_DRIVE);
    data = start_pending_write(&card);
    qtest_writeb(card.qts, SDHCI_BASE + R_SWRST, RESET_CMD);
    assert_pending(&card);
    wait_slow(&card, INT_TRSCMP);
    assert_file(&card, PENDING_FIRST * BLOCK, data, PENDING_BLOCKS * BLOCK);
    card_stop(&card);
}

/*
 * Use up the throttle's budget with @data at block 8.  The clock must stand
 * still: the first request passes without it, and every step that would be
 * taken while the host works refills the budget.
 */
static void spend_budget_with(Card *card, uint8_t *data)
{
    const int64_t deadline = g_get_monotonic_time() + SLOW_LIMIT_US;

    write_eight(card, data);
    while (!(interrupts(card) & INT_TRSCMP) &&
           g_get_monotonic_time() < deadline) {
        g_usleep(1000);
    }
    g_assert_cmphex(interrupts(card) & INT_TRSCMP, ==, INT_TRSCMP);
}

/*
 * Put @data at block 8 of a slow card whose next request stays pending.  Guest
 * memory at BUF_ADDR is cleared.
 */
static void slow_card_with_data(Card *card, uint8_t *data)
{
    card_start_drive(card, SDHC_BYTES, SLOW_DRIVE);
    spend_budget_with(card, data);
    qtest_memset(card->qts, BUF_ADDR, 0, 8 * BLOCK);
}

/*
 * ... and takes only the response of an erase: its busy phase still ends with
 * transfer complete
 */
static void test_async_reset_erase(void)
{
    g_autofree uint8_t *data = pattern(8 * BLOCK, 23);
    Card card;

    slow_card_with_data(&card, data);
    erase_start(&card, 8, 15);
    qtest_writeb(card.qts, SDHCI_BASE + R_SWRST, RESET_CMD);
    g_assert_cmphex(present_state(&card) &
                    (PRNSTS_CMD_INHIBIT | PRNSTS_DATA_INHIBIT), ==, 0);
    wait_slow(&card, INT_TRSCMP);
    g_assert_cmphex(interrupts(&card) & (INT_CMDCMP | INT_ERR), ==, 0);
    assert_usable(&card);
    card_stop(&card);
}

/* The same CMD23 transfers leave the same card status on both data paths */
static uint32_t status_after_cmd23(const char *drive)
{
    static const uint32_t sizes[] = { 4 * BLOCK };
    g_autofree uint8_t *data = pattern(4 * BLOCK, 24);
    g_autofree uint8_t *zero = g_malloc0(2 * BLOCK);
    uint32_t status;
    Card card;

    card_start_drive(&card, SDHC_BYTES, drive);
    card.manual_stop = true;
    command(&card, 23, 2, RSP_48);
    adma_transfer(&card, 100, sizes, 1, data, false);
    status = card_status(&card);
    assert_file(&card, 100 * BLOCK, data, 2 * BLOCK);
    assert_file(&card, 102 * BLOCK, zero, 2 * BLOCK);
    card_stop(&card);
    return status;
}

static void test_cmd23_paths(void)
{
    /* Tracing the bus makes the card take every byte singly */
    g_assert_cmphex(status_after_cmd23("format=raw,file=%s"), ==,
                    status_after_cmd23("format=raw,file=%s -D /dev/null"
                                       " -trace sdbus_write"));
}

/* One block at @block with CMD17 or CMD24; @mode selects SDMA or PIO */
static void single_start(Card *card, int cmd, uint64_t block, uint16_t mode)
{
    qtest_writew(card->qts, SDHCI_BASE + R_NORINTSTS, 0xffff);
    qtest_writew(card->qts, SDHCI_BASE + R_ERRINTSTS, 0xffff);
    qtest_writeb(card->qts, SDHCI_BASE + R_HOSTCTL1, HOSTCTL_SDMA);
    qtest_writel(card->qts, SDHCI_BASE + R_SDMA, BUF_ADDR);
    qtest_writew(card->qts, SDHCI_BASE + R_BLKSIZE,
                 BLOCK | SDMA_BOUNDARY_512K);
    qtest_writew(card->qts, SDHCI_BASE + R_BLKCNT, 1);
    qtest_writel(card->qts, SDHCI_BASE + R_ARG, card_arg(card, block));
    qtest_writel(card->qts, SDHCI_BASE + R_TRNMOD,
                 mode | TRN_BLKCNT |
                 (((cmd << 8) | RSP_48 | CMD_DATA) << 16));
}

static void spend_budget(Card *card)
{
    g_autofree uint8_t *data = pattern(8 * BLOCK, 37);

    spend_budget_with(card, data);
}

static void assert_lines_free(Card *card)
{
    g_assert_cmphex(present_state(card) &
                    (PRNSTS_CMD_INHIBIT | PRNSTS_DATA_INHIBIT |
                     PRNSTS_DAT_ACTIVE), ==, 0);
}

static void assert_guest_block(Card *card, const uint8_t *want)
{
    uint8_t got[BLOCK];

    qtest_memread(card->qts, BUF_ADDR, got, BLOCK);
    g_assert(memcmp(got, want, BLOCK) == 0);
}

/* A DAT line reset drops the data of a CMD17 that is still in flight */
static void test_async_reset_data_read(void)
{
    g_autofree uint8_t *data = pattern(8 * BLOCK, 31);
    g_autofree uint8_t *zero = g_malloc0(BLOCK);
    Card card;

    slow_card_with_data(&card, data);
    single_start(&card, 17, 8, TRN_DMA | TRN_READ);
    qtest_writeb(card.qts, SDHCI_BASE + R_SWRST, RESET_DATA);
    assert_lines_free(&card);
    qtest_clock_step(card.qts, 10LL * SLOW_STEP_NS);
    g_assert_cmphex(interrupts(&card) & (INT_TRSCMP | INT_DMA), ==, 0);
    assert_guest_block(&card, zero);
    command(&card, 12, 0, RSP_48_BUSY); /* the card still offers its block */
    assert_usable(&card);
    card_stop(&card);
}

static void test_async_reset_data_erase(void)
{
    g_autofree uint8_t *data = pattern(8 * BLOCK, 32);
    Card card;

    slow_card_with_data(&card, data);
    erase_start(&card, 8, 15);
    qtest_writeb(card.qts, SDHCI_BASE + R_SWRST, RESET_DATA);
    assert_lines_free(&card);
    qtest_clock_step(card.qts, 10LL * SLOW_STEP_NS);
    g_assert_cmphex(interrupts(&card) & INT_TRSCMP, ==, 0);
    assert_usable(&card);
    card_stop(&card);
}

/* A CMD line reset drops the response, not the data that CMD17 asked for */
static void test_async_reset_cmd_read(void)
{
    g_autofree uint8_t *data = pattern(8 * BLOCK, 33);
    Card card;

    slow_card_with_data(&card, data);
    single_start(&card, 17, 8, TRN_DMA | TRN_READ);
    qtest_writeb(card.qts, SDHCI_BASE + R_SWRST, RESET_CMD);
    g_assert_cmphex(present_state(&card) &
                    (PRNSTS_CMD_INHIBIT | PRNSTS_DATA_INHIBIT), ==,
                    PRNSTS_DATA_INHIBIT);
    wait_slow(&card, INT_TRSCMP);
    g_assert_cmphex(interrupts(&card) & INT_CMDCMP, ==, 0);
    assert_lines_free(&card);
    assert_guest_block(&card, data);
    card_stop(&card);
}

/* CMD12 aborting a command in flight frees the CMD line too */
static void test_async_stop_erase(void)
{
    g_autofree uint8_t *data = pattern(8 * BLOCK, 34);
    Card card;

    slow_card_with_data(&card, data);
    erase_start(&card, 8, 15);
    command(&card, 12, 0, RSP_48_BUSY);
    assert_lines_free(&card);
    assert_usable(&card);
    card_stop(&card);
}

static void add_line_reset_tests(void)
{
    qtest_add_func("/bcm2712-sdhci/async/reset-data-read",
                   test_async_reset_data_read);
    qtest_add_func("/bcm2712-sdhci/async/reset-data-erase",
                   test_async_reset_data_erase);
    qtest_add_func("/bcm2712-sdhci/async/reset-cmd-read",
                   test_async_reset_cmd_read);
    qtest_add_func("/bcm2712-sdhci/async/stop-erase", test_async_stop_erase);
}

/* The host fails every access to sector 160 */
#define BAD_SECTOR      160
#define FAILING_DRIVE(event) \
    "driver=raw,file.driver=blkdebug,file.image.filename=%s," \
    "file.inject-error.0.event=" event "," \
    "file.inject-error.0.sector=160"
#define R_BDATA         0x20
#define PRNSTS_SPACE    (1u << 10)
#define PRNSTS_DATA     (1u << 11)
#define INT_WBUFRDY     0x10
#define INT_RBUFRDY     0x20

/* The request failed: an error, no data, no completion, lines free */
static void assert_card_error(Card *card)
{
    g_assert_cmphex(qtest_readw(card->qts, SDHCI_BASE + R_ERRINTSTS), ==,
                    ERR_DATA_CRC);
    g_assert_cmphex(interrupts(card) & (INT_ERR | INT_TRSCMP), ==, INT_ERR);
    g_assert_cmphex(present_state(card) &
                    (PRNSTS_BUSY | PRNSTS_SPACE | PRNSTS_DATA), ==, 0);
}

static void fill_data_port(Card *card)
{
    for (int i = 0; i < BLOCK / 4; i++) {
        qtest_writel(card->qts, SDHCI_BASE + R_BDATA, i);
    }
}

static void test_pio_write_error(void)
{
    Card card;

    card_start_drive(&card, SDHC_BYTES, FAILING_DRIVE("write_aio"));
    single_start(&card, 24, BAD_SECTOR, 0);
    fill_data_port(&card);
    assert_card_error(&card);
    command(&card, 12, 0, RSP_48_BUSY);
    assert_usable(&card);
    card_stop(&card);
}

/* CMD17 reads the card as a command, CMD18 while the data port is drained */
static void test_pio_read_error(const void *opaque)
{
    const int cmd = (uintptr_t)opaque;
    Card card;

    card_start_drive(&card, SDHC_BYTES, FAILING_DRIVE("read_aio"));
    single_start(&card, cmd, BAD_SECTOR, TRN_READ);
    g_assert_cmphex(interrupts(&card) & INT_RBUFRDY, ==, 0);
    assert_card_error(&card);
    command(&card, 12, 0, RSP_48_BUSY);
    assert_usable(&card);
    card_stop(&card);
}

/* A failed read that had no data phase to report it */
static void test_error_without_data(void)
{
    Card card;

    card_start_drive(&card, SDHC_BYTES, FAILING_DRIVE("read_aio"));
    command(&card, 17, BAD_SECTOR, RSP_48);
    command(&card, 12, 0, RSP_48_BUSY);
    assert_usable(&card);
    card_stop(&card);
}

/* The host fails a request that is then aborted by @opaque's reset */
static void test_aborted_error(const void *opaque)
{
    const uint8_t which = (uintptr_t)opaque;
    g_autofree uint8_t *data = pattern(8 * BLOCK, 35);
    Card card;

    card_start_drive(&card, SDHC_BYTES,
                     FAILING_DRIVE("write_aio") ",throttling.iops-total=1");
    spend_budget_with(&card, data);
    single_start(&card, 24, BAD_SECTOR, TRN_DMA);
    qtest_writeb(card.qts, SDHCI_BASE + R_SWRST, which);
    if (which == RESET_ALL) {
        card_init(&card);
    } else {
        command(&card, 12, 0, RSP_48_BUSY);
    }
    assert_usable(&card);
    card_stop(&card);
}

/* A CMD line reset does not lose the failure of an erase */
static void test_reset_cmd_erase_error(void)
{
    g_autofree uint8_t *data = pattern(8 * BLOCK, 38);
    Card card;

    card_start_drive(&card, SDHC_BYTES,
                     FAILING_DRIVE("write_aio") ",throttling.iops-total=1");
    spend_budget_with(&card, data);
    erase_start(&card, BAD_SECTOR, BAD_SECTOR + 7);
    qtest_writeb(card.qts, SDHCI_BASE + R_SWRST, RESET_CMD);
    wait_slow(&card, INT_ERR);
    assert_card_error(&card);
    assert_usable(&card);
    card_stop(&card);
}

static void add_io_error_tests(void)
{
    qtest_add_func("/bcm2712-sdhci/io-error/reset-cmd-erase",
                   test_reset_cmd_erase_error);
    qtest_add_func("/bcm2712-sdhci/io-error/pio-write", test_pio_write_error);
    qtest_add_data_func("/bcm2712-sdhci/io-error/pio-read-single",
                        (void *)(uintptr_t)17, test_pio_read_error);
    qtest_add_data_func("/bcm2712-sdhci/io-error/pio-read-multi",
                        (void *)(uintptr_t)18, test_pio_read_error);
    qtest_add_func("/bcm2712-sdhci/io-error/no-data",
                   test_error_without_data);
    qtest_add_data_func("/bcm2712-sdhci/io-error/aborted",
                        (void *)(uintptr_t)RESET_DATA, test_aborted_error);
}

#define PRNSTS_WRITING  (1u << 8)
#define PRNSTS_READING  (1u << 9)

/* The lines of a single block SDMA transfer while the host still works */
static void test_single_sdma_lines(const void *opaque)
{
    const bool read = (uintptr_t)opaque;
    const uint32_t lines = PRNSTS_DATA_INHIBIT | PRNSTS_DAT_ACTIVE |
                           (read ? PRNSTS_READING : PRNSTS_WRITING);
    g_autofree uint8_t *data = pattern(8 * BLOCK, 36);
    Card card;

    slow_card_with_data(&card, data);
    single_start(&card, read ? 17 : 24, 8, TRN_DMA | (read ? TRN_READ : 0));
    g_assert_cmphex(present_state(&card) & PRNSTS_BUSY, ==, lines);
    g_assert_cmphex(interrupts(&card) & INT_TRSCMP, ==, 0);
    wait_slow(&card, INT_TRSCMP);
    assert_lines_free(&card);
    card_stop(&card);
}

static void add_single_sdma_tests(void)
{
    qtest_add_data_func("/bcm2712-sdhci/async/single-read-lines",
                        (void *)1, test_single_sdma_lines);
    qtest_add_data_func("/bcm2712-sdhci/async/single-write-lines",
                        (void *)0, test_single_sdma_lines);
}

#define R_BLKGAP        0x2a
#define BLKGAP_STOP     0x01
#define BLKGAP_CONTINUE 0x02
/* A block gap CONTINUE must not move data beside a transfer in flight */
static void test_async_blkgap_continue(void)
{
    g_autofree uint8_t *data = NULL;
    Card card;

    card_start_drive(&card, SDHC_BYTES, SLOW_DRIVE);
    spend_budget(&card);
    data = start_pending_write(&card);
    assert_pending(&card);
    qtest_writeb(card.qts, SDHCI_BASE + R_BLKGAP, BLKGAP_STOP);
    qtest_writeb(card.qts, SDHCI_BASE + R_BLKGAP, BLKGAP_CONTINUE);
    g_assert_cmpuint(qtest_readw(card.qts, SDHCI_BASE + R_BLKCNT), ==,
                     PENDING_BLOCKS);
    assert_pending(&card);
    wait_slow(&card, INT_TRSCMP);
    assert_file(&card, PENDING_FIRST * BLOCK, data, PENDING_BLOCKS * BLOCK);
    assert_usable(&card); /* the stop request is not left over */
    card_stop(&card);
}

static void add_fence_tests(void)
{
    qtest_add_func("/bcm2712-sdhci/async/blkgap-continue",
                   test_async_blkgap_continue);
}

static void add_async_tests(void)
{
    qtest_add_func("/bcm2712-sdhci/async/pending", test_async_pending);
    qtest_add_data_func("/bcm2712-sdhci/async/reset-data",
                        (void *)(uintptr_t)RESET_DATA, test_async_reset);
    qtest_add_data_func("/bcm2712-sdhci/async/reset-all",
                        (void *)(uintptr_t)RESET_ALL, test_async_reset);
    qtest_add_func("/bcm2712-sdhci/async/system-reset",
                   test_async_system_reset);
    qtest_add_func("/bcm2712-sdhci/async/command", test_async_command);
    qtest_add_func("/bcm2712-sdhci/async/io-error", test_async_io_error);
    qtest_add_func("/bcm2712-sdhci/async/stop-migrate",
                   test_async_stop_and_migrate);
    qtest_add_func("/bcm2712-sdhci/async/eject", test_async_eject);
    qtest_add_func("/bcm2712-sdhci/async/eject-read", test_async_eject_read);
    qtest_add_func("/bcm2712-sdhci/async/quit", test_async_quit);
    qtest_add_func("/bcm2712-sdhci/async/descriptor-loop",
                   test_async_descriptor_loop);
    qtest_add_func("/bcm2712-sdhci/async/erase", test_async_erase);
    qtest_add_func("/bcm2712-sdhci/async/erase-order", test_async_erase_order);
    qtest_add_func("/bcm2712-sdhci/async/reset-cmd", test_async_reset_cmd);
    qtest_add_func("/bcm2712-sdhci/async/reset-erase", test_async_reset_erase);
    qtest_add_func("/bcm2712-sdhci/sdhc/cmd23-paths", test_cmd23_paths);
}

int main(int argc, char **argv)
{
    static const uint64_t sdsc = SDSC_BYTES, sdhc = SDHC_BYTES;

    g_test_init(&argc, &argv, NULL);
    qtest_add_data_func("/bcm2712-sdhci/sdhc/adma-split", &sdhc,
                        test_adma_split);
    qtest_add_data_func("/bcm2712-sdhci/sdsc/adma-split", &sdsc,
                        test_adma_split);
    qtest_add_data_func("/bcm2712-sdhci/sdhc/sdma", &sdhc, test_sdma);
    qtest_add_data_func("/bcm2712-sdhci/sdhc/past-end", &sdhc, test_past_end);
    qtest_add_data_func("/bcm2712-sdhci/sdsc/past-end", &sdsc, test_past_end);
    qtest_add_data_func("/bcm2712-sdhci/sdhc/block-count", &sdhc,
                        test_block_count);
    qtest_add_data_func("/bcm2712-sdhci/sdhc/erase", &sdhc, test_erase);
    qtest_add_data_func("/bcm2712-sdhci/sdsc/erase", &sdsc, test_erase);
    add_dma_error_tests();
    add_async_tests();
    add_line_reset_tests();
    add_io_error_tests();
    add_single_sdma_tests();
    add_fence_tests();
    return g_test_run();
}
