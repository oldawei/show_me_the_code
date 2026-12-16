#ifndef VIRTIO_H_
#define VIRTIO_H_

#include "types.h"

/* Device status bits */
#define VIRTIO_STAT_ACKNOWLEDGE		1
#define VIRTIO_STAT_DRIVER		    2
#define VIRTIO_STAT_DRIVER_OK		4
#define VIRTIO_STAT_FEATURES_OK		8
#define VIRTIO_STAT_NEEDS_RESET		64
#define VIRTIO_STAT_FAILED		    128

/* VIRTIO 1.0 Device independent feature bits */
#define VIRTIO_F_ANY_LAYOUT         (27)
#define VIRTIO_F_INDIRECT_DESC	    (28)
#define VIRTIO_F_EVENT_IDX	        (29)
#define VIRTIO_F_VERSION_1	        (32)
#define VIRTIO_F_RING_PACKED	    (34)
#define VIRTIO_F_IN_ORDER	        (35)
#define VIRTIO_F_ORDER_PLATFORM	    (36)
#define VIRTIO_F_SR_IOV	            (37)
#define VIRTIO_F_NOTIFICATION_DATA  (38)
#define VIRTIO_F_NOTIF_CONFIG_DATA  (39)
#define VIRTIO_F_RING_RESET	        (40)

/* Busy-wait timeout for command completion (1 second @ D_CLOCK_RATE) */
#define VIRTIO_TIMEOUT_TICKS        (D_CLOCK_RATE)

/* Driver return codes: 0 on success, negative on failure. */
enum virtio_err {
    VIRTIO_OK               = 0,
    VIRTIO_E_ERROR          = -1,   /* data path: invalid request, io or timeout */
    VIRTIO_E_FEATURES       = -2,   /* FEATURES_OK was rejected */
    VIRTIO_E_QUEUE_BUSY     = -3,   /* queue already enabled */
    VIRTIO_E_NO_QUEUE       = -4,   /* device has no requested queue */
    VIRTIO_E_QUEUE_SHORT    = -5,   /* device queue smaller than requested */
    VIRTIO_E_NO_VERSION_1   = -6,   /* VIRTIO_F_VERSION_1 not offered */
    VIRTIO_E_NO_MSIX        = -7,   /* pci: msi-x is not available */
    VIRTIO_E_NO_DEVICE      = -8,   /* transport/device not found */
};

/*
 * Driver model / invariants (applies to every device in this directory):
 *
 * - The API is synchronous: at most one request per device is outstanding.
 *   Callers must serialise access to the same device.
 *
 * - "..._rw()/read()/tx()" (interrupt mode) require interrupts to be
 *   enabled and block until the ISR sets a completion flag.
 *   "..._poll()" variants spin on used->idx instead, and set
 *   VRING_AVAIL_F_NO_INTERRUPT so the device does not signal the request
 *   they are already reaping.
 *
 * - The ISR only acknowledges the device and sets a done flag (plus
 *   diagnostics); it never advances used_idx. The waiter reaps the used
 *   entry, which is what lets the interrupt and polling variants coexist.
 *
 * - Request buffers are handed to the device by physical address; no copy
 *   is made, so they must stay valid until the call returns.
 *
 * - Each driver is a singleton (one rng/blk/net device). virtio_net_rx()
 *   is an interrupt-context helper; the ISR passes it a static buffer.
 *
 * - virtio-ring supports both the split and the packed (VIRTIO_F_RING_PACKED)
 *   virtqueue layouts. Drivers negotiate bit 34 when the device offers it
 *   (QEMU: -device ...,packed=on) and the ring layer selects the layout.
 */

/*
 * Per-request driver chatter (tx/rx indices, packet dumps, capability
 * dumps). Compile with -DVIRTIO_DEBUG=1 to get it back; init-time summary
 * and error messages are always printed.
 */
#ifndef VIRTIO_DEBUG
#define VIRTIO_DEBUG                0
#endif

#if VIRTIO_DEBUG
#define VLOG(...)                   printf(__VA_ARGS__)
#else
#define VLOG(...)                   do { } while (0)
#endif

#endif /* VIRTIO_H_ */
