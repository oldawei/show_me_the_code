#ifndef VIRTIO_RNG_H_
#define VIRTIO_RNG_H_

#include "types.h"
#include "virtio-ring.h"

#define RNG_QSIZE       (128)   // rng queue0 size

struct virtio_rng {
    struct vring vr;
	u32 base;	// transport base address
	u32 qsize;	// queue0 size
    volatile u16 done;	// interrupt-mode completion flag
    volatile u32 irq_count;	// completion interrupts seen (test/diagnostic)
    u16 used_idx;
	u16 avail_idx;
};


int virtio_rng_init(u32 base);
int virtio_rng_read(u8 *buf, int len);
int virtio_rng_read_poll(u8 *buf, int len);
int virtio_rng_intr(int irq);
u32 virtio_rng_irq_count(void);


#endif /* VIRTIO_RNG_H_ */
