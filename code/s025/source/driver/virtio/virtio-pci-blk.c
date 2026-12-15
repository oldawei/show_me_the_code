#include "riscv.h"
#include "riscv32.h"
#include "aplic.h"
#include "pci.h"
#include "virtio.h"
#include "virtio-ring.h"
#include "virtio-pci.h"
#include "virtio-blk.h"
#include "virtio-pci-blk.h"
#include "printf/printf.h"
#include <string.h>

static u8 gs_blk_buf[3*4096] __attribute__((aligned(4096))) = { 0 };
static virtio_pci_hw_t gs_virtio_blk_hw = { 0 };
static struct virtio_blk gs_virtio_blk = { 0 };
static trap_handler_fn gs_blk_msix_handler[] = {
    virtio_pci_blk_cfg_isr,
    virtio_pci_blk_intr };
static u32 gs_blk_pci_base = 0;
static int gs_blk_probed = 0;

/*
 * Locate the PCI function and map its capability BARs. Runs once: doing this
 * again would re-program the BARs and allocate a new MSI-X interrupt range.
 * A later *_init() re-arms the cached MSI-X setup instead.
 */
static int virtio_pci_blk_probe(void)
{
    if (gs_blk_probed) {
        return 0;
    }

    u32 pci_base = pci_device_probe(0x1af4, 0x1001);
    if (!pci_base) {
        printf("virtion-blk-pci device not found!\n");
        return VIRTIO_E_NO_DEVICE;
    }

    int rc = virtio_pci_read_caps(&gs_virtio_blk_hw, pci_base, gs_blk_msix_handler,
            sizeof(gs_blk_msix_handler) / sizeof(gs_blk_msix_handler[0]));
    if (rc) {
        printf("virtio-blk-pci: read caps failed: %d\n", rc);
        return rc;
    }
    virtio_pci_print_common_cfg(&gs_virtio_blk_hw);

    gs_blk_pci_base = pci_base;
    gs_blk_probed = 1;
    return 0;
}

/*
 * Bring the device, feature negotiation and queue 0 back to a working state.
 * Also used by virtio_pci_blk_rw() to recover from a timed-out request.
 */
static int virtio_pci_blk_setup(void)
{
    virtio_pci_hw_t *hw = &gs_virtio_blk_hw;
    struct virtio_blk *blk = &gs_virtio_blk;

    // drop any bookkeeping left over from a previous (possibly wedged) run
    blk->done = 0;
    blk->irq_count = 0;
    blk->features = 0;
    blk->used_idx = 0;
    blk->avail_idx = 0;

    // reset device
    virtio_pci_set_status(hw, 0);

    u32 status = 0;
    // set ACKNOWLEDGE status bit
    status |= VIRTIO_STAT_ACKNOWLEDGE;
    virtio_pci_set_status(hw, status);

    // set DRIVER status bit
    status |= VIRTIO_STAT_DRIVER;
    virtio_pci_set_status(hw, status);

    // negotiate features: only accept what this driver actually implements.
    // FLUSH is implemented on top of the same request queue.
    u64 device_features = virtio_pci_get_device_features(hw);
    printf("device features: 0x%016llx\n", device_features);
    u64 features = (1ULL << VIRTIO_F_VERSION_1) | (1ULL << VIRTIO_BLK_F_FLUSH);
    features &= device_features;
    if (!(features & (1ULL << VIRTIO_F_VERSION_1))) {
        printf("virtio blk: VIRTIO_F_VERSION_1 not supported\n");
        return VIRTIO_E_NO_VERSION_1;
    }
    printf("driver features: 0x%016llx\n", features);
    virtio_pci_set_driver_features(hw, features);
    blk->features = features;

    // tell device that feature negotiation is complete.
    status |= VIRTIO_STAT_FEATURES_OK;
    virtio_pci_set_status(hw, status);

    // re-read status to ensure FEATURES_OK is set.
    status = virtio_pci_get_status(hw);
    if(!(status & VIRTIO_STAT_FEATURES_OK)) {
        printf("virtio disk FEATURES_OK unset");
        return VIRTIO_E_FEATURES;
    }

    // initialize queue 0.
    int qnum = 0;
    int qsize = BLK_QSIZE;
    // ensure queue 0 is not in use.
    if (virtio_pci_get_queue_enable(hw, qnum)) {
        printf("virtio disk should not be ready");
        return VIRTIO_E_QUEUE_BUSY;
    }

    // check maximum queue size.
    u32 max = virtio_pci_get_queue_size(hw, qnum);
    printf("queue_0 max size: %d\n", max);
    if(max == 0){
        printf("virtio disk has no queue 0");
        return VIRTIO_E_NO_QUEUE;
    }
    if(max < qsize){
        printf("virtio disk max queue too short");
        return VIRTIO_E_QUEUE_SHORT;
    }
    blk->qsize = qsize;

    int r = virtio_vring_init(&blk->vr, gs_blk_buf, sizeof(gs_blk_buf), qsize, qnum);
    if (r) {
        printf("virtio_vring_init failed: %d\n", r);
        return r;
    }

    // set queue size.
    virtio_pci_set_queue_size(hw, qnum, qsize);
    // enable msix
    virtio_pci_set_config_msix(hw, 0);
    virtio_pci_set_queue_msix(hw, qnum, 1);
    // write physical addresses.
    virtio_pci_set_queue_addr(hw, qnum, &blk->vr);
    // queue is ready.
    virtio_pci_set_queue_enable(hw, qnum);

    // tell device we're completely ready.
    status |= VIRTIO_STAT_DRIVER_OK;
    virtio_pci_set_status(hw, status);

    virtio_pci_blk_cfg();
    return 0;
}

static void virtio_pci_blk_abort(void)
{
    struct virtio_blk *blk = &gs_virtio_blk;

    // stop msi-x delivery and leave the device cleanly reset
    pci_msix_close(&gs_virtio_blk_hw.msix);
    virtio_pci_set_status(&gs_virtio_blk_hw, VIRTIO_STAT_FAILED);
    virtio_pci_set_status(&gs_virtio_blk_hw, 0);

    blk->done = 0;
    blk->irq_count = 0;
    blk->features = 0;
    blk->used_idx = 0;
    blk->avail_idx = 0;
}

int virtio_pci_blk_init(void)
{
    int was_probed = gs_blk_probed;

    int rc = virtio_pci_blk_probe();
    if (rc) {
        return rc;
    }

    if (was_probed) {
        // coming back from *_close(): handlers were detached, re-arm them
        virtio_pci_msix_rearm(&gs_virtio_blk_hw, gs_blk_pci_base, gs_blk_msix_handler,
                sizeof(gs_blk_msix_handler) / sizeof(gs_blk_msix_handler[0]));
    }

    rc = virtio_pci_blk_setup();
    if (rc) {
        virtio_pci_blk_abort();
    }
    return rc;
}

void virtio_pci_blk_cfg(void)
{
    volatile struct virtio_blk_cfg *cfg = (volatile struct virtio_blk_cfg *)gs_virtio_blk_hw.device_cfg;
    u64 capacity;
    u32 gen;

    // virtio-blk always has a device config; without it capacity is unknown
    // and every request would be rejected by the range check
    if (cfg == NULL) {
        printf("virtio-blk-pci: no device config capability\n");
        return;
    }

    // re-read until the config generation is stable (VirtIO 1.0 4.2.3)
    do {
        gen = virtio_pci_get_config_generation(&gs_virtio_blk_hw);
        dsb();
        capacity = cfg->capacity;
        dsb();
    } while (gen != virtio_pci_get_config_generation(&gs_virtio_blk_hw));

    gs_virtio_blk.capacity = capacity;
    printf("capacity: %lld\n", capacity);
    printf("size_max: %d\n", cfg->size_max);
    printf("seg_max: %d\n", cfg->seg_max);
    printf("geometry.cylinders: %d\n", cfg->geometry.cylinders);
    printf("geometry.heads: %d\n", cfg->geometry.heads);
    printf("geometry.sectors: %d\n", cfg->geometry.sectors);
    printf("blk_size: %d\n", cfg->blk_size);
}

/*
 * Build and submit one request; completion handling is shared by both wait
 * flavours and lives in virtio_pci_blk_complete().
 */
static int virtio_pci_blk_submit(struct blk_buf *b, int suppress_irq, int *idx0)
{
    int idx[3];
    int qnum = 0;
    struct virtio_blk *blk = &gs_virtio_blk;

    if (!b || !b->data || blk->qsize == 0) {
        printf("virtio_pci_blk_rw: null request or device not ready!\n");
        return VIRTIO_E_ERROR;
    }

    u64 sector = (u64)b->addr / SECTOR_SIZE;
    u64 sector_end = ((u64)b->addr + b->data_len) / SECTOR_SIZE;

    // reject unaligned / empty requests and out-of-range accesses
    if ((b->addr % SECTOR_SIZE) || (b->data_len == 0) ||
        (b->data_len % SECTOR_SIZE) || (sector_end > blk->capacity)) {
        printf("virtio_blk_rw: invalid addr/len!\n");
        return VIRTIO_E_ERROR;
    }

    // polling reaps the used entry itself, so tell the device to stay quiet
    virtio_vring_set_interrupt(&blk->vr, !suppress_irq);

    for (int i = 0; i < 3; ++i) {
        idx[i] = blk->avail_idx++ % blk->vr.size;
    }

    struct virtio_blk_req *req = &blk->ops[idx[0]];
    req->type = b->is_write ? VIRTIO_BLK_T_OUT : VIRTIO_BLK_T_IN;
    req->reserved = 0;
    req->sector = sector;

    // fill descriptor: blk request header
    virtio_vring_fill_desc(blk->vr.desc + idx[0], (u32)req, sizeof(struct virtio_blk_req),
            VRING_DESC_F_NEXT, idx[1]);

    // fill descriptor: blk data
    virtio_vring_fill_desc(blk->vr.desc + idx[1], (u32)b->data, b->data_len,
            (b->is_write ? 0 : VRING_DESC_F_WRITE) | VRING_DESC_F_NEXT, idx[2]);

    // fill descriptor: blk request status
    blk->status[idx[0]] = 0xff; // device writes 0 on success
    virtio_vring_fill_desc(blk->vr.desc + idx[2], (u32)&blk->status[idx[0]], 1,
            VRING_DESC_F_WRITE, 0);

    virtio_vring_add_avail(blk->vr.avail, idx[0], blk->vr.size);
    virtio_pci_set_queue_notify(&gs_virtio_blk_hw, qnum);

    *idx0 = idx[0];
    return 0;
}

static int virtio_pci_blk_complete(int idx0)
{
    struct virtio_blk *blk = &gs_virtio_blk;

    dsb();
    if (blk->used_idx == blk->vr.used->idx) {
        return VIRTIO_E_ERROR;  // spurious wake-up
    }

    int id = blk->vr.used->ring[blk->used_idx % blk->vr.size].id;
    blk->used_idx += 1;
    dsb();

    if (id != idx0) {
        printf("virtio_pci_blk: unexpected id %d (want %d)\n", id, idx0);
        return VIRTIO_E_ERROR;
    }
    if (blk->status[idx0] != 0) {
        printf("virtio_pci_blk: status %d\n", blk->status[idx0]);
        return VIRTIO_E_ERROR;
    }
    return 0;
}

/* Interrupt driven variant: virtio_pci_blk_intr() sets blk->done. */
int virtio_pci_blk_rw(struct blk_buf *b)
{
    struct virtio_blk *blk = &gs_virtio_blk;
    int idx0;

    blk->done = 0;
    if (virtio_pci_blk_submit(b, 0, &idx0)) {
        return VIRTIO_E_ERROR;
    }

    // wait cmd done, with timeout to avoid hanging forever
    u32 start = rdtime();
    while (!blk->done) {
        if (rdtime() - start > VIRTIO_TIMEOUT_TICKS) {
            // The descriptor is still owned by the device. Reset it and
            // rebuild the queue so a late completion cannot disturb the
            // next request.
            printf("virtio_pci_blk_rw: timeout, resetting device\n");
            if (virtio_pci_blk_setup()) {
                virtio_pci_blk_abort();
            }
            return VIRTIO_E_ERROR;
        }
    }
    return virtio_pci_blk_complete(idx0);
}

/* Polling variant: spin directly on the used ring. */
int virtio_pci_blk_rw_poll(struct blk_buf *b)
{
    struct virtio_blk *blk = &gs_virtio_blk;
    int idx0;

    if (virtio_pci_blk_submit(b, 1, &idx0)) {
        return VIRTIO_E_ERROR;
    }

    // the device writes used->idx behind our back: force a re-read
    volatile u16 *pusr_idx = &blk->vr.used->idx;

    u32 start = rdtime();
    while (blk->used_idx == *pusr_idx) {
        if (rdtime() - start > VIRTIO_TIMEOUT_TICKS) {
            printf("virtio_pci_blk_rw_poll: timeout, resetting device\n");
            if (virtio_pci_blk_setup()) {
                virtio_pci_blk_abort();
            }
            return VIRTIO_E_ERROR;
        }
    }
    return virtio_pci_blk_complete(idx0);
}

/*
 * Submit a FLUSH request (header + status descriptors, no data).
 * Returns 1 when submitted, 0 when the device did not offer FLUSH, -1 when
 * the device is not ready.
 */
static int virtio_pci_blk_flush_submit(int poll, int *idx0)
{
    struct virtio_blk *blk = &gs_virtio_blk;
    int idx[2];

    if (blk->qsize == 0) {
        return VIRTIO_E_ERROR;
    }
    if (!(blk->features & (1ULL << VIRTIO_BLK_F_FLUSH))) {
        return 0;
    }

    virtio_vring_set_interrupt(&blk->vr, !poll);

    idx[0] = blk->avail_idx++ % blk->vr.size;
    idx[1] = blk->avail_idx++ % blk->vr.size;

    struct virtio_blk_req *req = &blk->ops[idx[0]];
    req->type = VIRTIO_BLK_T_FLUSH;
    req->reserved = 0;
    req->sector = 0;

    virtio_vring_fill_desc(blk->vr.desc + idx[0], (u32)req, sizeof(struct virtio_blk_req),
            VRING_DESC_F_NEXT, idx[1]);

    blk->status[idx[0]] = 0xff; // device writes 0 on success
    virtio_vring_fill_desc(blk->vr.desc + idx[1], (u32)&blk->status[idx[0]], 1,
            VRING_DESC_F_WRITE, 0);

    virtio_vring_add_avail(blk->vr.avail, idx[0], blk->vr.size);
    virtio_pci_set_queue_notify(&gs_virtio_blk_hw, 0);

    *idx0 = idx[0];
    return 1;
}

static int virtio_pci_blk_flush_common(int poll)
{
    struct virtio_blk *blk = &gs_virtio_blk;
    int idx0;

    blk->done = 0;
    int rc = virtio_pci_blk_flush_submit(poll, &idx0);
    if (rc == 0) {
        return 0;   // platform does not offer FLUSH, nothing to do
    }
    if (rc < 0) {
        return VIRTIO_E_ERROR;
    }

    if (poll) {
        volatile u16 *pusr_idx = &blk->vr.used->idx;
        u32 start = rdtime();
        while (blk->used_idx == *pusr_idx) {
            if (rdtime() - start > VIRTIO_TIMEOUT_TICKS) {
                printf("virtio_pci_blk_flush_poll: timeout, resetting device\n");
                if (virtio_pci_blk_setup()) {
                    virtio_pci_blk_abort();
                }
                return VIRTIO_E_ERROR;
            }
        }
    } else {
        u32 start = rdtime();
        while (!blk->done) {
            if (rdtime() - start > VIRTIO_TIMEOUT_TICKS) {
                printf("virtio_pci_blk_flush: timeout, resetting device\n");
                if (virtio_pci_blk_setup()) {
                    virtio_pci_blk_abort();
                }
                return VIRTIO_E_ERROR;
            }
        }
    }

    return virtio_pci_blk_complete(idx0);
}

int virtio_pci_blk_flush(void)
{
    return virtio_pci_blk_flush_common(0);
}

int virtio_pci_blk_flush_poll(void)
{
    return virtio_pci_blk_flush_common(1);
}

int virtio_pci_blk_cfg_isr(int irq)
{
    (void)irq;
    return 0;
}

int virtio_pci_blk_intr(int irq)
{
    struct virtio_blk *blk = &gs_virtio_blk;

    (void)irq;
    (void)virtio_pci_clear_isr(&gs_virtio_blk_hw);
    dsb();

    // only wake a waiter when there really is a completed request; the
    // waiter reaps the used entry itself
    if (blk->used_idx != blk->vr.used->idx) {
        blk->done = 1;
        blk->irq_count += 1;
    }
    return 0;
}

int virtio_pci_blk_close(void)
{
    struct virtio_blk *blk = &gs_virtio_blk;

    // best effort: push cached writes to the backing store first
    if (blk->qsize) {
        (void)virtio_pci_blk_flush();
    }

    /* stop msi-x delivery before resetting the device */
    pci_msix_close(&gs_virtio_blk_hw.msix);

    /* Quiesce device */
    virtio_pci_set_status(&gs_virtio_blk_hw, VIRTIO_STAT_FAILED);
    // reset device
    virtio_pci_set_status(&gs_virtio_blk_hw, 0);

    blk->done = 0;
    blk->irq_count = 0;
    blk->used_idx = 0;
    blk->avail_idx = 0;

    return 0;
}

u32 virtio_pci_blk_irq_count(void)
{
    return gs_virtio_blk.irq_count;
}
