/*
 * QTest: data transfers of the raspi5b SD slot (mmc@fff000)
 *
 * The expectations are independent of how the controller and the card move the
 * data, so the bulk paths must give what the byte-at-a-time paths gave.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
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

static uint32_t command(Card *card, int cmd, uint32_t arg, int flags)
{
    qtest_writel(card->qts, SDHCI_BASE + R_ARG, arg);
    qtest_writew(card->qts, SDHCI_BASE + R_CMD, (cmd << 8) | flags);
    return qtest_readl(card->qts, SDHCI_BASE + R_RSP);
}

static void card_start(Card *card, uint64_t bytes)
{
    g_autoptr(GError) error = NULL;
    int fd = g_file_open_tmp("bcm2712-sd-XXXXXX", &card->path, &error);
    uint32_t ocr = 0;

    g_assert_no_error(error);
    g_assert_cmpint(ftruncate(fd, bytes), ==, 0);
    close(fd);
    card->bytes = bytes;
    card->manual_stop = false;
    card->qts = qtest_initf("-machine raspi5b "
                            "-drive if=sd,format=raw,file=%s", card->path);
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

/*
 * Wait for the end of the transfer.  A long ADMA table continues on a timer,
 * so the virtual clock has to move.
 */
static void wait_complete(Card *card)
{
    uint16_t status = 0;

    for (int i = 0; i < 1000 && !(status & INT_TRSCMP); i++) {
        qtest_clock_step(card->qts, STEP_NS);
        status = qtest_readw(card->qts, SDHCI_BASE + R_NORINTSTS);
    }
    g_assert(status & INT_TRSCMP);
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
    g_assert_cmphex(qtest_readw(card->qts, SDHCI_BASE + R_NORINTSTS) &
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
    command(&card, 38, 0, RSP_48_BUSY);
    qtest_clock_step(card.qts, STEP_NS);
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
    return g_test_run();
}
