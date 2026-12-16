#include <string.h>
#include "riscv.h"
#include "printf/printf.h"
#include "pci.h"
#include "aplic.h"
#include "imsic.h"
#include "nvme.h"

/*
 * Pre-CLI NVMe self-test.
 *
 * Exercises the driver through its public API before the CLI is started:
 *  1. controller/namespace identity sanity
 *  2. single-block write/read-back
 *  3. multi-block write/read-back (spans > 1 page -> PRP2 path)
 *  4. PRP programming checks (PRP1 == buffer, PRP2 == PRP list page,
 *     list entries == successive 4 KiB pages, alignment)
 *  5. queue wrap-around (more commands than queue depth)
 *  6. flush
 *  7. negative argument checks (null buffer, unaligned buffer, nlb == 0,
 *     out-of-range LBA)
 *
 * Every check prints a line and the overall result is "passed"/"failed".
 */

static u8 gs_test_buf[16 * 1024] __attribute__((aligned(4096)));
static u8 gs_test_buf2[16 * 1024] __attribute__((aligned(4096)));

static int st_fail(const char *what)
{
    printf("nvme-selftest: FAILED: %s\n", what);
    return -1;
}

static void fill_pattern(u8 *buf, u32 len, u8 seed)
{
    for (u32 i = 0; i < len; ++i) {
        buf[i] = (u8)(seed + (u8)(i * 7u) + (u8)(i >> 8));
    }
}

static int verify_pattern(const u8 *buf, u32 len, u8 seed)
{
    for (u32 i = 0; i < len; ++i) {
        u8 want = (u8)(seed + (u8)(i * 7u) + (u8)(i >> 8));
        if (buf[i] != want) {
            printf("nvme-selftest: mismatch at byte %u: got 0x%02x want 0x%02x\n",
                   i, buf[i], want);
            return -1;
        }
    }
    return 0;
}

/* 1. identity sanity */
static int test_identity(void)
{
    if (g_nvme.lba_size == 0 || g_nvme.lba_size > 4096 ||
        (g_nvme.lba_size & (g_nvme.lba_size - 1)) != 0) {
        return st_fail("bad LBA size");
    }
    if (g_nvme.nsze < 64) {
        return st_fail("namespace too small for tests");
    }
    if (g_nvme.vs == 0 || g_nvme.mn[0] == 0) {
        return st_fail("identify data missing");
    }
    printf("nvme-selftest: identity ok (%04x:%04x, %llu LBAs x %u B)\n",
           g_nvme.vid, g_nvme.ssvid, (u64)g_nvme.nsze, g_nvme.lba_size);
    return 0;
}

/* 2. single-block write/read-back */
static int test_rw_single(void)
{
    const u32 lba = 0;
    const u32 lba_size = g_nvme.lba_size;
    fill_pattern(gs_test_buf, lba_size, 0x11);
    memset(gs_test_buf2, 0, lba_size);

    int rc = nvme_write(1, lba, 1, gs_test_buf);
    if (rc) {
        printf("nvme-selftest: write failed rc=%d status=0x%04x\n",
               rc, g_nvme.last_status);
        return st_fail("single-block write");
    }
    rc = nvme_read(1, lba, 1, gs_test_buf2);
    if (rc) {
        printf("nvme-selftest: read failed rc=%d status=0x%04x\n",
               rc, g_nvme.last_status);
        return st_fail("single-block read");
    }
    if (verify_pattern(gs_test_buf2, lba_size, 0x11)) {
        return st_fail("single-block data mismatch");
    }
    printf("nvme-selftest: single-block rw ok (lba %u, %u bytes)\n",
           lba, lba_size);
    return 0;
}

/* PRP checks on the most recent command's nvme_fill_prp() record. */
static int check_prp(u32 addr_page_aligned_expected, u32 len)
{
    u32 pages = (len + 4095u) / 4096u;
    if (g_nvme.prp_last_prp1 != (u64)addr_page_aligned_expected) {
        printf("nvme-selftest: prp1 0x%08x != expected 0x%08x\n",
               (u32)g_nvme.prp_last_prp1, addr_page_aligned_expected);
        return st_fail("prp1 mismatch");
    }
    if (g_nvme.prp_last_len != len) {
        return st_fail("prp length record mismatch");
    }
    if (pages <= 1) {
        if (g_nvme.prp_last_prp2 != 0) {
            return st_fail("prp2 set for single-page transfer");
        }
        return 0;
    }
    if (pages == 2) {
        /* two-page transfer: PRP2 is the second page itself, not a list */
        u64 want = g_nvme.prp_last_prp1 + 4096u;
        if (g_nvme.prp_last_prp2 != want) {
            printf("nvme-selftest: prp2 0x%08x != expected second page 0x%08x\n",
                   (u32)g_nvme.prp_last_prp2, (u32)want);
            return st_fail("prp2 for two-page transfer");
        }
        return 0;
    }
    if (g_nvme.prp_last_prp2 == 0) {
        return st_fail("prp2 not set for multi-page transfer");
    }
    if ((g_nvme.prp_last_prp2 & 0xfff) != 0) {
        return st_fail("prp2 list not page aligned");
    }
    /* PRP list entries must walk consecutive 4 KiB pages starting at prp1+4K */
    for (u32 i = 0; i < pages - 1 && i < 8; ++i) {
        u64 want = g_nvme.prp_last_prp1 + (u64)(i + 1u) * 4096u;
        if (g_nvme.prp_last_list[i] != want) {
            printf("nvme-selftest: prp[%u] 0x%08x != expected 0x%08x\n",
                   i, (u32)g_nvme.prp_last_list[i], (u32)want);
            return st_fail("prp list entry mismatch");
        }
    }
    return 0;
}

/* 3+4. multi-block write/read-back plus PRP usage verification */
static int test_rw_multi_and_prp(void)
{
    const u32 lba_size = g_nvme.lba_size;

    /* 2-page transfer: PRP2 points directly at the second page */
    {
        const u32 nlb = (8 * 1024) / lba_size;
        const u32 lba = 8;
        const u32 len = nlb * lba_size;
        fill_pattern(gs_test_buf, len, 0x5a);
        memset(gs_test_buf2, 0, len);

        int rc = nvme_write(1, lba, nlb, gs_test_buf);
        if (rc) {
            printf("nvme-selftest: multi write failed rc=%d status=0x%04x\n",
                   rc, g_nvme.last_status);
            return st_fail("multi-block write");
        }
        if (check_prp((u32)gs_test_buf, len)) {
            return -1;
        }
        if (g_nvme.prp_last_pages != (len + 4095u) / 4096u) {
            return st_fail("prp page count");
        }
        rc = nvme_read(1, lba, nlb, gs_test_buf2);
        if (rc) {
            printf("nvme-selftest: multi read failed rc=%d status=0x%04x\n",
                   rc, g_nvme.last_status);
            return st_fail("multi-block read");
        }
        if (check_prp((u32)gs_test_buf2, len)) {
            return -1;
        }
        if (verify_pattern(gs_test_buf2, len, 0x5a)) {
            return st_fail("multi-block data mismatch");
        }
        printf("nvme-selftest: 2-page rw ok (%u LBAs = %u bytes, prp2 0x%08x)\n",
               nlb, len, (u32)g_nvme.prp_last_prp2);
    }

    /* 4-page transfer: PRP2 is a PRP list page */
    {
        const u32 nlb = (16 * 1024) / lba_size;
        const u32 lba = 32;
        const u32 len = nlb * lba_size;
        fill_pattern(gs_test_buf, len, 0x3c);
        memset(gs_test_buf2, 0, len);

        int rc = nvme_write(1, lba, nlb, gs_test_buf);
        if (rc) {
            printf("nvme-selftest: 4-page write failed rc=%d status=0x%04x\n",
                   rc, g_nvme.last_status);
            return st_fail("4-page write");
        }
        if (check_prp((u32)gs_test_buf, len)) {
            return -1;
        }
        rc = nvme_read(1, lba, nlb, gs_test_buf2);
        if (rc) {
            printf("nvme-selftest: 4-page read failed rc=%d status=0x%04x\n",
                   rc, g_nvme.last_status);
            return st_fail("4-page read");
        }
        if (check_prp((u32)gs_test_buf2, len)) {
            return -1;
        }
        if (verify_pattern(gs_test_buf2, len, 0x3c)) {
            return st_fail("4-page data mismatch");
        }
        printf("nvme-selftest: 4-page rw ok (%u LBAs = %u bytes, prp2 list 0x%08x)\n",
               nlb, len, (u32)g_nvme.prp_last_prp2);
    }

    /* single-page transfer must leave prp2 clear */
    fill_pattern(gs_test_buf, lba_size, 0x77);
    memset(gs_test_buf2, 0, lba_size);
    if (nvme_write(1, 8, 1, gs_test_buf) ||
        check_prp((u32)gs_test_buf, lba_size)) {
        return st_fail("single-page prp check (write)");
    }
    if (nvme_read(1, 8, 1, gs_test_buf2) ||
        check_prp((u32)gs_test_buf2, lba_size)) {
        return st_fail("single-page prp check (read)");
    }
    if (verify_pattern(gs_test_buf2, lba_size, 0x77)) {
        return st_fail("single-page prp data mismatch");
    }
    printf("nvme-selftest: prp usage ok (1 page -> prp2 clear, 2 pages -> prp2=page2, >2 pages -> prp list)\n");
    return 0;
}

/* 5. queue wrap-around: more commands than NVME_IO_QUEUE_DEPTH */
static int test_queue_wrap(void)
{
    const u32 lba_size = g_nvme.lba_size;
    const int total = NVME_IO_QUEUE_DEPTH * 3 + 1;

    for (int i = 0; i < total; ++i) {
        u8 seed = (u8)(0x20 + i);
        fill_pattern(gs_test_buf, lba_size, seed);
        memset(gs_test_buf2, 0, lba_size);
        if (nvme_write(1, (u64)(i % 4), 1, gs_test_buf) ||
            nvme_read(1, (u64)(i % 4), 1, gs_test_buf2)) {
            printf("nvme-selftest: wrap iteration %d failed status=0x%04x\n",
                   i, g_nvme.last_status);
            return st_fail("queue wrap-around");
        }
        if (verify_pattern(gs_test_buf2, lba_size, seed)) {
            return st_fail("queue wrap-around data mismatch");
        }
    }
    printf("nvme-selftest: queue wrap ok (%d commands > depth %d)\n",
           total * 2, NVME_IO_QUEUE_DEPTH);
    return 0;
}

/* 6. flush */
static int test_flush(void)
{
    int rc = nvme_flush(1);
    if (rc) {
        printf("nvme-selftest: flush failed rc=%d status=0x%04x\n",
               rc, g_nvme.last_status);
        return st_fail("flush");
    }
    printf("nvme-selftest: flush ok\n");
    return 0;
}

/*
 * 6b. MSI-X interrupt checks.
 *
 * Admin queue and I/O queue use distinct MSI-X vectors (vector 0 and
 * vector 1), which must map to distinct IMSIC interrupt numbers. Verifies
 * the configuration (capability enabled/unmasked, both table entries
 * pointing at the IMSIC with different msg_data values) and real assertion:
 * an admin completion (Identify) must bump only admin_irq_count, and an I/O
 * completion (Flush) must bump only io_irq_count.
 */
static int test_msix(void)
{
    if (!g_nvme.use_msix) {
        return st_fail("msi-x not enabled on controller");
    }
    if (g_nvme.msix.irq_base == 0 || g_nvme.msix.irq_used < 2) {
        return st_fail("msi-x did not allocate two vectors");
    }
    u16 ctrl = pci_config_read16(g_nvme.msix_pos + 2);
    if (!(ctrl & MSIX_ENABLE_BIT)) {
        return st_fail("msi-x capability enable bit clear");
    }
    if (ctrl & MSIX_MASK_BIT) {
        return st_fail("msi-x function mask bit set");
    }
    if (g_nvme.admin_irq_no == g_nvme.io_irq_no) {
        return st_fail("admin and io share the same irq number");
    }
    if (g_nvme.admin_irq_no < APLIC_MSIX0_IRQ || g_nvme.admin_irq_no >= 256 ||
        g_nvme.io_irq_no < APLIC_MSIX0_IRQ || g_nvme.io_irq_no >= 256) {
        return st_fail("msi-x irq number out of range");
    }

    /* both table entries: address = IMSIC MMIO page of hart 0, data = irq */
    volatile struct pci_msix_tbl *tbl =
        (volatile struct pci_msix_tbl *)g_nvme.msix.tbl_addr;
    u32 imsic_addr = imsic_get_addr(APLIC_MACHINE, 0);
    for (int v = 0; v < 2; ++v) {
        if (tbl[v].addr_l != imsic_addr || tbl[v].addr_h != 0) {
            printf("nvme-selftest: msix vec%d addr 0x%08x:0x%08x != imsic 0x%08x\n",
                   v, tbl[v].addr_h, tbl[v].addr_l, imsic_addr);
            return st_fail("msi-x table address not pointing at IMSIC");
        }
        if (tbl[v].ctrl & 1u) {
            printf("nvme-selftest: msix vec%d is masked\n", v);
            return st_fail("msi-x vector masked");
        }
    }
    if (tbl[0].msg_data != g_nvme.admin_irq_no ||
        tbl[1].msg_data != g_nvme.io_irq_no) {
        printf("nvme-selftest: msix vec msg_data %u/%u != admin %u/io %u\n",
               tbl[0].msg_data, tbl[1].msg_data,
               g_nvme.admin_irq_no, g_nvme.io_irq_no);
        return st_fail("msi-x table msg_data mismatch");
    }
    printf("nvme-selftest: msix config ok (pos 0x%x admin irq %u, io irq %u, table 0x%08x -> imsic 0x%08x)\n",
           g_nvme.msix_pos, g_nvme.admin_irq_no, g_nvme.io_irq_no,
           g_nvme.msix.tbl_addr, imsic_addr);

    /* admin queue completion must raise vector 0 / admin irq only */
    u32 admin_before = g_nvme.admin_irq_count;
    u32 io_before = g_nvme.io_irq_count;
    if (nvme_identify_ctrl((struct nvme_id_ctrl *)gs_test_buf)) {
        return st_fail("admin command for msix check failed");
    }
    if (g_nvme.admin_irq_count <= admin_before) {
        return st_fail("no interrupt on admin queue completion");
    }
    if (g_nvme.io_irq_count != io_before) {
        return st_fail("admin completion hit the io vector");
    }
    printf("nvme-selftest: adminq irq ok (irq %u, admin count %u -> %u)\n",
           g_nvme.admin_irq_no, admin_before, g_nvme.admin_irq_count);

    /* I/O queue completion must raise vector 1 / io irq only */
    admin_before = g_nvme.admin_irq_count;
    io_before = g_nvme.io_irq_count;
    if (nvme_flush(1)) {
        return st_fail("io command for msix check failed");
    }
    if (g_nvme.io_irq_count <= io_before) {
        return st_fail("no interrupt on io queue completion");
    }
    if (g_nvme.admin_irq_count != admin_before) {
        return st_fail("io completion hit the admin vector");
    }
    printf("nvme-selftest: ioq irq ok (irq %u, io count %u -> %u)\n",
           g_nvme.io_irq_no, io_before, g_nvme.io_irq_count);
    return 0;
}

/* 7. negative argument checks */
static int test_negative(void)
{
    u8 unaligned[1024];
    u8 *p = unaligned + 1;

    if (nvme_read(1, 0, 1, NULL) == 0 ||
        nvme_write(1, 0, 1, NULL) == 0) {
        return st_fail("null buffer accepted");
    }
    if (nvme_read(1, 0, 1, p) == 0 || ((u32)p & 0xfff) == 0) {
        return st_fail("unaligned buffer accepted");
    }
    if (nvme_read(1, 0, 0, gs_test_buf) == 0 ||
        nvme_write(1, 0, 0, gs_test_buf) == 0) {
        return st_fail("zero-length transfer accepted");
    }
    if (nvme_read(1, g_nvme.nsze, 1, gs_test_buf) == 0 ||
        nvme_write(1, g_nvme.nsze, 1, gs_test_buf) == 0) {
        return st_fail("out-of-range LBA accepted");
    }
    printf("nvme-selftest: negative checks ok\n");
    return 0;
}

int nvme_selftest(void)
{
    printf("nvme-selftest: starting\n");

    if (!g_nvme.io_ready) {
        printf("nvme-selftest: controller not ready, skipping\n");
        return -1;
    }
    if (test_identity()) {
        return -1;
    }
    if (test_rw_single()) {
        return -1;
    }
    if (test_rw_multi_and_prp()) {
        return -1;
    }
    if (test_queue_wrap()) {
        return -1;
    }
    if (test_flush()) {
        return -1;
    }
    if (test_msix()) {
        return -1;
    }
    if (test_negative()) {
        return -1;
    }
    printf("nvme-selftest: all tests passed\n");
    return 0;
}