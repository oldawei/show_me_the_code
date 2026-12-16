#include "riscv.h"
#include "riscv32.h"
#include "aplic.h"
#include "pci.h"
#include "virtio.h"
#include "virtio-ring.h"
#include "virtio-pci.h"
#include "virtio-net.h"
#include "virtio-pci-net.h"
#include "printf/printf.h"
#include <string.h>

static u8 gs_net_rbuf[3*4096] __attribute__((aligned(4096))) = { 0 };
static u8 gs_net_tbuf[3*4096] __attribute__((aligned(4096))) = { 0 };
static virtio_pci_hw_t gs_virtio_net_hw = { 0 };
static struct virtio_net gs_virtio_net = { 0 };
static trap_handler_fn gs_net_msix_handler[] = {
    virtio_pci_net_cfg_isr,
    virtio_pci_net_intr,
    virtio_pci_net_tx_isr,
    NULL };
static u32 gs_net_pci_base = 0;
static int gs_net_probed = 0;

/*
 * Locate the PCI function and map its capability BARs. Runs once; a later
 * *_init() re-arms the cached MSI-X setup instead of re-probing.
 */
static int virtio_pci_net_probe(void)
{
    if (gs_net_probed) {
        return 0;
    }

    u32 pci_base = pci_device_probe(0x1af4, 0x1000);
    if (!pci_base) {
        printf("virtion-net-pci device not found!\n");
        return VIRTIO_E_NO_DEVICE;
    }

    int rc = virtio_pci_read_caps(&gs_virtio_net_hw, pci_base, gs_net_msix_handler,
            sizeof(gs_net_msix_handler) / sizeof(gs_net_msix_handler[0]));
    if (rc) {
        printf("virtio-net-pci: read caps failed: %d\n", rc);
        return rc;
    }
    virtio_pci_print_common_cfg(&gs_virtio_net_hw);

    gs_net_pci_base = pci_base;
    gs_net_probed = 1;
    return 0;
}

/*
 * Bring the device, feature negotiation and both queues back to a working
 * state. Also used by virtio_pci_net_tx() to recover from a timed-out request.
 */
static int virtio_pci_net_setup(void)
{
    virtio_pci_hw_t *hw = &gs_virtio_net_hw;
    struct virtio_net *net = &gs_virtio_net;

    // drop any bookkeeping left over from a previous (possibly wedged) run
    net->features = 0;
    net->tx_done = 0;

    // reset device
    virtio_pci_set_status(hw, 0);

    u32 status = 0;
    // set ACKNOWLEDGE status bit
    status |= VIRTIO_STAT_ACKNOWLEDGE;
    virtio_pci_set_status(hw, status);

    // set DRIVER status bit
    status |= VIRTIO_STAT_DRIVER;
    virtio_pci_set_status(hw, status);

    // negotiate features: build a driver-supported mask (bit indices!) and
    // only accept bits the device actually offers. VIRTIO_NET_F_MTU is not
    // negotiated: the rx buffers are sized for one 1514-byte frame and the
    // driver does not support jumbo frames.
    u64 device_features = virtio_pci_get_device_features(hw);
    printf("device features: 0x%016llx\n", device_features);
    u64 features = (1ULL << VIRTIO_NET_F_MAC) |
                   (1ULL << VIRTIO_NET_F_STATUS) |
                   (1ULL << VIRTIO_F_VERSION_1) |
                   (1ULL << VIRTIO_F_RING_PACKED);
    features &= device_features;
    if (!(features & (1ULL << VIRTIO_F_VERSION_1))) {
        printf("virtio net: VIRTIO_F_VERSION_1 not supported\n");
        return VIRTIO_E_NO_VERSION_1;
    }
    printf("driver features: 0x%016llx\n", features);
    virtio_pci_set_driver_features(hw, features);
    net->features = features;

    // tell device that feature negotiation is complete.
    status |= VIRTIO_STAT_FEATURES_OK;
    virtio_pci_set_status(hw, status);

    // re-read status to ensure FEATURES_OK is set.
    status = virtio_pci_get_status(hw);
    if(!(status & VIRTIO_STAT_FEATURES_OK)) {
        printf("virtio net FEATURES_OK unset");
        return VIRTIO_E_FEATURES;
    }

    // initialize queue 0.
    int qnum = 0;
    int qsize = NET_QSIZE;
    // ensure queue 0 is not in use.
    if (virtio_pci_get_queue_enable(hw, qnum)) {
        printf("virtio net should not be ready");
        return VIRTIO_E_QUEUE_BUSY;
    }

    // check maximum queue size.
    u32 max = virtio_pci_get_queue_size(hw, qnum);
    if(max == 0){
        printf("virtio net has no queue 0");
        return VIRTIO_E_NO_QUEUE;
    }
    if(max < qsize){
        printf("virtio net max queue too short");
        return VIRTIO_E_QUEUE_SHORT;
    }
    printf("queue_0 max size: %d\n", max);
    net->qsize = qsize;

    int packed = (features & (1ULL << VIRTIO_F_RING_PACKED)) != 0;
    int r = virtio_vring_init(&net->rx_vr, gs_net_rbuf, sizeof(gs_net_rbuf), qsize, qnum, packed);
    if (r) {
        printf("virtio_vring_init failed1: %d\n", r);
        return r;
    }

    r = virtio_vring_init(&net->tx_vr, gs_net_tbuf, sizeof(gs_net_tbuf), qsize, qnum + 1, packed);
    if (r) {
        printf("virtio_vring_init failed2: %d\n", r);
        return r;
    }

    for (int i = 0; i < qsize; i++) {
        u16 head = virtio_vring_head(&net->rx_vr);
        struct vring_desc_info d = { (u64)(u32)&net->rx_pkt[head],
                sizeof(struct virtio_net_rxpkt), VRING_DESC_F_WRITE };
        virtio_vring_add(&net->rx_vr, &d, 1, 0);
    }

    // set queue size.
    virtio_pci_set_queue_size(hw, qnum, qsize);
    virtio_pci_set_queue_size(hw, qnum + 1, qsize);
    // enable msix
    virtio_pci_set_config_msix(hw, 0);
    virtio_pci_set_queue_msix(hw, qnum, 1);
    virtio_pci_set_queue_msix(hw, qnum + 1, 2);
    // write physical addresses.
    virtio_pci_set_queue_addr(hw, qnum, &net->rx_vr);
    virtio_pci_set_queue_addr(hw, qnum + 1, &net->tx_vr);
    // queue is ready.
    virtio_pci_set_queue_enable(hw, qnum);
    virtio_pci_set_queue_enable(hw, qnum + 1);

    // tell device we're completely ready.
    status |= VIRTIO_STAT_DRIVER_OK;
    virtio_pci_set_status(hw, status);

    // notify only after DRIVER_OK
    virtio_pci_set_queue_notify(hw, qnum); // rx queue

    virtio_pci_net_cfg();
    return 0;
}

static void virtio_pci_net_abort(void)
{
    struct virtio_net *net = &gs_virtio_net;

    // stop msi-x delivery and leave the device cleanly reset
    pci_msix_close(&gs_virtio_net_hw.msix);
    virtio_pci_set_status(&gs_virtio_net_hw, VIRTIO_STAT_FAILED);
    virtio_pci_set_status(&gs_virtio_net_hw, 0);

    net->features = 0;
    net->tx_done = 0;
    virtio_vring_reset(&net->rx_vr);
    virtio_vring_reset(&net->tx_vr);
}

int virtio_pci_net_init(void)
{
    int was_probed = gs_net_probed;

    int rc = virtio_pci_net_probe();
    if (rc) {
        return rc;
    }

    if (was_probed) {
        // coming back from *_close(): handlers were detached, re-arm them
        virtio_pci_msix_rearm(&gs_virtio_net_hw, gs_net_pci_base, gs_net_msix_handler,
                sizeof(gs_net_msix_handler) / sizeof(gs_net_msix_handler[0]));
    }

    rc = virtio_pci_net_setup();
    if (rc) {
        virtio_pci_net_abort();
    }
    return rc;
}

void virtio_pci_net_cfg(void)
{
    struct virtio_net *net = &gs_virtio_net;
    volatile struct virtio_net_config *cfg = (volatile struct virtio_net_config *)gs_virtio_net_hw.device_cfg;
    struct virtio_net_config sc;
    u32 gen;

    // the device config is optional; without it there is no mac/mtu to show
    if (cfg == NULL) {
        printf("virtio-net-pci: no device config capability\n");
        return;
    }

    // copy the config only when the generation counter stayed stable
    do {
        gen = virtio_pci_get_config_generation(&gs_virtio_net_hw);
        dsb();
        volatile u8 *src = (volatile u8 *)cfg;
        u8 *dst = (u8 *)&sc;
        for (u32 i = 0; i < sizeof(sc); ++i) {
            dst[i] = src[i];
        }
        dsb();
    } while (gen != virtio_pci_get_config_generation(&gs_virtio_net_hw));

    // the other config fields are only valid when their feature is
    // negotiated (MTU, MQ, SPEED_DUPLEX, RSS), which this driver does not
    // negotiate, so reading them would just show stale/garbage values
    printf("mac: %02x:%02x:%02x:%02x:%02x:%02x\n", sc.mac[0], sc.mac[1], sc.mac[2],
            sc.mac[3], sc.mac[4], sc.mac[5]);
    if (net->features & (1ULL << VIRTIO_NET_F_STATUS)) {
        printf("status: %d\n", sc.status);
    }
}

static int virtio_pci_net_tx_submit(u8 *buf, int buf_len, int suppress_irq, int *idx0)
{
    struct virtio_net *net = &gs_virtio_net;

    if (!buf || buf_len <= 0 || buf_len > VIRTIO_NET_PKT_LEN || net->qsize == 0) {
        printf("virtio_pci_net_tx: invalid buffer or device not ready!\n");
        return VIRTIO_E_ERROR;
    }

    u16 head = virtio_vring_head(&net->tx_vr);
    VLOG("tx head: %d\n", head);

    struct vring_desc_info d[2] = {
        { (u64)(u32)&net->tx_hdr[head], sizeof(struct virtio_net_txhdr), 0 },
        { (u64)(u32)buf, (u32)buf_len, 0 },
    };
    virtio_vring_add(&net->tx_vr, d, 2, suppress_irq);
    virtio_pci_set_queue_notify(&gs_virtio_net_hw, 1);

    *idx0 = head;
    return 0;
}

/* Interrupt driven variant: virtio_pci_net_tx_isr() sets tx_done. */
int virtio_pci_net_tx(u8 *buf, int buf_len)
{
    struct virtio_net *net = &gs_virtio_net;
    int idx0;

    net->tx_done = 0;
    if (virtio_pci_net_tx_submit(buf, buf_len, 0, &idx0)) {
        return VIRTIO_E_ERROR;
    }

    // wait cmd done, with timeout to avoid hanging forever
    u32 start = rdtime();
    while (!net->tx_done) {
        if (rdtime() - start > VIRTIO_TIMEOUT_TICKS) {
            // The device may still own the descriptor (and buf). Reset it
            // and rebuild both queues; otherwise tx_used_idx and the used
            // ring fall out of step and the next call reads a stale entry.
            printf("virtio_pci_net_tx: timeout, resetting device\n");
            if (virtio_pci_net_setup()) {
                virtio_pci_net_abort();
            }
            return VIRTIO_E_ERROR;
        }
    }

    u32 id = 0, len = 0;
    if (!virtio_vring_pop_used(&net->tx_vr, &id, &len)) {
        return VIRTIO_E_ERROR;
    }
    if ((int)id != idx0) {
        printf("virtio_pci_net_tx: unexpected id %d (want %d)\n", (int)id, idx0);
        return VIRTIO_E_ERROR;
    }
    return 0;
}

/* Polling variant: spin directly on the used ring. */
int virtio_pci_net_tx_poll(u8 *buf, int buf_len)
{
    struct virtio_net *net = &gs_virtio_net;
    int idx0;

    if (virtio_pci_net_tx_submit(buf, buf_len, 1, &idx0)) {
        return VIRTIO_E_ERROR;
    }

    u32 start = rdtime();
    while (!virtio_vring_used_ready(&net->tx_vr)) {
        if (rdtime() - start > VIRTIO_TIMEOUT_TICKS) {
            printf("virtio_pci_net_tx_poll: timeout, resetting device\n");
            if (virtio_pci_net_setup()) {
                virtio_pci_net_abort();
            }
            return VIRTIO_E_ERROR;
        }
    }

    u32 id = 0, len = 0;
    if (!virtio_vring_pop_used(&net->tx_vr, &id, &len)) {
        return VIRTIO_E_ERROR;
    }
    if ((int)id != idx0) {
        printf("virtio_pci_net_tx_poll: unexpected id %d (want %d)\n", (int)id, idx0);
        return VIRTIO_E_ERROR;
    }
    return 0;
}

int virtio_pci_net_rx(u8 *buf)
{
    int qnum = 0;
    struct virtio_net *net = &gs_virtio_net;
    u32 id = 0, ulen = 0;

    if (!virtio_vring_pop_used(&net->rx_vr, &id, &ulen)) { // not rx pkt
        return 0;
    }
    if (id >= net->rx_vr.size) {
        printf("virtio_pci_net_rx: bad id %d\n", (int)id);
        return 0;
    }
    VLOG("rx id: %d\n", (int)id);

    // VIRTIO 1.0 header is 12 bytes (MRG_RXBUF is not negotiated, so each
    // used entry holds exactly one packet and num_buffers is always 0)
    int rlen = (int)ulen - (int)sizeof(struct virtio_net_txhdr);
    if (rlen < 0) {
        rlen = 0;
    }
    if (rlen > VIRTIO_NET_PKT_LEN) {
        rlen = VIRTIO_NET_PKT_LEN;
    }
    VLOG("rlen: %d\n", rlen);
    memcpy(buf, net->rx_pkt[id].pkt, rlen);

    for (int i = 0; i < rlen; ++i) {
        VLOG("%02x%s", buf[i], ((i + 1) % 16 == 0) ? "\n" : " ");
    }
    VLOG("\n");

    // hand a fresh buffer back to the device
    u16 head = virtio_vring_head(&net->rx_vr);
    struct vring_desc_info d = { (u64)(u32)&net->rx_pkt[head],
            sizeof(struct virtio_net_rxpkt), VRING_DESC_F_WRITE };
    virtio_vring_add(&net->rx_vr, &d, 1, 0);
    virtio_pci_set_queue_notify(&gs_virtio_net_hw, qnum);

    return rlen;
}

int virtio_pci_net_cfg_isr(int irq)
{
    printf("virtio-net cfg: %d\n", irq);
    return 0;
}

int virtio_pci_net_tx_isr(int irq)
{
    struct virtio_net *net = &gs_virtio_net;

    (void)irq;
    (void)virtio_pci_clear_isr(&gs_virtio_net_hw);
    dsb();

    // only wake a waiter when there really is a completed tx entry
    if (virtio_vring_used_ready(&net->tx_vr)) {
        net->tx_done = 1;
    }
    return 0;
}

int virtio_pci_net_intr(int irq)
{
    // keep the packet buffer off the trap stack: 1514 bytes per nested
    // interrupt is a lot for the small boot stack
    static u8 buf[VIRTIO_NET_PKT_LEN];
    struct virtio_net *net = &gs_virtio_net;

    (void)irq;
    (void)virtio_pci_clear_isr(&gs_virtio_net_hw);
    dsb();
    if (virtio_vring_used_ready(&net->tx_vr)) {
        net->tx_done = 1;
    }

    while (virtio_vring_used_ready(&net->rx_vr)) {
        virtio_pci_net_rx(buf);
        // todo: send pkt to tcp/ip stack
    }
    return 0;
}

int virtio_pci_net_close(void)
{
    struct virtio_net *net = &gs_virtio_net;

    /* stop msi-x delivery before resetting the device */
    pci_msix_close(&gs_virtio_net_hw.msix);

    /* Quiesce device */
    virtio_pci_set_status(&gs_virtio_net_hw, VIRTIO_STAT_FAILED);
    // reset device
    virtio_pci_set_status(&gs_virtio_net_hw, 0);

    net->features = 0;
    net->tx_done = 0;
    virtio_vring_reset(&net->rx_vr);
    virtio_vring_reset(&net->tx_vr);

    return 0;
}
