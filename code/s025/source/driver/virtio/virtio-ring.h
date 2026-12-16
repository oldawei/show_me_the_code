#ifndef VIRTIO_RING_H_
#define VIRTIO_RING_H_

#include "types.h"

/* Definitions for vring_desc.flags (shared by split and packed rings) */
#define VRING_DESC_F_NEXT	    1	/* buffer continues at the next ring entry */
#define VRING_DESC_F_WRITE	    2	/* buffer is write-only (otherwise read-only) */
#define VRING_DESC_F_INDIRECT	4	/* buffer contains a list of buffer descriptors */

/* Descriptor table entry - see Virtio Spec chapter 2.3.2 (split ring) */
struct vring_desc {
	u64 addr;		/* Address (guest-physical) */
	u32 len;		/* Length */
	u16 flags;		/* The flags as indicated above */
	u16 next;		/* Next field if flags & NEXT */
};

/* Definitions for vring_avail.flags */
#define VRING_AVAIL_F_NO_INTERRUPT	1
/* Available ring - see Virtio Spec chapter 2.3.4 */
struct vring_avail {
	u16 flags;
	u16 idx;
	u16 ring[];
};

/* Definitions for vring_used.flags */
#define VRING_USED_F_NO_NOTIFY		1
struct vring_used_elem {
	u32 id;		    /* Index of start of used descriptor chain */
	u32 len;	    /* Total length of the descriptor chain which was used */
};
struct vring_used {
	u16 flags;
	u16 idx;
	struct vring_used_elem ring[];
};

/*
 * Packed virtqueue (VIRTIO_F_RING_PACKED, Virtio Spec 2.8).
 *
 * There is no separate available/used ring: each descriptor carries an
 * AVAIL and a USED bit, and the ring is walked using a wrap counter that
 * flips every time the index wraps around the descriptor table.
 */
#define VRING_PACKED_DESC_F_AVAIL	7
#define VRING_PACKED_DESC_F_USED	15
#define VRING_PACKED_EVENT_FLAG_ENABLE	0
#define VRING_PACKED_EVENT_FLAG_DISABLE	1

struct vring_packed_desc {
	u64 addr;
	u32 len;
	u16 id;
	u16 flags;
} __attribute__((packed));

/* driver area and device area (event suppression only) */
struct vring_packed_desc_event {
	u16 off_wrap;
	u16 flags;
} __attribute__((packed));

/* One descriptor of a chain handed to virtio_vring_add() */
struct vring_desc_info {
	u64 addr;
	u32 len;
	u16 flags;	/* VRING_DESC_F_WRITE / INDIRECT; NEXT is added by the ring */
};

struct vring {
	u32                 size;   // power of 2
	int					qid;
	int                 packed; // 1 when VIRTIO_F_RING_PACKED was negotiated

	/* split-ring areas */
	struct vring_desc   *desc;
	struct vring_avail  *avail;
	struct vring_used   *used;

	/* packed-ring areas */
	struct vring_packed_desc       *pdesc;
	struct vring_packed_desc_event *driver_event;	/* driver area */
	struct vring_packed_desc_event *device_event;	/* device area */

	/* split-ring state (free-running counters) */
	u16                 avail_idx;	/* descriptors handed to the device */
	u16                 used_idx;	/* used entries reaped */

	/* packed-ring state */
	u16                 p_next_avail;	/* next descriptor to fill */
	u16                 p_last_used;	/* next descriptor to reap */
	u8                  p_avail_wrap;	/* driver ring wrap counter */
	u8                  p_used_wrap;	/* wrap counter for reaping */
	u16                 p_chain_len;	/* descriptors in the outstanding chain */

	void 				*notify_addr;
};

u32 virtio_vring_size(u32 qsize, int packed);
int virtio_vring_init(struct vring *vr, u8 *buf, u32 buf_len, u32 qsize, int qid, int packed);
void virtio_vring_reset(struct vring *vr);

/*
 * Submission: virtio_vring_head() returns the descriptor slot the next
 * chain will start at (so the caller can fill per-slot state such as a
 * status byte before building the descriptor list), then virtio_vring_add()
 * writes the chain and makes it available. suppress_irq tells the device
 * not to signal completion for this chain (polling mode).
 */
u16 virtio_vring_head(struct vring *vr);
void virtio_vring_add(struct vring *vr, const struct vring_desc_info *d, int n, int suppress_irq);

/* Completion: ready returns 1 when a used entry is present, pop consumes it. */
int virtio_vring_used_ready(struct vring *vr);
int virtio_vring_pop_used(struct vring *vr, u32 *id, u32 *len);

/*
 * Ask the device to raise (enable != 0) or suppress (enable == 0) the used
 * ring interrupt. Both the split and the packed layout are handled here.
 */
void virtio_vring_set_interrupt(struct vring *vr, int enable);

#endif /* VIRTIO_RING_H_ */