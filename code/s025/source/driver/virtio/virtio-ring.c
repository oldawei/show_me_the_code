#include "riscv.h"
#include "virtio.h"
#include "virtio-ring.h"
#include "printf/printf.h"

/* Parts of the virtqueue are aligned on a 4096 byte page boundary */
#define VQ_ALIGN(addr)	((((u32)addr) + 0xfff) & ~0xfff)


/**
 * Calculate ring size according to queue size number
 */
u32 virtio_vring_size(u32 qsize)
{
	u32 size;

	size = VQ_ALIGN(qsize * sizeof(struct vring_desc)); // 4k aligned
	size += VQ_ALIGN(sizeof(struct vring_avail) + (qsize * sizeof(u16))); // 4k aligned
	size += VQ_ALIGN(sizeof(struct vring_used)
						+ (qsize * sizeof(struct vring_used_elem))); // 4k aligned
	return size;
}

int virtio_vring_init(struct vring *vr, u8 *buf, u32 buf_len, u32 qsize, int qid)
{
    // the ring indexing and the used-ring layout assume a power-of-two size
    if (!vr || !buf) {
        return VIRTIO_E_ERROR;
    }
    if (qsize == 0 || (qsize & (qsize - 1)) != 0) {
        return VIRTIO_E_ERROR;
    }

    u32 vr_size = virtio_vring_size(qsize);
    if (vr_size > buf_len) { // buf is small
        return VIRTIO_E_ERROR;
    }

	VLOG("buf: %p, len: %d, qsize: %d\n", buf, buf_len, qsize);

	vr->size = qsize;
	vr->qid = qid;
	vr->desc = (struct vring_desc *)VQ_ALIGN(buf);
	VLOG("vr->desc: %p\n", vr->desc);
	vr->avail = (struct vring_avail *)VQ_ALIGN(buf + qsize * sizeof(struct vring_desc));
	VLOG("vr->avail: %p\n", vr->avail);
	vr->used = (struct vring_used *)VQ_ALIGN(&vr->avail->ring[qsize]);
	VLOG("vr->used: %p\n", vr->used);

	// start from an empty ring: a previous use of this buffer (e.g. after a
	// device reset + re-init following a timeout) may have left stale
	// indices behind, which would make the first completion get lost.
	vr->avail->flags = 0;
	vr->avail->idx = 0;
	vr->used->flags = 0;
	vr->used->idx = 0;
	dsb();

    u8 *pt = (u8 *)(&vr->used->ring[qsize].len) + 4;
    if (pt > (buf + buf_len)) { // buf overflow
        return VIRTIO_E_ERROR;
    }

    return 0;
}

void virtio_vring_fill_desc(struct vring_desc *desc, u64 addr, u32 len, u16 flags, u16 next)
{
	volatile struct vring_desc *pt = (volatile struct vring_desc *)desc;
	pt->addr = addr;
	pt->len = len;
	pt->flags = flags;
	pt->next = next;
	dsb();
}

void virtio_vring_add_avail(struct vring_avail *avail, u16 idx, u32 qsize)
{
	volatile struct vring_avail *pt = (volatile struct vring_avail *)avail;
	pt->ring[pt->idx % qsize] = idx;
    dsb();
    // tell the device another avail ring entry is available.
    pt->idx += 1; // not % NUM ...
	dsb();
}

void virtio_vring_set_interrupt(struct vring *vr, int enable)
{
    volatile struct vring_avail *avail = (volatile struct vring_avail *)vr->avail;

    if (enable) {
        avail->flags &= ~VRING_AVAIL_F_NO_INTERRUPT;
    } else {
        avail->flags |= VRING_AVAIL_F_NO_INTERRUPT;
    }
    // the device must see the new flags before it looks at the new index
    dsb();
}
