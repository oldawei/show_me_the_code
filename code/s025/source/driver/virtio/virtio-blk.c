#include "riscv.h"
#include "riscv32.h"
#include "aplic.h"
#include "virtio.h"
#include "virtio-ring.h"
#include "virtio-mmio.h"
#include "virtio-blk.h"
#include "printf/printf.h"

static u8 gs_blk_buf[3*4096] __attribute__((aligned(4096))) = { 0 };
static struct virtio_blk gs_virtio_blk = { 0 };

/*
 * Bring the transport, feature negotiation and queue 0 back to a working
 * state. Called both from virtio_blk_init() and, after a device reset, from
 * virtio_blk_rw() when a request times out.
 */
static int virtio_blk_setup(void)
{
    struct virtio_blk *blk = &gs_virtio_blk;
    u32 base = blk->base;

    // drop any bookkeeping left over from a previous (possibly wedged) run
    blk->done = 0;
    blk->irq_count = 0;
    blk->features = 0;
    blk->used_idx = 0;
    blk->avail_idx = 0;

    // reset device
    virtio_mmio_reset_device(base);

    u32 status = 0;
    // set ACKNOWLEDGE status bit
    status |= VIRTIO_STAT_ACKNOWLEDGE;
    virtio_mmio_set_status(base, status);

    // set DRIVER status bit
    status |= VIRTIO_STAT_DRIVER;
    virtio_mmio_set_status(base, status);

    // negotiate features: only accept what this driver actually implements.
    // FLUSH is implemented on top of the same request queue; everything
    // else is left to the device's defaults.
    u64 device_features = virtio_mmio_get_host_features(base);
    printf("device features: 0x%016llx\n", device_features);
    u64 features = (1ULL << VIRTIO_F_VERSION_1) | (1ULL << VIRTIO_BLK_F_FLUSH);
    features &= device_features;
    if (!(features & (1ULL << VIRTIO_F_VERSION_1))) {
        printf("virtio blk: VIRTIO_F_VERSION_1 not supported\n");
        return VIRTIO_E_NO_VERSION_1;
    }
    printf("driver features: 0x%016llx\n", features);
    virtio_mmio_set_guest_features(base, features);
    blk->features = features;

    // tell device that feature negotiation is complete.
    status |= VIRTIO_STAT_FEATURES_OK;
    virtio_mmio_set_status(base, status);

    // re-read status to ensure FEATURES_OK is set.
    status = virtio_mmio_get_status(base);
    if(!(status & VIRTIO_STAT_FEATURES_OK)) {
        printf("virtio disk FEATURES_OK unset");
        return VIRTIO_E_FEATURES;
    }

    // initialize queue 0.
    int qnum = 0;
    int qsize = BLK_QSIZE;
    // ensure queue 0 is not in use.
    if (virtio_mmio_get_queue_ready(base, qnum)) {
        printf("virtio disk should not be ready");
        return VIRTIO_E_QUEUE_BUSY;
    }

    // check maximum queue size.
    u32 max = virtio_mmio_get_queue_size(base, qnum);
    if(max == 0){
        printf("virtio disk has no queue 0");
        return VIRTIO_E_NO_QUEUE;
    }
    if(max < qsize){
        printf("virtio disk max queue too short");
        return VIRTIO_E_QUEUE_SHORT;
    }
    printf("queue_0 max size: %d\n", max);
    blk->qsize = qsize;

    int r = virtio_vring_init(&blk->vr, gs_blk_buf, sizeof(gs_blk_buf), qsize, qnum);
    if (r) {
        printf("virtio_vring_init failed: %d\n", r);
        return r;
    }

    // set queue size.
    virtio_mmio_set_queue_size(base, qnum, qsize);
    // write physical addresses.
    virtio_mmio_set_queue_addr(base, qnum, &blk->vr);
    // queue is ready.
    virtio_mmio_set_queue_ready(base, qnum);

    // tell device we're completely ready.
    status |= VIRTIO_STAT_DRIVER_OK;
    virtio_mmio_set_status(base, status);

    virtio_blk_cfg(base);
    set_ext_handler(virtio_blk_intr, APLIC_VIRTIO1_IRQ);
    aplic_enable(APLIC_VIRTIO1_IRQ);
    return 0;
}

static void virtio_blk_abort(void)
{
    struct virtio_blk *blk = &gs_virtio_blk;

    // leave the device in a clean, reset state instead of half-configured
    aplic_disable(APLIC_VIRTIO1_IRQ);
    set_ext_handler(NULL, APLIC_VIRTIO1_IRQ);

    virtio_mmio_set_status(blk->base, VIRTIO_STAT_FAILED);
    virtio_mmio_reset_device(blk->base);

    blk->done = 0;
    blk->irq_count = 0;
    blk->features = 0;
    blk->used_idx = 0;
    blk->avail_idx = 0;
}

int virtio_blk_init(u32 base)
{
    virtio_mmio_init(base);

    if (virtio_mmio_read_reg(base, VIRTIO_MMIO_MAGIC_VALUE) != 0x74726976 ||
        virtio_mmio_read_reg(base, VIRTIO_MMIO_VERSION) != 2 ||
        virtio_mmio_read_reg(base, VIRTIO_MMIO_DEVICE_ID) != 2 ||
        virtio_mmio_read_reg(base, VIRTIO_MMIO_VENDOR_ID) != 0x554d4551) {
        printf("could not find virtio blk\n");
        return VIRTIO_E_NO_DEVICE;
    }

    gs_virtio_blk.base = base;

    int r = virtio_blk_setup();
    if (r) {
        virtio_blk_abort();
    }
    return r;
}

void virtio_blk_cfg(u32 base)
{
    volatile struct virtio_blk_cfg *cfg =
            (volatile struct virtio_blk_cfg *)(base + VIRTIO_MMIO_CONFIG);
    u64 capacity;
    u32 gen;

    // The device may update its config space at any time; re-read until the
    // generation counter is stable so the cached value is self-consistent.
    do {
        gen = virtio_mmio_read_reg(base, VIRTIO_MMIO_CONFIG_GENERATION);
        dsb();
        capacity = cfg->capacity;
        dsb();
    } while (gen != virtio_mmio_read_reg(base, VIRTIO_MMIO_CONFIG_GENERATION));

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
 * Build and submit one request. Completion handling is shared by both wait
 * flavours and lives in virtio_blk_complete().
 */
static int virtio_blk_submit(struct blk_buf *b, int suppress_irq, int *idx0)
{
    int idx[3];
    int qnum = 0;
    struct virtio_blk *blk = &gs_virtio_blk;

    if (!b || !b->data || blk->qsize == 0) {
        printf("virtio_blk_rw: null request or device not ready!\n");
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
    virtio_mmio_set_notify(blk->base, qnum);

    *idx0 = idx[0];
    return 0;
}

/*
 * Reap the used entry for idx0. Called after the completion has been
 * observed, either through blk->done (interrupt variant) or used->idx
 * (polling variant).
 */
static int virtio_blk_complete(int idx0)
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
        printf("virtio_blk: unexpected id %d (want %d)\n", id, idx0);
        return VIRTIO_E_ERROR;
    }
    if (blk->status[idx0] != 0) {
        printf("virtio_blk: status %d\n", blk->status[idx0]);
        return VIRTIO_E_ERROR;
    }
    return 0;
}

/*
 * Interrupt driven variant: sleep until virtio_blk_intr() sets blk->done,
 * then reap the used entry. Requires interrupts to be enabled.
 */
int virtio_blk_rw(struct blk_buf *b)
{
    struct virtio_blk *blk = &gs_virtio_blk;
    int idx0;

    blk->done = 0;
    if (virtio_blk_submit(b, 0, &idx0)) {
        return VIRTIO_E_ERROR;
    }

    // wait cmd done, with timeout to avoid hanging forever
    u32 start = rdtime();
    while (!blk->done) {
        if (rdtime() - start > VIRTIO_TIMEOUT_TICKS) {
            // The descriptor is still owned by the device. Reset it and
            // rebuild the queue so a late completion cannot disturb the
            // next request.
            printf("virtio_blk_rw: timeout, resetting device\n");
            if (virtio_blk_setup()) {
                virtio_blk_abort();
            }
            return VIRTIO_E_ERROR;
        }
    }
    return virtio_blk_complete(idx0);
}

/*
 * Polling variant: spin directly on the used ring, no dependence on the
 * interrupt path. Interrupts stay enabled; virtio_blk_intr() only sets a
 * flag and never touches used_idx, so both variants can coexist.
 */
int virtio_blk_rw_poll(struct blk_buf *b)
{
    struct virtio_blk *blk = &gs_virtio_blk;
    int idx0;

    if (virtio_blk_submit(b, 1, &idx0)) {
        return VIRTIO_E_ERROR;
    }

    // the device writes used->idx behind our back: force a re-read
    volatile u16 *pusr_idx = &blk->vr.used->idx;

    u32 start = rdtime();
    while (blk->used_idx == *pusr_idx) {
        if (rdtime() - start > VIRTIO_TIMEOUT_TICKS) {
            printf("virtio_blk_rw_poll: timeout, resetting device\n");
            if (virtio_blk_setup()) {
                virtio_blk_abort();
            }
            return VIRTIO_E_ERROR;
        }
    }
    return virtio_blk_complete(idx0);
}

/*
 * Submit a FLUSH request (header + status descriptors, no data).
 * Returns 1 when submitted, 0 when the device did not offer FLUSH (nothing
 * to do), -1 when the device is not ready.
 */
static int virtio_blk_flush_submit(int poll, int *idx0)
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
    virtio_mmio_set_notify(blk->base, 0);

    *idx0 = idx[0];
    return 1;
}

static int virtio_blk_flush_common(int poll)
{
    struct virtio_blk *blk = &gs_virtio_blk;
    int idx0;

    blk->done = 0;
    int rc = virtio_blk_flush_submit(poll, &idx0);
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
                printf("virtio_blk_flush_poll: timeout, resetting device\n");
                if (virtio_blk_setup()) {
                    virtio_blk_abort();
                }
                return VIRTIO_E_ERROR;
            }
        }
    } else {
        u32 start = rdtime();
        while (!blk->done) {
            if (rdtime() - start > VIRTIO_TIMEOUT_TICKS) {
                printf("virtio_blk_flush: timeout, resetting device\n");
                if (virtio_blk_setup()) {
                    virtio_blk_abort();
                }
                return VIRTIO_E_ERROR;
            }
        }
    }

    return virtio_blk_complete(idx0);
}

int virtio_blk_flush(void)
{
    return virtio_blk_flush_common(0);
}

int virtio_blk_flush_poll(void)
{
    return virtio_blk_flush_common(1);
}

int virtio_blk_intr(int irq)
{
    struct virtio_blk *blk = &gs_virtio_blk;

    (void)irq;
    virtio_mmio_set_ack(blk->base);
    dsb();

    // only wake a waiter when there really is a completed request; the
    // waiter (interrupt or polling variant) reaps the entry itself
    if (blk->used_idx != blk->vr.used->idx) {
        blk->done = 1;
        blk->irq_count += 1;
    }

    return 0;
}

int virtio_blk_close(void)
{
    struct virtio_blk *blk = &gs_virtio_blk;

    // best effort: push cached writes to the backing store first
    if (blk->qsize) {
        (void)virtio_blk_flush();
    }

    /* stop interrupts before tearing the queue down */
    aplic_disable(APLIC_VIRTIO1_IRQ);
    set_ext_handler(NULL, APLIC_VIRTIO1_IRQ);

    /* Quiesce device */
    virtio_mmio_set_status(blk->base, VIRTIO_STAT_FAILED);
    // reset device
    virtio_mmio_reset_device(blk->base);

    blk->done = 0;
    blk->irq_count = 0;
    blk->used_idx = 0;
    blk->avail_idx = 0;

    return 0;
}

u32 virtio_blk_irq_count(void)
{
    return gs_virtio_blk.irq_count;
}
