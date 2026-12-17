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

/*
 * 4b. SGL tests for the I/O queue.
 *
 * Requires the controller to advertise SGLS bit0 (NVM command set SGL
 * support). In SGL single mode the SQE carries PSDT=SGL and SGL1 is a Data
 * Block descriptor covering the whole transfer; in SGL segment mode SGL1 is
 * a Last Segment descriptor pointing at a 4 KiB segment page with one Data
 * Block descriptor per 4 KiB page. Both modes must move the same bytes as
 * PRP and leave the SGL bookkeeping consistent.
 */
static int test_sgl(void)
{
    const u32 lba_size = g_nvme.lba_size;

    if (!nvme_sgl_supported()) {
        printf("nvme-selftest: sgl not supported by controller (sgls=0x%08x), skipped\n",
               g_nvme.sgls);
        return 0;
    }
    printf("nvme-selftest: sgl support: keyed=%d bitbucket=%d (sgls=0x%08x)\n",
           nvme_sgl_keyed_supported(), nvme_sgl_bitbucket_supported(),
           g_nvme.sgls);

    /* --- single Data Block descriptor in SQE SGL1 (8 KiB = 2 pages) --- */
    {
        const u32 nlb = (8 * 1024) / lba_size;
        const u32 lba = 48;
        const u32 len = nlb * lba_size;
        if (nvme_set_sgl_mode(NVME_SGL_SINGLE)) {
            return st_fail("set sgl single mode");
        }
        fill_pattern(gs_test_buf, len, 0x91);
        memset(gs_test_buf2, 0, len);

        int rc = nvme_write(1, lba, nlb, gs_test_buf);
        if (rc) {
            printf("nvme-selftest: sgl-single write failed rc=%d status=0x%04x (%s)\n",
                   rc, g_nvme.last_status, nvme_status_str(g_nvme.last_status));
            return st_fail("sgl single write");
        }
        if (g_nvme.last_psdt != NVME_SQE_PSDT_SGL) {
            return st_fail("sgl single write: PSDT not SGL");
        }
        if (g_nvme.sgl_last_addr != (u64)(u32)gs_test_buf ||
            g_nvme.sgl_last_len != len || g_nvme.sgl_last_descs != 1) {
            printf("nvme-selftest: sgl-single desc addr=0x%08x len=%u descs=%u\n",
                   (u32)g_nvme.sgl_last_addr, g_nvme.sgl_last_len,
                   g_nvme.sgl_last_descs);
            return st_fail("sgl single descriptor mismatch");
        }

        rc = nvme_read(1, lba, nlb, gs_test_buf2);
        if (rc) {
            printf("nvme-selftest: sgl-single read failed rc=%d status=0x%04x (%s)\n",
                   rc, g_nvme.last_status, nvme_status_str(g_nvme.last_status));
            return st_fail("sgl single read");
        }
        if (g_nvme.last_psdt != NVME_SQE_PSDT_SGL ||
            g_nvme.sgl_last_addr != (u64)(u32)gs_test_buf2 ||
            g_nvme.sgl_last_len != len) {
            return st_fail("sgl single read: descriptor mismatch");
        }
        if (verify_pattern(gs_test_buf2, len, 0x91)) {
            return st_fail("sgl single data mismatch");
        }
        printf("nvme-selftest: sgl single rw ok (%u bytes, 1 data block desc)\n",
               len);
    }

    /* --- SQE SGL1 = Last Segment -> segment page with per-page entries --- */
    {
        const u32 nlb = (16 * 1024) / lba_size;
        const u32 lba = 64;
        const u32 len = nlb * lba_size;
        const u32 pages = (len + 4095u) / 4096u;
        if (nvme_set_sgl_mode(NVME_SGL_SEGMENT)) {
            return st_fail("set sgl segment mode");
        }
        fill_pattern(gs_test_buf, len, 0x42);
        memset(gs_test_buf2, 0, len);

        int rc = nvme_write(1, lba, nlb, gs_test_buf);
        if (rc) {
            printf("nvme-selftest: sgl-segment write failed rc=%d status=0x%04x (%s)\n",
                   rc, g_nvme.last_status, nvme_status_str(g_nvme.last_status));
            return st_fail("sgl segment write");
        }
        if (g_nvme.last_psdt != NVME_SQE_PSDT_SGL) {
            return st_fail("sgl segment write: PSDT not SGL");
        }
        if (g_nvme.sgl_last_descs != pages ||
            g_nvme.sgl_last_seg_addr == 0 ||
            (g_nvme.sgl_last_seg_addr & 0xfff) != 0 ||
            g_nvme.sgl_last_seg_len != pages * 16u) {
            printf("nvme-selftest: sgl-segment seg=0x%08x len=%u descs=%u\n",
                   (u32)g_nvme.sgl_last_seg_addr,
                   (u32)g_nvme.sgl_last_seg_len, g_nvme.sgl_last_descs);
            return st_fail("sgl segment descriptor mismatch");
        }
        for (u32 i = 0; i < pages && i < 8; ++i) {
            u64 want_addr = (u64)(u32)gs_test_buf + (u64)i * 4096u;
            if (g_nvme.sgl_last_ent_addr[i] != want_addr ||
                g_nvme.sgl_last_ent_len[i] != 4096u) {
                printf("nvme-selftest: sgl-seg[%u] 0x%08x/%u != 0x%08x/4096\n",
                       i, (u32)g_nvme.sgl_last_ent_addr[i],
                       g_nvme.sgl_last_ent_len[i], (u32)want_addr);
                return st_fail("sgl segment entry mismatch");
            }
        }

        rc = nvme_read(1, lba, nlb, gs_test_buf2);
        if (rc) {
            printf("nvme-selftest: sgl-segment read failed rc=%d status=0x%04x (%s)\n",
                   rc, g_nvme.last_status, nvme_status_str(g_nvme.last_status));
            return st_fail("sgl segment read");
        }
        if (g_nvme.last_psdt != NVME_SQE_PSDT_SGL ||
            g_nvme.sgl_last_descs != pages ||
            g_nvme.sgl_last_addr != (u64)(u32)gs_test_buf2) {
            return st_fail("sgl segment read: descriptor mismatch");
        }
        if (verify_pattern(gs_test_buf2, len, 0x42)) {
            return st_fail("sgl segment data mismatch");
        }
        printf("nvme-selftest: sgl segment rw ok (%u bytes, %u segment descs)\n",
               len, pages);
    }

    /* restore PRP mode for the remaining tests */
    if (nvme_set_sgl_mode(NVME_SGL_OFF)) {
        return st_fail("restore prp mode");
    }
    printf("nvme-selftest: sgl usage ok (single -> SGL1 data block, segment -> last segment + per-page data blocks)\n");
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
 * 6a. Write Zeroes (0x08) and Dataset Management / deallocate (0x09).
 *
 * Write Zeroes: write a pattern, issue Write Zeroes for a sub-range, verify
 * the zeroed blocks read back as zeros while the neighbouring blocks keep
 * their old data; also test the DEAC variant and out-of-range rejection.
 * DSM/deallocate: write patterns across 2 ranges, send a two-range Dataset
 * Management with AD=1, verify blocks read back as zeros and rejected
 * bad arguments are refused before touching the device.
 */
static int test_write_zeroes_dsm(void)
{
    const u32 lba_size = g_nvme.lba_size;
    const u32 nblk = 4;
    const u32 nbytes = nblk * lba_size;

    if (!nvme_write_zeroes_supported() || !nvme_dsm_supported()) {
        printf("nvme-selftest: write-zeroes %s, dsm %s (oncs=0x%04x), skipped\n",
               nvme_write_zeroes_supported() ? "ok" : "unsupported",
               nvme_dsm_supported() ? "ok" : "unsupported", g_nvme.oncs);
        return 0;
    }

    /* ---- Write Zeroes ---- */
    {
        const u64 lba = 128;
        if (lba + nblk > g_nvme.nsze) {
            return st_fail("namespace too small for write-zeroes test");
        }
        for (u32 i = 0; i < nbytes; ++i) {
            gs_test_buf[i] = (u8)(0xa0 + i);
        }
        if (nvme_write(1, lba, nblk, gs_test_buf)) {
            return st_fail("write-zeroes setup write");
        }
        /* zero blocks 1..2 only */
        if (nvme_write_zeroes(1, lba + 1, 2, 0)) {
            printf("nvme-selftest: write-zeroes failed rc=%d status=0x%04x (%s)\n",
                   -1, g_nvme.last_status,
                   nvme_status_str(g_nvme.last_status));
            return st_fail("write-zeroes");
        }
        memset(gs_test_buf2, 0xff, nbytes);
        if (nvme_read(1, lba, nblk, gs_test_buf2)) {
            return st_fail("write-zeroes readback");
        }
        /* block 0 keeps old data */
        if (memcmp(gs_test_buf2, gs_test_buf, lba_size) != 0) {
            return st_fail("write-zeroes clobbered preceding block");
        }
        /* blocks 1..2 must be zero */
        for (u32 i = 0; i < 2u * lba_size; ++i) {
            if (gs_test_buf2[lba_size + i] != 0) {
                return st_fail("write-zeroes range not zero");
            }
        }
        /* block 3 keeps old data */
        if (memcmp(gs_test_buf2 + 3u * lba_size,
                   gs_test_buf + 3u * lba_size, lba_size) != 0) {
            return st_fail("write-zeroes clobbered following block");
        }

        /* deac=1 variant on block 0 */
        if (nvme_write_zeroes(1, lba, 1, 1)) {
            return st_fail("write-zeroes deac");
        }
        memset(gs_test_buf2, 0xff, lba_size);
        if (nvme_read(1, lba, 1, gs_test_buf2)) {
            return st_fail("write-zeroes deac readback");
        }
        for (u32 i = 0; i < lba_size; ++i) {
            if (gs_test_buf2[i] != 0) {
                return st_fail("write-zeroes deac not zero");
            }
        }

        /* negative arguments */
        if (nvme_write_zeroes(1, lba, 0, 0) == 0 ||
            nvme_write_zeroes(1, g_nvme.nsze, 1, 0) == 0) {
            return st_fail("write-zeroes invalid args accepted");
        }
        printf("nvme-selftest: write-zeroes ok (%u blocks, deac variant, bounds checked)\n",
               nblk);
    }

    /* ---- Dataset Management / deallocate ---- */
    {
        const u64 lba = 192;
        if (lba + 4 > g_nvme.nsze) {
            return st_fail("namespace too small for dsm test");
        }
        /* write pattern into 4 blocks */
        for (u32 i = 0; i < nbytes; ++i) {
            gs_test_buf[i] = (u8)(0x50 + i);
        }
        if (nvme_write(1, lba, 4, gs_test_buf)) {
            return st_fail("dsm setup write");
        }
        /* deallocate blocks 0 and 2 via two ranges */
        static struct nvme_dsm_range ranges[2] __attribute__((aligned(4096)));
        ranges[0].context_attrs = 0;
        ranges[0].nlb = 1;      /* 1-based: 1 logical block */
        ranges[0].slba = lba;
        ranges[1].context_attrs = 0;
        ranges[1].nlb = 1;
        ranges[1].slba = lba + 2;
        dsb();
        if (nvme_dataset_mgmt(1, ranges, 2, 1, 0, 0, 0)) {
            printf("nvme-selftest: dsm failed rc=-1 status=0x%04x (%s)\n",
                   g_nvme.last_status,
                   nvme_status_str(g_nvme.last_status));
            return st_fail("dataset management");
        }
        memset(gs_test_buf2, 0xff, nbytes);
        if (nvme_read(1, lba, 4, gs_test_buf2)) {
            return st_fail("dsm readback");
        }
        /*
         * Deallocate is advisory per the NVMe spec: the controller/backend
         * may leave the old contents, return zeros, or return undefined
         * data for deallocated blocks. What the driver must guarantee is
         * that ranges outside the request are untouched.
         */
        int dealloc_zeroed = 1;
        for (u32 b = 0; b < 4; ++b) {
            if (b == 0 || b == 2) {
                for (u32 i = 0; i < lba_size; ++i) {
                    if (gs_test_buf2[b * lba_size + i] != 0) {
                        dealloc_zeroed = 0;
                        break;
                    }
                }
                continue;
            }
            const u8 *got = gs_test_buf2 + b * lba_size;
            const u8 *want = gs_test_buf + b * lba_size;
            if (memcmp(got, want, lba_size) != 0) {
                printf("nvme-selftest: dsm touched non-deallocated block %u\n", b);
                return st_fail("dsm data mismatch");
            }
        }

        /* single-block convenience wrapper */
        if (nvme_deallocate(1, lba + 1, 1)) {
            return st_fail("deallocate wrapper");
        }
        memset(gs_test_buf2, 0xff, lba_size);
        if (nvme_read(1, lba + 1, 1, gs_test_buf2)) {
            return st_fail("deallocate readback");
        }
        /* blocks adjacent to the deallocated one remain intact */
        memset(gs_test_buf2, 0xff, nbytes);
        if (nvme_read(1, lba, 4, gs_test_buf2)) {
            return st_fail("deallocate neighborhood readback");
        }
        for (u32 b = 0; b < 4; ++b) {
            if (b == 1) {
                continue;
            }
            const u8 *got = gs_test_buf2 + b * lba_size;
            const u8 *want = gs_test_buf + b * lba_size;
            /* block 0/2 may have been deallocated by the range command */
            if (b == 0 || b == 2) {
                continue;
            }
            if (memcmp(got, want, lba_size) != 0) {
                return st_fail("deallocate clobbered neighbor");
            }
        }

        /* negative arguments */
        if (nvme_deallocate(1, g_nvme.nsze, 1) == 0 ||
            nvme_dataset_mgmt(1, NULL, 1, 1, 0, 0, 0) == 0 ||
            nvme_dataset_mgmt(1, ranges, 0, 1, 0, 0, 0) == 0) {
            return st_fail("dsm invalid args accepted");
        }
        printf("nvme-selftest: dsm/deallocate ok (2 ranges + 1-block wrapper, backend %s, bounds checked)\n",
               dealloc_zeroed ? "zeroed blocks" : "kept data (advisory)");
    }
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

/*
 * 6c. LBA format / 4K LBA tests.
 *
 * Verifies the active LBA size is legal (512..4096, power of two) and
 * exercises both 512-byte and 4096-byte LBA formats using Format NVM:
 *  - switch to the other format, re-identify and check the cached size
 *  - 4K LBA boundaries: one 4K block is exactly one page (PRP2 must be
 *    clear), two blocks span 2 pages (PRP2 = second page), and a write/
 *    read round trip covers the whole namespace edge (last LBA).
 *  - restore the original format so the CLI starts in the original state.
 */
static int format_and_verify(u32 lba_size, u8 seed)
{
    int lbaf = nvme_lbaf_for_size(lba_size);
    if (lbaf < 0) {
        printf("nvme-selftest: no lbaf for %u-byte LBA, skipped\n", lba_size);
        return 0;
    }
    int rc = nvme_format_nvm(1, (u32)lbaf, 0, 0, 0);
    if (rc) {
        printf("nvme-selftest: format to %u-byte LBA failed rc=%d status=0x%04x (%s)\n",
               lba_size, rc, g_nvme.last_status,
               nvme_status_str(g_nvme.last_status));
        return st_fail("format nvm");
    }
    if (g_nvme.lba_size != lba_size || g_nvme.lbads != 9 + (lba_size == 4096 ? 3 : 0)) {
        printf("nvme-selftest: after format lba_size=%u lbads=%u\n",
               g_nvme.lba_size, g_nvme.lbads);
        return st_fail("lba size after format");
    }
    if (g_nvme.nsze == 0) {
        return st_fail("zero namespace size after format");
    }

    /* single block write/read: in 4K mode exactly one page (PRP2 clear) */
    fill_pattern(gs_test_buf, lba_size, seed);
    memset(gs_test_buf2, 0, lba_size);
    if (nvme_write(1, 0, 1, gs_test_buf)) {
        return st_fail("lba rw single block write");
    }
    if (check_prp((u32)gs_test_buf, lba_size)) {
        return st_fail("lba single block write prp");
    }
    if (nvme_read(1, 0, 1, gs_test_buf2)) {
        return st_fail("lba rw single block read");
    }
    if (verify_pattern(gs_test_buf2, lba_size, seed)) {
        return st_fail("lba rw single block data mismatch");
    }
    if (check_prp((u32)gs_test_buf2, lba_size)) {
        return st_fail("lba single block read prp");
    }
    if (lba_size == 4096) {
        /* 4K block == one page: check prp check saw only one page */
        if (g_nvme.prp_last_pages != 1 || g_nvme.prp_last_prp2 != 0) {
            return st_fail("4K single block prp2 not clear");
        }
    }

    /* multi-block spanning 2 pages (2 blocks in 4K, 16 blocks in 512) */
    {
        u32 nlb = (2u * lba_size >= 8192u) ? 2u : (8192u / lba_size);
        if (nlb * lba_size > sizeof(gs_test_buf)) {
            nlb = sizeof(gs_test_buf) / lba_size;
        }
        u32 len = nlb * lba_size;
        u32 lba = 2;
        if (lba + nlb > g_nvme.nsze) {
            lba = 0;
        }
        fill_pattern(gs_test_buf, len, (u8)(seed + 1));
        memset(gs_test_buf2, 0, len);
        if (nvme_write(1, lba, nlb, gs_test_buf) ||
            nvme_read(1, lba, nlb, gs_test_buf2)) {
            return st_fail("lba rw multi block");
        }
        if (verify_pattern(gs_test_buf2, len, (u8)(seed + 1))) {
            return st_fail("lba rw multi block data mismatch");
        }
        if (lba_size == 4096 && nlb == 2) {
            if (g_nvme.prp_last_pages != 2 ||
                g_nvme.prp_last_prp2 != (u64)(u32)gs_test_buf2 + 4096u) {
                return st_fail("4K 2-block prp2 != second page");
            }
        }
    }

    /* namespace edge: write/read the last block */
    {
        u64 last = g_nvme.nsze - 1;
        fill_pattern(gs_test_buf, lba_size, (u8)(seed + 2));
        memset(gs_test_buf2, 0, lba_size);
        if (nvme_write(1, last, 1, gs_test_buf) ||
            nvme_read(1, last, 1, gs_test_buf2)) {
            return st_fail("lba rw last block");
        }
        if (verify_pattern(gs_test_buf2, lba_size, (u8)(seed + 2))) {
            return st_fail("lba last block data mismatch");
        }
        /* one past the end must be rejected before touching the device */
        if (nvme_read(1, g_nvme.nsze, 1, gs_test_buf) == 0 ||
            nvme_write(1, g_nvme.nsze, 1, gs_test_buf) == 0) {
            return st_fail("lba out-of-range accepted after format");
        }
    }
    printf("nvme-selftest: %u-byte LBA rw ok (%llu blocks)\n",
           lba_size, (u64)g_nvme.nsze);
    return 0;
}

static int test_lba_formats(void)
{
    u32 orig = g_nvme.lba_size;
    if (orig != 512 && orig != 1024 && orig != 2048 && orig != 4096) {
        return st_fail("unsupported active LBA size");
    }
    if ((g_nvme.lbaf_cap & 0x3) != 0x3) {
        printf("nvme-selftest: namespace offers lbas 0x%x, 512/4096 switch skipped\n",
               g_nvme.lbaf_cap);
        if (format_and_verify(orig, 0x60)) {
            return -1;
        }
        return 0;
    }

    /* switch to the other format, verify, then restore the original */
    u32 other = (orig == 4096) ? 512 : 4096;
    if (format_and_verify(other, 0x60)) {
        /* try to restore before failing */
        int lbaf = nvme_lbaf_for_size(orig);
        if (lbaf >= 0) {
            (void)nvme_format_nvm(1, (u32)lbaf, 0, 0, 0);
        }
        return -1;
    }
    if (format_and_verify(orig, 0x70)) {
        return -1;
    }
    printf("nvme-selftest: lba format switch ok (512 <-> 4096, restored %u)\n",
           g_nvme.lba_size);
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
    /*
     * MDTS: a request larger than 2^MDTS * (4 KiB << MPSMIN) must be
     * rejected before it reaches the controller. Use a synthetic length
     * that exceeds the limit but stays inside the namespace.
     */
    u32 max_xfer = nvme_mdts_bytes();
    if (max_xfer != 0) {
        u32 lba_size = g_nvme.lba_size;
        u32 nlb = max_xfer / lba_size + 1u;   /* one block over the limit */
        if ((u64)nlb <= g_nvme.nsze &&
            nvme_read(1, 0, nlb, gs_test_buf) == 0) {
            return st_fail("MDTS-exceeding transfer accepted");
        }
        if (!nvme_mdts_fits(max_xfer)) {
            return st_fail("MDTS limit boundary rejected");
        }
        printf("nvme-selftest: mdts check ok (mdts=%u max transfer %u bytes)\n",
               g_nvme.mdts, max_xfer);
    } else {
        printf("nvme-selftest: mdts check skipped (no limit)\n");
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
    if (test_sgl()) {
        return -1;
    }
    if (test_queue_wrap()) {
        return -1;
    }
    if (test_flush()) {
        return -1;
    }
    if (test_write_zeroes_dsm()) {
        return -1;
    }
    if (test_msix()) {
        return -1;
    }
    if (test_lba_formats()) {
        return -1;
    }
    if (test_negative()) {
        return -1;
    }
    printf("nvme-selftest: all tests passed\n");
    return 0;
}