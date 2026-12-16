#include "riscv.h"
#include "virtio.h"
#include "virtio-ring.h"
#include "printf/printf.h"

/* Parts of the virtqueue are aligned on a 4096 byte page boundary */
#define VQ_ALIGN(addr)	((((u32)(addr)) + 0xfff) & ~0xfff)


/**
 * Calculate ring size according to queue size number and layout
 */
u32 virtio_vring_size(u32 qsize, int packed)
{
	u32 size;

	if (packed) {
		size = VQ_ALIGN(qsize * sizeof(struct vring_packed_desc));
		size += VQ_ALIGN(sizeof(struct vring_packed_desc_event));
		size += VQ_ALIGN(sizeof(struct vring_packed_desc_event));
		return size;
	}

	size = VQ_ALIGN(qsize * sizeof(struct vring_desc)); // 4k aligned
	size += VQ_ALIGN(sizeof(struct vring_avail) + (qsize * sizeof(u16))); // 4k aligned
	size += VQ_ALIGN(sizeof(struct vring_used)
						+ (qsize * sizeof(struct vring_used_elem))); // 4k aligned
	return size;
}

void virtio_vring_reset(struct vring *vr)
{
    vr->avail_idx = 0;
    vr->used_idx = 0;
    vr->p_next_avail = 0;
    vr->p_last_used = 0;
    vr->p_avail_wrap = 1;
    vr->p_used_wrap = 1;
    vr->p_chain_len = 0;
}

int virtio_vring_init(struct vring *vr, u8 *buf, u32 buf_len, u32 qsize, int qid, int packed)
{
    // the ring indexing and the used-ring layout assume a power-of-two size
    if (!vr || !buf) {
        return VIRTIO_E_ERROR;
    }
    if (qsize == 0 || (qsize & (qsize - 1)) != 0) {
        return VIRTIO_E_ERROR;
    }

    u32 vr_size = virtio_vring_size(qsize, packed);
    if (vr_size > buf_len) { // buf is small
        return VIRTIO_E_ERROR;
    }

	VLOG("buf: %p, len: %d, qsize: %d, packed: %d\n", buf, buf_len, qsize, packed);

	vr->size = qsize;
	vr->qid = qid;
	vr->packed = packed;

    if (packed) {
        vr->desc = NULL;
        vr->avail = NULL;
        vr->used = NULL;

        vr->pdesc = (struct vring_packed_desc *)VQ_ALIGN(buf);
        vr->driver_event = (struct vring_packed_desc_event *)
                VQ_ALIGN((u8 *)vr->pdesc + qsize * sizeof(struct vring_packed_desc));
        vr->device_event = (struct vring_packed_desc_event *)
                VQ_ALIGN((u8 *)vr->driver_event + sizeof(struct vring_packed_desc_event));

        // start from an empty ring: no descriptor is available for wrap 1
        for (u32 i = 0; i < qsize; ++i) {
            vr->pdesc[i].addr = 0;
            vr->pdesc[i].len = 0;
            vr->pdesc[i].id = 0;
            vr->pdesc[i].flags = 0;
        }
        vr->driver_event->off_wrap = 0;
        vr->driver_event->flags = VRING_PACKED_EVENT_FLAG_ENABLE;
        vr->device_event->off_wrap = 0;
        vr->device_event->flags = 0;

        VLOG("vr->pdesc: %p\n", vr->pdesc);
        VLOG("vr->driver_event: %p\n", vr->driver_event);
        VLOG("vr->device_event: %p\n", vr->device_event);
    } else {
        vr->pdesc = NULL;
        vr->driver_event = NULL;
        vr->device_event = NULL;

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
    }

    u8 *pt = vr->packed
            ? (u8 *)vr->device_event + sizeof(struct vring_packed_desc_event)
            : (u8 *)&vr->used->ring[qsize].len + 4;
    if (pt > (buf + buf_len)) { // buf overflow
        return VIRTIO_E_ERROR;
    }

    virtio_vring_reset(vr);
    dsb();

    printf("virtio-ring: q%d uses %s ring\n", qid, packed ? "packed" : "split");
    return 0;
}

u16 virtio_vring_head(struct vring *vr)
{
    if (vr->packed) {
        return vr->p_next_avail % vr->size;
    }
    return vr->avail_idx % vr->size;
}

void virtio_vring_add(struct vring *vr, const struct vring_desc_info *d, int n, int suppress_irq)
{
    // polling reaps the used entry itself, so tell the device to stay quiet
    virtio_vring_set_interrupt(vr, !suppress_irq);

    if (!vr->packed) {
        u16 head = vr->avail_idx % vr->size;
        for (int i = 0; i < n; ++i) {
            u16 slot = (vr->avail_idx + i) % vr->size;
            u16 next = (vr->avail_idx + i + 1) % vr->size;
            u16 flags = d[i].flags;
            if (i + 1 < n) {
                flags |= VRING_DESC_F_NEXT;
            }
            vr->desc[slot].addr = d[i].addr;
            vr->desc[slot].len = d[i].len;
            vr->desc[slot].flags = flags;
            vr->desc[slot].next = next;
        }
        vr->avail_idx += n;

        dsb();
        vr->avail->ring[vr->avail->idx % vr->size] = head;
        dsb();
        vr->avail->idx += 1;
        dsb();
    } else {
        for (int i = 0; i < n; ++i) {
            u16 slot = vr->p_next_avail % vr->size;
            u16 flags = d[i].flags;
            if (i + 1 < n) {
                flags |= VRING_DESC_F_NEXT;
            }
            // descriptor is available when AVAIL == wrap counter,
            // USED is written as the inverse (not used yet)
            if (vr->p_avail_wrap) {
                flags |= (1 << VRING_PACKED_DESC_F_AVAIL);
            } else {
                flags |= (1 << VRING_PACKED_DESC_F_USED);
            }
            vr->pdesc[slot].addr = d[i].addr;
            vr->pdesc[slot].len = d[i].len;
            vr->pdesc[slot].id = slot;
            vr->pdesc[slot].flags = flags;

            vr->p_next_avail += 1;
            if ((vr->p_next_avail % vr->size) == 0) {
                vr->p_avail_wrap ^= 1;
            }
        }
        // the device may clear the NEXT/WRITE bits when it marks the chain
        // used, so remember the chain length instead of re-deriving it
        vr->p_chain_len = n;
        dsb();
    }
}

static int virtio_packed_desc_used(volatile struct vring_packed_desc *pd, u8 wrap)
{
    u16 flags = pd->flags;
    u8 avail = (flags >> VRING_PACKED_DESC_F_AVAIL) & 1;
    u8 used = (flags >> VRING_PACKED_DESC_F_USED) & 1;
    // driver offers a descriptor with AVAIL = wrap, USED = !wrap;
    // the device completes it by setting USED = wrap, so both bits match
    return (avail == used) && (used == wrap);
}

int virtio_vring_used_ready(struct vring *vr)
{
    if (!vr->packed) {
        volatile struct vring_used *used = (volatile struct vring_used *)vr->used;
        return vr->used_idx != used->idx;
    }

    volatile struct vring_packed_desc *pd =
            (volatile struct vring_packed_desc *)&vr->pdesc[vr->p_last_used % vr->size];
    return virtio_packed_desc_used(pd, vr->p_used_wrap);
}

int virtio_vring_pop_used(struct vring *vr, u32 *id, u32 *len)
{
    if (!vr->packed) {
        volatile struct vring_used *used = (volatile struct vring_used *)vr->used;
        if (vr->used_idx == used->idx) {
            return 0;
        }
        dsb();
        u16 slot = vr->used_idx % vr->size;
        *id = used->ring[slot].id;
        *len = used->ring[slot].len;
        vr->used_idx += 1;
        return 1;
    }

    if (!virtio_vring_used_ready(vr)) {
        return 0;
    }
    dsb();

    u16 slot = vr->p_last_used % vr->size;
    volatile struct vring_packed_desc *pd =
            (volatile struct vring_packed_desc *)&vr->pdesc[slot];
    // the head slot is our own token (the device updates len and flags, the
    // id field is not a reliable head index in packed rings)
    *id = slot;
    *len = pd->len;

    // the chain length was recorded at submission time
    u16 n = vr->p_chain_len;
    vr->p_chain_len = 0;
    if (n == 0 || n > vr->size) {
        n = 1;
    }

    for (u16 i = 0; i < n; ++i) {
        vr->p_last_used += 1;
        if ((vr->p_last_used % vr->size) == 0) {
            vr->p_used_wrap ^= 1;
        }
    }
    return 1;
}

void virtio_vring_set_interrupt(struct vring *vr, int enable)
{
    if (vr->packed) {
        volatile struct vring_packed_desc_event *ev =
                (volatile struct vring_packed_desc_event *)vr->driver_event;
        ev->flags = enable ? VRING_PACKED_EVENT_FLAG_ENABLE
                           : VRING_PACKED_EVENT_FLAG_DISABLE;
    } else {
        volatile struct vring_avail *avail = (volatile struct vring_avail *)vr->avail;
        if (enable) {
            avail->flags &= ~VRING_AVAIL_F_NO_INTERRUPT;
        } else {
            avail->flags |= VRING_AVAIL_F_NO_INTERRUPT;
        }
    }
    // the device must see the new flags before it looks at the new entry
    dsb();
}
