#include "riscv.h"
#include "riscv32.h"
#include "aplic.h"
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
    rng->done = 0;
    rng->irq_count = 0;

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
    // RING_PACKED selects the packed ring layout below when offered.
    u64 device_features = virtio_mmio_get_host_features(base);
    printf("device features: 0x%016llx\n", device_features);
    u64 features = (1ULL << VIRTIO_F_VERSION_1) | (1ULL << VIRTIO_F_RING_PACKED);
    features &= device_features;
    if (!(features & (1ULL << VIRTIO_F_VERSION_1))) {
        printf("virtio rng: VIRTIO_F_VERSION_1 not supported\n");
        return VIRTIO_E_NO_VERSION_1;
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
        return VIRTIO_E_FEATURES;
    }

    // initialize queue 0.
    int qnum = 0;
    int qsize = RNG_QSIZE;
    // ensure queue 0 is not in use.
    if (virtio_mmio_get_queue_ready(base, qnum)) {
        printf("virtio entropy should not be ready");
        return VIRTIO_E_QUEUE_BUSY;
    }

    // check maximum queue size.
    u32 max = virtio_mmio_get_queue_size(base, qnum);
    if(max == 0){
        printf("virtio entropy has no queue 0");
        return VIRTIO_E_NO_QUEUE;
    }
    if(max < qsize){
        printf("virtio entropy max queue too short");
        return VIRTIO_E_QUEUE_SHORT;
    }
    printf("queue_0 max size: %d\n", max);
    rng->qsize = qsize;

    int packed = (features & (1ULL << VIRTIO_F_RING_PACKED)) != 0;
    int r = virtio_vring_init(&rng->vr, gs_rng_buf, sizeof(gs_rng_buf), qsize, qnum, packed);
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

    rng->done = 0;
    set_ext_handler(virtio_rng_intr, APLIC_VIRTIO0_IRQ);
    aplic_enable(APLIC_VIRTIO0_IRQ);

    printf("status:0x%02x\n", virtio_mmio_get_status(base));

    return 0;
}

static void virtio_rng_abort(void)
{
    struct virtio_rng *rng = &gs_virtio_rng;

    // leave the device in a clean, reset state instead of half-configured
    aplic_disable(APLIC_VIRTIO0_IRQ);
    set_ext_handler(NULL, APLIC_VIRTIO0_IRQ);

    virtio_mmio_set_status(rng->base, VIRTIO_STAT_FAILED);
    virtio_mmio_reset_device(rng->base);

    rng->done = 0;
    rng->irq_count = 0;
    virtio_vring_reset(&rng->vr);
}

int virtio_rng_init(u32 base)
{
    virtio_mmio_init(base);

    if (virtio_mmio_read_reg(base, VIRTIO_MMIO_MAGIC_VALUE) != 0x74726976 ||
        virtio_mmio_read_reg(base, VIRTIO_MMIO_VERSION) != 2 ||
        virtio_mmio_read_reg(base, VIRTIO_MMIO_DEVICE_ID) != 4 ||
        virtio_mmio_read_reg(base, VIRTIO_MMIO_VENDOR_ID) != 0x554d4551) {
        printf("could not find virtio entropy\n");
        return VIRTIO_E_NO_DEVICE;
    }

    gs_virtio_rng.base = base;

    int r = virtio_rng_setup();
    if (r) {
        virtio_rng_abort();
    }
    return r;
}

/*
 * Submit one buffer to the device; completion is handled by the caller so
 * the interrupt and polling variants can share the submission path.
 */
static int virtio_rng_submit(u8 *buf, int len, int suppress_irq, int *idx0)
{
    struct virtio_rng *rng = &gs_virtio_rng;

    if (!buf || len <= 0 || rng->qsize == 0) {
        return VIRTIO_E_ERROR;
    }

    u16 head = virtio_vring_head(&rng->vr);
    struct vring_desc_info d = { (u64)(u32)buf, (u32)len, VRING_DESC_F_WRITE };
    virtio_vring_add(&rng->vr, &d, 1, suppress_irq);
    virtio_mmio_set_notify(rng->base, 0);

    *idx0 = head;
    return 0;
}

/*
 * Interrupt driven variant: virtio_rng_intr() acknowledges the device and
 * sets rng->done, the reader then reaps the used entry.
 */
int virtio_rng_read(u8 *buf, int len)
{
    struct virtio_rng *rng = &gs_virtio_rng;
    int idx0;

    rng->done = 0;
    if (virtio_rng_submit(buf, len, 0, &idx0)) {
        return VIRTIO_E_ERROR;
    }

    // wait cmd done, with timeout to avoid hanging forever
    u32 start = rdtime();
    while (!rng->done) {
        if (rdtime() - start > VIRTIO_TIMEOUT_TICKS) {
            // The device may still own the descriptor. Reset it and rebuild
            // the queue so the next call starts from a consistent state.
            printf("virtio_rng_read: timeout, resetting device\n");
            if (virtio_rng_setup()) {
                virtio_rng_abort();
            }
            return VIRTIO_E_ERROR;
        }
    }

    dsb();
    u32 id = 0, ulen = 0;
    if (!virtio_vring_pop_used(&rng->vr, &id, &ulen)) {
        return VIRTIO_E_ERROR;
    }
    if ((int)id != idx0) {
        printf("virtio_rng_read: unexpected id %d (want %d)\n", (int)id, idx0);
        return VIRTIO_E_ERROR;
    }
    return (int)ulen;
}

/*
 * Polling variant: spin directly on the used ring. The ISR only sets
 * rng->done and never touches used_idx, so both variants can coexist.
 */
int virtio_rng_read_poll(u8 *buf, int len)
{
    struct virtio_rng *rng = &gs_virtio_rng;
    int idx0;

    if (virtio_rng_submit(buf, len, 1, &idx0)) {
        return VIRTIO_E_ERROR;
    }

    u32 start = rdtime();
    while (!virtio_vring_used_ready(&rng->vr)) {
        if (rdtime() - start > VIRTIO_TIMEOUT_TICKS) {
            printf("virtio_rng_read_poll: timeout, resetting device\n");
            if (virtio_rng_setup()) {
                virtio_rng_abort();
            }
            return VIRTIO_E_ERROR;
        }
    }

    dsb();
    u32 id = 0, ulen = 0;
    if (!virtio_vring_pop_used(&rng->vr, &id, &ulen)) {
        return VIRTIO_E_ERROR;
    }
    if ((int)id != idx0) {
        printf("virtio_rng_read_poll: unexpected id %d (want %d)\n", (int)id, idx0);
        return VIRTIO_E_ERROR;
    }
    return (int)ulen;
}

int virtio_rng_intr(int irq)
{
    struct virtio_rng *rng = &gs_virtio_rng;

    (void)irq;
    virtio_mmio_set_ack(rng->base);
    dsb();

    // only wake a waiter when there really is a completed request
    if (virtio_vring_used_ready(&rng->vr)) {
        rng->done = 1;
        rng->irq_count += 1;
    }
    return 0;
}

u32 virtio_rng_irq_count(void)
{
    return gs_virtio_rng.irq_count;
}
