#include "riscv.h"
#include "riscv32.h"
#include "aplic.h"
#include "virtio.h"
#include "virtio-ring.h"
#include "virtio-mmio.h"
#include "virtio-net.h"
#include "printf/printf.h"
#include <string.h>

static u8 gs_net_rbuf[3*4096] __attribute__((aligned(4096))) = { 0 };
static u8 gs_net_tbuf[3*4096] __attribute__((aligned(4096))) = { 0 };
static struct virtio_net gs_virtio_net = { 0 };

/*
 * Bring the transport, feature negotiation and both queues back to a working
 * state. Called both from virtio_net_init() and, after a device reset, from
 * virtio_net_tx() when a request times out.
 */
static int virtio_net_setup(void)
{
    struct virtio_net *net = &gs_virtio_net;
    u32 base = net->base;

    // drop any bookkeeping left over from a previous (possibly wedged) run
    net->features = 0;
    net->tx_done = 0;
    net->rx_used_idx = 0;
    net->rx_avail_idx = 0;
    net->tx_used_idx = 0;
    net->tx_avail_idx = 0;

    // reset device
    virtio_mmio_reset_device(base);

    u32 status = 0;
    // set ACKNOWLEDGE status bit
    status |= VIRTIO_STAT_ACKNOWLEDGE;
    virtio_mmio_set_status(base, status);

    // set DRIVER status bit
    status |= VIRTIO_STAT_DRIVER;
    virtio_mmio_set_status(base, status);

    // negotiate features: build a driver-supported mask (bit indices!) and
    // only accept bits the device actually offers. VIRTIO_NET_F_MTU is not
    // negotiated: the rx buffers are sized for one 1514-byte frame and the
    // driver does not support jumbo frames.
    u64 device_features = virtio_mmio_get_host_features(base);
    printf("device features: 0x%016llx\n", device_features);
    u64 features = (1ULL << VIRTIO_NET_F_MAC) |
                   (1ULL << VIRTIO_NET_F_STATUS) |
                   (1ULL << VIRTIO_F_VERSION_1);
    features &= device_features;
    if (!(features & (1ULL << VIRTIO_F_VERSION_1))) {
        printf("virtio net: VIRTIO_F_VERSION_1 not supported\n");
        return VIRTIO_E_NO_VERSION_1;
    }
    printf("driver features: 0x%016llx\n", features);
    virtio_mmio_set_guest_features(base, features);
    net->features = features;

    // tell device that feature negotiation is complete.
    status |= VIRTIO_STAT_FEATURES_OK;
    virtio_mmio_set_status(base, status);

    // re-read status to ensure FEATURES_OK is set.
    status = virtio_mmio_get_status(base);
    if(!(status & VIRTIO_STAT_FEATURES_OK)) {
        printf("virtio net FEATURES_OK unset");
        return VIRTIO_E_FEATURES;
    }

    // initialize queue 0.
    int qnum = 0;
    int qsize = NET_QSIZE;
    // ensure queue 0 is not in use.
    if (virtio_mmio_get_queue_ready(base, qnum)) {
        printf("virtio net should not be ready");
        return VIRTIO_E_QUEUE_BUSY;
    }

    // check maximum queue size.
    u32 max = virtio_mmio_get_queue_size(base, qnum);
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

    int r = virtio_vring_init(&net->rx_vr, gs_net_rbuf, sizeof(gs_net_rbuf), qsize, qnum);
    if (r) {
        printf("virtio_vring_init failed1: %d\n", r);
        return r;
    }

    r = virtio_vring_init(&net->tx_vr, gs_net_tbuf, sizeof(gs_net_tbuf), qsize, qnum + 1);
    if (r) {
        printf("virtio_vring_init failed2: %d\n", r);
        return r;
    }

    for (int i = 0; i < qsize; i++) {
        virtio_vring_fill_desc(net->rx_vr.desc + i, (u32)&net->rx_pkt[i],
                sizeof(struct virtio_net_rxpkt), VRING_DESC_F_WRITE, 0);
        virtio_vring_add_avail(net->rx_vr.avail, i, qsize);
    }

    // set queue size.
    virtio_mmio_set_queue_size(base, qnum, qsize);
    virtio_mmio_set_queue_size(base, qnum + 1, qsize);
    // write physical addresses.
    virtio_mmio_set_queue_addr(base, qnum, &net->rx_vr);
    virtio_mmio_set_queue_addr(base, qnum + 1, &net->tx_vr);
    // queue is ready.
    virtio_mmio_set_queue_ready(base, qnum);
    virtio_mmio_set_queue_ready(base, qnum + 1);

    // tell device we're completely ready.
    status |= VIRTIO_STAT_DRIVER_OK;
    virtio_mmio_set_status(base, status);

    // notify only after DRIVER_OK
    virtio_mmio_set_notify(base, qnum); // rx queue

    virtio_net_cfg(base);
    set_ext_handler(virtio_net_intr, APLIC_VIRTIO2_IRQ);
    aplic_enable(APLIC_VIRTIO2_IRQ);
    return 0;
}

static void virtio_net_abort(void)
{
    struct virtio_net *net = &gs_virtio_net;

    // leave the device in a clean, reset state instead of half-configured
    aplic_disable(APLIC_VIRTIO2_IRQ);
    set_ext_handler(NULL, APLIC_VIRTIO2_IRQ);

    virtio_mmio_set_status(net->base, VIRTIO_STAT_FAILED);
    virtio_mmio_reset_device(net->base);

    net->features = 0;
    net->tx_done = 0;
    net->rx_used_idx = 0;
    net->rx_avail_idx = 0;
    net->tx_used_idx = 0;
    net->tx_avail_idx = 0;
}

int virtio_net_init(u32 base)
{
    virtio_mmio_init(base);

    if (virtio_mmio_read_reg(base, VIRTIO_MMIO_MAGIC_VALUE) != 0x74726976 ||
        virtio_mmio_read_reg(base, VIRTIO_MMIO_VERSION) != 2 ||
        virtio_mmio_read_reg(base, VIRTIO_MMIO_DEVICE_ID) != 1 ||
        virtio_mmio_read_reg(base, VIRTIO_MMIO_VENDOR_ID) != 0x554d4551) {
        printf("could not find virtio net\n");
        printf("0x%08x\n", virtio_mmio_read_reg(base, VIRTIO_MMIO_MAGIC_VALUE));
        printf("0x%08x\n", virtio_mmio_read_reg(base, VIRTIO_MMIO_VERSION));
        printf("0x%08x\n", virtio_mmio_read_reg(base, VIRTIO_MMIO_DEVICE_ID));
        printf("0x%08x\n", virtio_mmio_read_reg(base, VIRTIO_MMIO_VENDOR_ID));
        return VIRTIO_E_NO_DEVICE;
    }

    gs_virtio_net.base = base;

    int r = virtio_net_setup();
    if (r) {
        virtio_net_abort();
    }
    return r;
}

void virtio_net_cfg(u32 base)
{
    struct virtio_net *net = &gs_virtio_net;
    volatile struct virtio_net_config *cfg =
            (volatile struct virtio_net_config *)(base + VIRTIO_MMIO_CONFIG);
    struct virtio_net_config sc;
    u32 gen;

    // The device may update its config space at any time; copy it only when
    // the generation counter stayed stable across the read.
    do {
        gen = virtio_mmio_read_reg(base, VIRTIO_MMIO_CONFIG_GENERATION);
        dsb();
        volatile u8 *src = (volatile u8 *)cfg;
        u8 *dst = (u8 *)&sc;
        for (u32 i = 0; i < sizeof(sc); ++i) {
            dst[i] = src[i];
        }
        dsb();
    } while (gen != virtio_mmio_read_reg(base, VIRTIO_MMIO_CONFIG_GENERATION));

    // the other config fields are only valid when their feature is
    // negotiated (MTU, MQ, SPEED_DUPLEX, RSS), which this driver does not
    // negotiate, so reading them would just show stale/garbage values
    printf("mac: %02x:%02x:%02x:%02x:%02x:%02x\n", sc.mac[0], sc.mac[1], sc.mac[2],
            sc.mac[3], sc.mac[4], sc.mac[5]);
    if (net->features & (1ULL << VIRTIO_NET_F_STATUS)) {
        printf("status: %d\n", sc.status);
    }
}

/*
 * Submit one frame on the tx queue; completion is handled by the caller so
 * the interrupt and polling variants can share the submission path.
 */
static int virtio_net_tx_submit(u8 *buf, int buf_len, int suppress_irq, int *idx0)
{
    int idx[2];
    struct virtio_net *net = &gs_virtio_net;

    if (!buf || buf_len <= 0 || buf_len > VIRTIO_NET_PKT_LEN || net->qsize == 0) {
        printf("virtio_net_tx: invalid buffer or device not ready!\n");
        return VIRTIO_E_ERROR;
    }

    // polling reaps the used entry itself, so tell the device to stay quiet
    virtio_vring_set_interrupt(&net->tx_vr, !suppress_irq);

    idx[0] = net->tx_avail_idx++ % net->tx_vr.size;
    idx[1] = net->tx_avail_idx++ % net->tx_vr.size;

    VLOG("tx idx: %d, %d\n", idx[0], idx[1]);

    // fill descriptor: net hdr
    virtio_vring_fill_desc(net->tx_vr.desc + idx[0], (u32)&net->tx_hdr[idx[0]],
            sizeof(struct virtio_net_txhdr), VRING_DESC_F_NEXT, idx[1]);

    // fill descriptor: net pkt
    virtio_vring_fill_desc(net->tx_vr.desc + idx[1], (u32)buf, buf_len,
            0, 0);

    virtio_vring_add_avail(net->tx_vr.avail, idx[0], net->tx_vr.size);
    virtio_mmio_set_notify(net->base, 1);

    *idx0 = idx[0];
    return 0;
}

/*
 * Interrupt driven variant: virtio_net_intr() sets tx_done when the tx
 * queue has a completed entry.
 */
int virtio_net_tx(u8 *buf, int buf_len)
{
    struct virtio_net *net = &gs_virtio_net;
    int idx0;

    net->tx_done = 0;
    if (virtio_net_tx_submit(buf, buf_len, 0, &idx0)) {
        return VIRTIO_E_ERROR;
    }

    // wait cmd done, with timeout to avoid hanging forever
    u32 start = rdtime();
    while (!net->tx_done) {
        if (rdtime() - start > VIRTIO_TIMEOUT_TICKS) {
            // The device may still own the descriptor (and buf). Reset it
            // and rebuild both queues; otherwise tx_used_idx and the used
            // ring fall out of step and the next call reads a stale entry.
            printf("virtio_net_tx: timeout, resetting device\n");
            if (virtio_net_setup()) {
                virtio_net_abort();
            }
            return VIRTIO_E_ERROR;
        }
    }

    dsb();
    // consume the used entry; for TX the device reports a zero length
    net->tx_used_idx += 1;
    return 0;
}

/*
 * Polling variant: spin directly on the used ring. The ISR only sets
 * tx_done and never touches tx_used_idx, so both variants can coexist.
 */
int virtio_net_tx_poll(u8 *buf, int buf_len)
{
    struct virtio_net *net = &gs_virtio_net;
    int idx0;

    if (virtio_net_tx_submit(buf, buf_len, 1, &idx0)) {
        return VIRTIO_E_ERROR;
    }

    // the device writes used->idx behind our back: force a re-read
    volatile u16 *pusr_idx = &net->tx_vr.used->idx;

    u32 start = rdtime();
    while (net->tx_used_idx == *pusr_idx) {
        if (rdtime() - start > VIRTIO_TIMEOUT_TICKS) {
            printf("virtio_net_tx_poll: timeout, resetting device\n");
            if (virtio_net_setup()) {
                virtio_net_abort();
            }
            return VIRTIO_E_ERROR;
        }
    }

    dsb();
    net->tx_used_idx += 1;
    return 0;
}

int virtio_net_rx(u8 *buf)
{
    int qnum = 0;
    struct virtio_net *net = &gs_virtio_net;

    //volatile u16 *pt_used_idx = &net->rx_used_idx;
    //volatile u16 *pt_idx = &net->rx_vr.used->idx;
    //printf("rx_used_idx: %d\n", net->rx_used_idx);
    //printf("rx_vr.used->idx: %d\n", net->rx_vr.used->idx);
    // wait cmd done
    //while (*pt_used_idx == *pt_idx)
    //    ;

    if (net->rx_used_idx == net->rx_vr.used->idx) { // not rx pkt
        return 0;
    }

    //printf("virtio_rng_read done, b: %p\n", buf);
    int nn = net->rx_used_idx % net->rx_vr.size;
    net->rx_used_idx += 1;
    VLOG("rx idx: %d\n", nn);

    int idx = net->rx_vr.used->ring[nn].id;
    if (idx < 0 || idx >= (int)net->rx_vr.size) {
        printf("virtio_net_rx: bad id %d\n", idx);
        return 0;
    }
    // VIRTIO 1.0 header is 12 bytes (MRG_RXBUF is not negotiated, so each
    // used entry holds exactly one packet and num_buffers is always 0)
    int rlen = (int)net->rx_vr.used->ring[nn].len - (int)sizeof(struct virtio_net_txhdr);
    if (rlen < 0) {
        rlen = 0;
    }
    if (rlen > VIRTIO_NET_PKT_LEN) {
        rlen = VIRTIO_NET_PKT_LEN;
    }
    VLOG("rlen: %d\n", rlen);
    memcpy(buf, net->rx_pkt[idx].pkt, rlen);

    for (int i = 0; i < rlen; ++i) {
        VLOG("%02x%s", buf[i], ((i + 1) % 16 == 0) ? "\n" : " ");
    }
    VLOG("\n");

    virtio_vring_add_avail(net->rx_vr.avail, idx, net->rx_vr.size);
    virtio_mmio_set_notify(net->base, qnum);

    return rlen;
}

int virtio_net_intr(int irq)
{
    // keep the packet buffer off the trap stack: 1514 bytes per nested
    // interrupt is a lot for the small boot stack
    static u8 buf[VIRTIO_NET_PKT_LEN];
    struct virtio_net *net = &gs_virtio_net;

    (void)irq;
    virtio_mmio_set_ack(net->base);

    // the same interrupt line covers both queues: wake a tx waiter if the
    // tx queue has a completed entry
    dsb();
    if (net->tx_used_idx != net->tx_vr.used->idx) {
        net->tx_done = 1;
    }

    while (net->rx_used_idx != net->rx_vr.used->idx) {
        virtio_net_rx(buf);
        // todo: send pkt to tcp/ip stack
    }

    return 0;
}

int virtio_net_close(void)
{
    struct virtio_net *net = &gs_virtio_net;

    /* stop interrupts before tearing the queues down */
    aplic_disable(APLIC_VIRTIO2_IRQ);
    set_ext_handler(NULL, APLIC_VIRTIO2_IRQ);

    /* Quiesce device */
    virtio_mmio_set_status(net->base, VIRTIO_STAT_FAILED);
    // reset device
    virtio_mmio_reset_device(net->base);

    net->features = 0;
    net->tx_done = 0;
    net->rx_used_idx = 0;
    net->rx_avail_idx = 0;
    net->tx_used_idx = 0;
    net->tx_avail_idx = 0;

    return 0;
}
