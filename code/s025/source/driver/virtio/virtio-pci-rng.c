#include "riscv.h"
#include "aplic.h"
#include "pci.h"
#include "virtio.h"
#include "virtio-ring.h"
#include "virtio-pci.h"
#include "virtio-rng.h"
#include "virtio-pci-rng.h"
#include "printf/printf.h"
#include <string.h>

static u8 gs_rng_buf[3*4096] __attribute__((aligned(4096))) = { 0 };
static virtio_pci_hw_t gs_virtio_rng_hw = { 0 };
static struct virtio_rng gs_virtio_rng = { 0 };
static trap_handler_fn gs_rng_msix_handler[] = {
    virtio_pci_rng_cfg_isr,
    virtio_pci_rng_intr };
static u32 gs_rng_pci_base = 0;
static int gs_rng_probed = 0;

/*
 * Locate the PCI function and map its capability BARs. Runs once; a later
 * *_init() re-arms the cached MSI-X setup instead of re-probing.
 */
static int virtio_pci_rng_probe(void)
{
    if (gs_rng_probed) {
        return 0;
    }

    u32 pci_base = pci_device_probe(0x1af4, 0x1005);
    if (!pci_base) {
        printf("virtion-rng-pci device not found!\n");
        return VIRTIO_E_NO_DEVICE;
    }

    int rc = virtio_pci_read_caps(&gs_virtio_rng_hw, pci_base, gs_rng_msix_handler,
            sizeof(gs_rng_msix_handler) / sizeof(gs_rng_msix_handler[0]));
    if (rc) {
        printf("virtio-rng-pci: read caps failed: %d\n", rc);
        return rc;
    }
    virtio_pci_print_common_cfg(&gs_virtio_rng_hw);

    gs_rng_pci_base = pci_base;
    gs_rng_probed = 1;
    return 0;
}

/*
 * Bring the device, feature negotiation and queue 0 back to a working state.
 * Also used by virtio_pci_rng_read() to recover from a timed-out request.
 */
static int virtio_pci_rng_setup(void)
{
    virtio_pci_hw_t *hw = &gs_virtio_rng_hw;
    struct virtio_rng *rng = &gs_virtio_rng;

    // drop any bookkeeping left over from a previous (possibly wedged) run
    rng->done = 0;
    rng->irq_count = 0;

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
    // RING_PACKED selects the packed ring layout below when offered.
    u64 device_features = virtio_pci_get_device_features(hw);
    printf("device features: 0x%016llx\n", device_features);
    u64 features = (1ULL << VIRTIO_F_VERSION_1) | (1ULL << VIRTIO_F_RING_PACKED);
    features &= device_features;
    if (!(features & (1ULL << VIRTIO_F_VERSION_1))) {
        printf("virtio rng: VIRTIO_F_VERSION_1 not supported\n");
        return VIRTIO_E_NO_VERSION_1;
    }
    printf("driver features: 0x%016llx\n", features);
    virtio_pci_set_driver_features(hw, features);

    // tell device that feature negotiation is complete.
    status |= VIRTIO_STAT_FEATURES_OK;
    virtio_pci_set_status(hw, status);

    // re-read status to ensure FEATURES_OK is set.
    status = virtio_pci_get_status(hw);
    if(!(status & VIRTIO_STAT_FEATURES_OK)) {
        printf("virtio rng FEATURES_OK unset");
        return VIRTIO_E_FEATURES;
    }

    // initialize queue 0.
    int qnum = 0;
    int qsize = 8; //RNG_QSIZE;
    // ensure queue 0 is not in use.
    if (virtio_pci_get_queue_enable(hw, qnum)) {
        printf("virtio rng should not be ready");
        return VIRTIO_E_QUEUE_BUSY;
    }

    // check maximum queue size.
    u32 max = virtio_pci_get_queue_size(hw, qnum);
    printf("queue_0 max size: %d\n", max);
    if(max == 0){
        printf("virtio rng has no queue 0");
        return VIRTIO_E_NO_QUEUE;
    }
    if(max < qsize){
        printf("virtio rng max queue too short");
        return VIRTIO_E_QUEUE_SHORT;
    }
    rng->qsize = qsize;

    int packed = (features & (1ULL << VIRTIO_F_RING_PACKED)) != 0;
    int r = virtio_vring_init(&rng->vr, gs_rng_buf, sizeof(gs_rng_buf), qsize, qnum, packed);
    if (r) {
        printf("virtio_vring_init failed1: %d\n", r);
        return r;
    }

    // set queue size.
    virtio_pci_set_queue_size(hw, qnum, qsize);
    // enable msix
    virtio_pci_set_config_msix(hw, 0);
    virtio_pci_set_queue_msix(hw, qnum, 1);
    // write physical addresses.
    virtio_pci_set_queue_addr(hw, qnum, &rng->vr);
    // queue is ready.
    virtio_pci_set_queue_enable(hw, qnum);

    // tell device we're completely ready.
    status |= VIRTIO_STAT_DRIVER_OK;
    virtio_pci_set_status(hw, status);

    return 0;
}

static void virtio_pci_rng_abort(void)
{
    struct virtio_rng *rng = &gs_virtio_rng;

    // stop msi-x delivery and leave the device cleanly reset
    pci_msix_close(&gs_virtio_rng_hw.msix);
    virtio_pci_set_status(&gs_virtio_rng_hw, VIRTIO_STAT_FAILED);
    virtio_pci_set_status(&gs_virtio_rng_hw, 0);

    rng->done = 0;
    rng->irq_count = 0;
    virtio_vring_reset(&rng->vr);
}

int virtio_pci_rng_init(void)
{
    int was_probed = gs_rng_probed;

    int rc = virtio_pci_rng_probe();
    if (rc) {
        return rc;
    }

    if (was_probed) {
        // coming back from *_close(): handlers were detached, re-arm them
        virtio_pci_msix_rearm(&gs_virtio_rng_hw, gs_rng_pci_base, gs_rng_msix_handler,
                sizeof(gs_rng_msix_handler) / sizeof(gs_rng_msix_handler[0]));
    }

    rc = virtio_pci_rng_setup();
    if (rc) {
        virtio_pci_rng_abort();
    }
    return rc;
}

static int virtio_pci_rng_submit(u8 *buf, int len, int suppress_irq, int *idx0)
{
    struct virtio_rng *rng = &gs_virtio_rng;

    if (!buf || len <= 0 || rng->qsize == 0) {
        return VIRTIO_E_ERROR;
    }

    u16 head = virtio_vring_head(&rng->vr);
    struct vring_desc_info d = { (u64)(u32)buf, (u32)len, VRING_DESC_F_WRITE };
    virtio_vring_add(&rng->vr, &d, 1, suppress_irq);
    virtio_pci_set_queue_notify(&gs_virtio_rng_hw, 0);

    *idx0 = head;
    return 0;
}

/* Interrupt driven variant: virtio_pci_rng_intr() sets rng->done. */
int virtio_pci_rng_read(u8 *buf, int len)
{
    struct virtio_rng *rng = &gs_virtio_rng;
    int idx0;

    rng->done = 0;
    if (virtio_pci_rng_submit(buf, len, 0, &idx0)) {
        return VIRTIO_E_ERROR;
    }

    // wait cmd done, with timeout to avoid hanging forever
    u32 start = rdtime();
    while (!rng->done) {
        if (rdtime() - start > VIRTIO_TIMEOUT_TICKS) {
            // The device may still own the descriptor. Reset it and rebuild
            // the queue so the next call starts from a consistent state.
            printf("virtio_pci_rng_read: timeout, resetting device\n");
            if (virtio_pci_rng_setup()) {
                virtio_pci_rng_abort();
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
        printf("virtio_pci_rng_read: unexpected id %d (want %d)\n", (int)id, idx0);
        return VIRTIO_E_ERROR;
    }
    return (int)ulen;
}

/* Polling variant: spin directly on the used ring. */
int virtio_pci_rng_read_poll(u8 *buf, int len)
{
    struct virtio_rng *rng = &gs_virtio_rng;
    int idx0;

    if (virtio_pci_rng_submit(buf, len, 1, &idx0)) {
        return VIRTIO_E_ERROR;
    }

    u32 start = rdtime();
    while (!virtio_vring_used_ready(&rng->vr)) {
        if (rdtime() - start > VIRTIO_TIMEOUT_TICKS) {
            printf("virtio_pci_rng_read_poll: timeout, resetting device\n");
            if (virtio_pci_rng_setup()) {
                virtio_pci_rng_abort();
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
        printf("virtio_pci_rng_read_poll: unexpected id %d (want %d)\n", (int)id, idx0);
        return VIRTIO_E_ERROR;
    }
    return (int)ulen;
}

int virtio_pci_rng_cfg_isr(int irq)
{
    (void)irq;
    return 0;
}

int virtio_pci_rng_intr(int irq)
{
    struct virtio_rng *rng = &gs_virtio_rng;

    (void)irq;
    (void)virtio_pci_clear_isr(&gs_virtio_rng_hw);
    dsb();

    // only wake a waiter when there really is a completed request
    if (virtio_vring_used_ready(&rng->vr)) {
        rng->done = 1;
        rng->irq_count += 1;
    }
    return 0;
}

int virtio_pci_rng_close(void)
{
    struct virtio_rng *rng = &gs_virtio_rng;

    /* stop msi-x delivery before resetting the device */
    pci_msix_close(&gs_virtio_rng_hw.msix);

    /* Quiesce device */
    virtio_pci_set_status(&gs_virtio_rng_hw, VIRTIO_STAT_FAILED);
    // reset device
    virtio_pci_set_status(&gs_virtio_rng_hw, 0);

    rng->done = 0;
    rng->irq_count = 0;
    virtio_vring_reset(&rng->vr);

    return 0;
}

u32 virtio_pci_rng_irq_count(void)
{
    return gs_virtio_rng.irq_count;
}
