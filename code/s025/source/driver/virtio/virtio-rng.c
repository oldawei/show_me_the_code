#include "riscv.h"
#include "virtio.h"
#include "virtio-ring.h"
#include "virtio-mmio.h"
#include "virtio-rng.h"
#include "printf/printf.h"

static u8 gs_rng_buf[3*4096] __attribute__((aligned(4096))) = { 0 };
static struct virtio_rng gs_virtio_rng = { 0 };

/*
 * Bring the transport, feature negotiation and queue 0 back to a working
 * state. Called both from virtio_rng_init() and, after a device reset, from
 * virtio_rng_read() when a request times out.
 */
static int virtio_rng_setup(void)
{
    struct virtio_rng *rng = &gs_virtio_rng;
    u32 base = rng->base;

    // drop any bookkeeping left over from a previous (possibly wedged) run
    rng->used_idx = 0;
    rng->avail_idx = 0;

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
    u64 device_features = virtio_mmio_get_host_features(base);
    printf("device features: 0x%016llx\n", device_features);
    u64 features = (1ULL << VIRTIO_F_VERSION_1);
    features &= device_features;
    if (!(features & (1ULL << VIRTIO_F_VERSION_1))) {
        printf("virtio rng: VIRTIO_F_VERSION_1 not supported\n");
        return -6;
    }
    printf("driver features: 0x%016llx\n", features);
    virtio_mmio_set_guest_features(base, features);

    // tell device that feature negotiation is complete.
    status |= VIRTIO_STAT_FEATURES_OK;
    virtio_mmio_set_status(base, status);

    // re-read status to ensure FEATURES_OK is set.
    status = virtio_mmio_get_status(base);
    if(!(status & VIRTIO_STAT_FEATURES_OK)) {
        printf("virtio entropy FEATURES_OK unset");
        return -2;
    }

    // initialize queue 0.
    int qnum = 0;
    int qsize = RNG_QSIZE;
    // ensure queue 0 is not in use.
    if (virtio_mmio_get_queue_ready(base, qnum)) {
        printf("virtio entropy should not be ready");
        return -3;
    }

    // check maximum queue size.
    u32 max = virtio_mmio_get_queue_size(base, qnum);
    if(max == 0){
        printf("virtio entropy has no queue 0");
        return -4;
    }
    if(max < qsize){
        printf("virtio entropy max queue too short");
        return -5;
    }
    printf("queue_0 max size: %d\n", max);
    rng->qsize = qsize;

    int r = virtio_vring_init(&rng->vr, gs_rng_buf, sizeof(gs_rng_buf), qsize, qnum);
    if (r) {
        printf("virtio_vring_init failed: %d\n", r);
        return r;
    }

    // set queue size.
    virtio_mmio_set_queue_size(base, qnum, qsize);
    // write physical addresses.
    virtio_mmio_set_queue_addr(base, qnum, &rng->vr);
    // queue is ready.
    virtio_mmio_set_queue_ready(base, qnum);

    // tell device we're completely ready.
    status |= VIRTIO_STAT_DRIVER_OK;
    virtio_mmio_set_status(base, status);

    printf("status:0x%02x\n", virtio_mmio_get_status(base));

    return 0;
}

static void virtio_rng_abort(void)
{
    struct virtio_rng *rng = &gs_virtio_rng;

    // leave the device in a clean, reset state instead of half-configured
    virtio_mmio_set_status(rng->base, VIRTIO_STAT_FAILED);
    virtio_mmio_reset_device(rng->base);

    rng->used_idx = 0;
    rng->avail_idx = 0;
}

int virtio_rng_init(u32 base)
{
    virtio_mmio_init(base);

    if (virtio_mmio_read_reg(base, VIRTIO_MMIO_MAGIC_VALUE) != 0x74726976 ||
        virtio_mmio_read_reg(base, VIRTIO_MMIO_VERSION) != 2 ||
        virtio_mmio_read_reg(base, VIRTIO_MMIO_DEVICE_ID) != 4 ||
        virtio_mmio_read_reg(base, VIRTIO_MMIO_VENDOR_ID) != 0x554d4551) {
        printf("could not find virtio entropy\n");
        return -1;
    }

    gs_virtio_rng.base = base;

    int r = virtio_rng_setup();
    if (r) {
        virtio_rng_abort();
    }
    return r;
}

int virtio_rng_read(u8 *buf, int len)
{
    int qnum = 0;
    struct virtio_rng *rng = &gs_virtio_rng;

    if (!buf || len <= 0 || rng->qsize == 0) {
        return -1;
    }

    int idx = rng->avail_idx++ % rng->vr.size;

    //printf("buf: %p, len: %d\n", buf, len);
    //printf("idx: %d, avail: %d, used_idx: %d, used->idx: %d\n",
    //    idx, rng->vr.avail->idx, rng->used_idx, rng->vr.used->idx);

    // fill descriptor: rng buf
    virtio_vring_fill_desc(rng->vr.desc + idx, (u32)buf, len,
            VRING_DESC_F_WRITE, 0);

    virtio_vring_add_avail(rng->vr.avail, idx, rng->vr.size);
    virtio_mmio_set_notify(rng->base, qnum);

    //disable_irq();
    //printf("virtio_rng_read waiting, b: %p ...\n", buf);
    //enable_irq();
    volatile u16 *pt_used_idx = &rng->used_idx;
    volatile u16 *pt_idx = &rng->vr.used->idx;
    // wait cmd done, with timeout to avoid hanging forever
    u32 start = rdtime();
    while (*pt_used_idx == *pt_idx) {
        if (rdtime() - start > VIRTIO_TIMEOUT_TICKS) {
            // The device may still own the descriptor. Reset it and rebuild
            // the queue so the next call starts from a consistent state.
            printf("virtio_rng_read: timeout, resetting device\n");
            if (virtio_rng_setup()) {
                virtio_rng_abort();
            }
            return -1;
        }
    }
    //printf("virtio_rng_read done, b: %p\n", buf);

    int rlen = rng->vr.used->ring[rng->used_idx % rng->vr.size].len;
    rng->used_idx += 1;
    return rlen;
}
