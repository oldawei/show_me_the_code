#include "riscv.h"
#include "aplic.h"
#include "virtio.h"
#include "virtio-ring.h"
#include "virtio-mmio.h"
#include "virtio-blk.h"
#include "printf/printf.h"

static u8 gs_blk_buf[3*4096] __attribute__((aligned(4096))) = { 0 };
static struct virtio_blk gs_virtio_blk = { 0 };

int virtio_blk_init(u32 base)
{
    virtio_mmio_init(base);

    if (virtio_mmio_read_reg(VIRTIO_MMIO_MAGIC_VALUE) != 0x74726976 ||
        virtio_mmio_read_reg(VIRTIO_MMIO_VERSION) != 2 ||
        virtio_mmio_read_reg(VIRTIO_MMIO_DEVICE_ID) != 2 ||
        virtio_mmio_read_reg(VIRTIO_MMIO_VENDOR_ID) != 0x554d4551) {
        printf("could not find virtio blk\n");
        return -1;
    }

    // reset device
    virtio_mmio_reset_device();

    u32 status = 0;
    // set ACKNOWLEDGE status bit
    status |= VIRTIO_STAT_ACKNOWLEDGE;
    virtio_mmio_set_status(status);

    // set DRIVER status bit
    status |= VIRTIO_STAT_DRIVER;
    virtio_mmio_set_status(status);

    // negotiate features: only accept what this driver actually implements.
    // The driver implements basic read/write only, so VIRTIO_F_VERSION_1 is
    // the sole feature it can safely acknowledge.
    u64 device_features = virtio_mmio_get_host_features();
    printf("device features: 0x%016llx\n", device_features);
    u64 features = (1ULL << VIRTIO_F_VERSION_1);
    features &= device_features;
    if (!(features & (1ULL << VIRTIO_F_VERSION_1))) {
        printf("virtio blk: VIRTIO_F_VERSION_1 not supported\n");
        return -6;
    }
    printf("driver features: 0x%016llx\n", features);
    virtio_mmio_set_guest_features(features);

    // tell device that feature negotiation is complete.
    status |= VIRTIO_STAT_FEATURES_OK;
    virtio_mmio_set_status(status);

    // re-read status to ensure FEATURES_OK is set.
    status = virtio_mmio_get_status();
    if(!(status & VIRTIO_STAT_FEATURES_OK)) {
        printf("virtio disk FEATURES_OK unset");
        return -2;
    }

    // initialize queue 0.
    int qnum = 0;
    int qsize = BLK_QSIZE;
    // ensure queue 0 is not in use.
    if (virtio_mmio_get_queue_ready(qnum)) {
        printf("virtio disk should not be ready");
        return -3;
    }

    // check maximum queue size.
    u32 max = virtio_mmio_get_queue_size(qnum);
    if(max == 0){
        printf("virtio disk has no queue 0");
        return -4;
    }
    if(max < qsize){
        printf("virtio disk max queue too short");
        return -5;
    }
    printf("queue_0 max size: %d\n", max);
    gs_virtio_blk.qsize = qsize;

    int r = virtio_vring_init(&gs_virtio_blk.vr, gs_blk_buf, sizeof(gs_blk_buf), qsize, qnum);
    if (r) {
        printf("virtio_vring_init failed: %d\n", r);
        return r;
    }

    // set queue size.
    virtio_mmio_set_queue_size(qnum, qsize);
    // write physical addresses.
    virtio_mmio_set_queue_addr(qnum, &gs_virtio_blk.vr);
    // queue is ready.
    virtio_mmio_set_queue_ready(qnum);

    // tell device we're completely ready.
    status |= VIRTIO_STAT_DRIVER_OK;
    virtio_mmio_set_status(status);

    virtio_blk_cfg(base + VIRTIO_MMIO_CONFIG);
    aplic_enable(APLIC_VIRTIO1_IRQ);
    return 0;
}

void virtio_blk_cfg(u32 cfg_addr)
{
    volatile struct virtio_blk_cfg *cfg = (volatile struct virtio_blk_cfg *)cfg_addr;

    gs_virtio_blk.capacity = cfg->capacity;
    printf("capacity: %lld\n", cfg->capacity);
    printf("size_max: %d\n", cfg->size_max);
    printf("seg_max: %d\n", cfg->seg_max);
    printf("geometry.cylinders: %d\n", cfg->geometry.cylinders);
    printf("geometry.heads: %d\n", cfg->geometry.heads);
    printf("geometry.sectors: %d\n", cfg->geometry.sectors);
    printf("blk_size: %d\n", cfg->blk_size);
}

void virtio_blk_rw(struct blk_buf *b)
{
    int idx[3];
    int qnum = 0;
    struct virtio_blk *blk = &gs_virtio_blk;
    u64 sector = (u64)b->addr / SECTOR_SZIE;
    u64 sector_end = ((u64)b->addr + b->data_len) / SECTOR_SZIE;

    // reject unaligned / empty requests and out-of-range accesses
    if ((b->addr % SECTOR_SZIE) || (b->data_len == 0) ||
        (b->data_len % SECTOR_SZIE) || (sector_end > blk->capacity)) {
        printf("virtio_blk_rw: invalid addr/len!\n");
        return;
    }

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

    // set blk flag
    b->flag = 1;
    blk->info[idx[0]] = b;

    virtio_vring_add_avail(blk->vr.avail, idx[0], blk->vr.size);
    virtio_mmio_set_notify(qnum);

    //disable_irq();
    //printf("virtio_blk_rw waiting, b: %p ...\n", b);
    //enable_irq();
    volatile u16 *pflag = &b->flag;
    // wait cmd done, with timeout to avoid hanging forever
    u32 start = rdtime();
    while (*pflag == 1) {
        if (rdtime() - start > VIRTIO_TIMEOUT_TICKS) {
            printf("virtio_blk_rw: timeout\n");
            break;
        }
    }
    blk->info[idx[0]] = NULL;
    //printf("virtio_blk_rw done, b->flag: %d\n", b->flag);
}

void virtio_blk_intr(void)
{
    struct virtio_blk *blk = &gs_virtio_blk;

    //printf("virtio_blk_intr, used_idx %d, used->idx %d\n", blk->used_idx, blk->vr.used->idx);
    virtio_mmio_set_ack();

    // the device increments disk.used->idx when it
    // adds an entry to the used ring.
    dsb();
    while (blk->used_idx != blk->vr.used->idx) {
        int id = blk->vr.used->ring[blk->used_idx % blk->vr.size].id;
        //printf("virtio_blk_intr id: %d, status: 0x%02x\n", id, blk->status[id]);
        if (blk->status[id] != 0) {
            printf("virtio_blk_intr status: %d\n", blk->status[id]);
        }

        struct blk_buf *b = blk->info[id];
        //printf("virtio_blk_intr b: %p\n", b);
        b->flag = 0;   // blk is done
        blk->used_idx += 1;
        dsb();
        //printf("virtio_blk_intr b->flag: %d\n", b->flag);
    }
}