#include "riscv.h"
#include "riscv-virt.h"
#include "printf/printf.h"
#include "aplic.h"
#include "imsic.h"
#include "aclint_mtimer.h"
#include "cfiflash.h"
#include "virtio-rng.h"
#include "virtio-blk.h"
#include "virtio-net.h"
#include "rtc-goldfish.h"
#include "pci.h"
#include "virtio-pci-net.h"
#include "virtio-pci-rng.h"
#include "virtio-pci-blk.h"

void virtio_pci_net_test(void);
void virtio_pci_rng_test(void);
void virtio_pci_blk_test(void);
void virtio_mmio_net_test(void);
void virtio_mmio_rng_test(void);
void virtio_mmio_blk_test(void);

int version = 20230917;
char *hello = "Hello, qemu and risc-v!";

void delay(int sec)
{
	u64 tic = goldfish_rtc_read_time_sec();
	u64 toc = tic + sec;
	while (goldfish_rtc_read_time_sec() < toc);
}

int main( void )
{
	plt_virt_init();
	goldfish_rtc_init(RTC0_ADDR);

	printf(">>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>\n");
	printf("  version is: %d\n", version);
	printf("  version is: 0x%08x\n", version);
	printf("  pointer is: %p\n", &version);
	printf("  hartid is: %lu\n", cpuid());
	printf("  mstatus is: %lu\n", read_csr(mstatus));
	printf("  rdtime is: %lu\n", rdtime());
	printf("  rdcycle is: %lu\n", rdcycle());
	printf("  rdinstret is: %lu\n", rdinstret());
	printf("  %s\n", hello);
	printf("<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<\n");

	aclint_add_mtimecmp(D_CLOCK_RATE, 0);
	imsic_ipi_send(APLIC_SUPERVISOR, 0);

	// virtio-mmio devices (absent -> init returns < 0 and the test skips)
	virtio_mmio_rng_test();
	virtio_mmio_blk_test();
	virtio_mmio_net_test();

	// virtio-pci devices (absent -> init returns < 0 and the test skips)
	virtio_pci_rng_test();
	virtio_pci_blk_test();
	virtio_pci_net_test();

	while(1)
		;

	return 0;
}

/* ------------------------------------------------------------------ */
/* transport independent test logic                                    */
/* ------------------------------------------------------------------ */

#define DATA_LEN	(SECTOR_SIZE*2)
#define TEST_CNT  	(16) //(64*1024*1024/DATA_LEN) // 64MB

struct blk_ops {
	const char *name;
	u32 base;
	int (*init)(u32 base);
	int (*rw)(struct blk_buf *b);
	int (*rw_poll)(struct blk_buf *b);
	int (*flush)(void);
	int (*flush_poll)(void);
	int (*close)(void);
	u32 (*irq_count)(void);
};

struct rng_ops {
	const char *name;
	u32 base;
	int (*init)(u32 base);
	int (*read)(u8 *buf, int len);
	int (*read_poll)(u8 *buf, int len);
	u32 (*irq_count)(void);
};

struct net_ops {
	const char *name;
	u32 base;
	int (*init)(u32 base);
	int (*tx)(u8 *buf, int buf_len);
	int (*tx_poll)(u8 *buf, int buf_len);
};

/* the pci drivers already know their device; the base argument is unused */
static int pci_blk_init(u32 base) { (void)base; return virtio_pci_blk_init(); }
static int pci_rng_init(u32 base) { (void)base; return virtio_pci_rng_init(); }
static int pci_net_init(u32 base) { (void)base; return virtio_pci_net_init(); }

static const struct blk_ops gs_blk_mmio = {
	.name = "virtio-mmio-blk",
	.base = VIRTIO1_ADDR,
	.init = virtio_blk_init,
	.rw = virtio_blk_rw,
	.rw_poll = virtio_blk_rw_poll,
	.flush = virtio_blk_flush,
	.flush_poll = virtio_blk_flush_poll,
	.close = virtio_blk_close,
	.irq_count = virtio_blk_irq_count,
};

static const struct blk_ops gs_blk_pci = {
	.name = "virtio-pci-blk",
	.base = 0,
	.init = pci_blk_init,
	.rw = virtio_pci_blk_rw,
	.rw_poll = virtio_pci_blk_rw_poll,
	.flush = virtio_pci_blk_flush,
	.flush_poll = virtio_pci_blk_flush_poll,
	.close = virtio_pci_blk_close,
	.irq_count = virtio_pci_blk_irq_count,
};

static const struct rng_ops gs_rng_mmio = {
	.name = "virtio-mmio-rng",
	.base = VIRTIO0_ADDR,
	.init = virtio_rng_init,
	.read = virtio_rng_read,
	.read_poll = virtio_rng_read_poll,
	.irq_count = virtio_rng_irq_count,
};

static const struct rng_ops gs_rng_pci = {
	.name = "virtio-pci-rng",
	.base = 0,
	.init = pci_rng_init,
	.read = virtio_pci_rng_read,
	.read_poll = virtio_pci_rng_read_poll,
	.irq_count = virtio_pci_rng_irq_count,
};

static const struct net_ops gs_net_mmio = {
	.name = "virtio-mmio-net",
	.base = VIRTIO2_ADDR,
	.init = virtio_net_init,
	.tx = virtio_net_tx,
	.tx_poll = virtio_net_tx_poll,
};

static const struct net_ops gs_net_pci = {
	.name = "virtio-pci-net",
	.base = 0,
	.init = pci_net_init,
	.tx = virtio_pci_net_tx,
	.tx_poll = virtio_pci_net_tx_poll,
};

/*
 * Requests that must be rejected without touching the device. Because the
 * driver returns an error code this doubles as an API contract test.
 */
static int blk_negative_tests(int (*rw)(struct blk_buf *), const char *name,
		const char *mode)
{
	u8 buf[SECTOR_SIZE] = { 0 };
	struct blk_buf req = { 0 };
	req.data = buf;
	req.data_len = SECTOR_SIZE;
	req.is_write = 0;

	req.addr = 1;	// not sector aligned
	if (rw(&req) == 0) {
		printf("%s %s: unaligned request accepted\n", name, mode);
		return -1;
	}

	req.addr = 0;
	req.data_len = 0;	// empty transfer
	if (rw(&req) == 0) {
		printf("%s %s: empty request accepted\n", name, mode);
		return -1;
	}

	req.data_len = SECTOR_SIZE;
	req.data = NULL;	// no data buffer
	if (rw(&req) == 0) {
		printf("%s %s: null data accepted\n", name, mode);
		return -1;
	}

	req.data = buf;
	req.addr = 0xFFFFFE00u;	// aligned, but beyond the device capacity
	if (rw(&req) == 0) {
		printf("%s %s: out-of-range request accepted\n", name, mode);
		return -1;
	}

	return 0;
}

static void blk_test(const struct blk_ops *ops)
{
	int r = ops->init(ops->base);
	printf("%s init: %d\n", ops->name, r);
	if (r < 0) return;

	u8 buf[DATA_LEN] = { 0 };
	int dlen = DATA_LEN;

	struct blk_buf req = { 0 };
	printf("%s test...\n", ops->name);
	for (int n = 0; n < TEST_CNT; ++n) {
		printf("==== %s %d (%s) ====\n", ops->name, n, (n & 1) ? "poll" : "irq");
		// use a per-offset pattern so reading the wrong sector is detected
		for (int i = 0; i < dlen; ++i) {
			buf[i] = (u8)(i + n);
		}

		// exercise both completion interfaces
		int poll_mode = n & 1;
		int (*blk_rw)(struct blk_buf *) = poll_mode ? ops->rw_poll : ops->rw;
		u32 irqs_before = ops->irq_count();

		// blk write
		req.addr = n * dlen;
		req.data = buf;
		req.data_len = dlen;
		req.is_write = 1;
		if (blk_rw(&req) != 0) {
			printf("%s write failed at %d\n", ops->name, req.addr);
			return;
		}

		// reset buf
		for (int i = 0; i < dlen; ++i) {
			buf[i] = 0;
		}

		// blk read (from the same offset that was just written)
		req.addr = n * dlen;
		req.data = buf;
		req.data_len = dlen;
		req.is_write = 0;
		if (blk_rw(&req) != 0) {
			printf("%s read failed at %d\n", ops->name, req.addr);
			return;
		}

		// check read data
		for (int j = 0; j < dlen; ++j) {
			if (buf[j] != (u8)(j + n)) {
				printf("%s write or read failed\n", ops->name);
				return;
			}
		}

		// irq mode must be woken by an interrupt, poll mode must not be
		u32 irqs_after = ops->irq_count();
		if (!poll_mode && irqs_after == irqs_before) {
			printf("%s: irq mode got no interrupt\n", ops->name);
			return;
		}
		if (poll_mode && irqs_after != irqs_before) {
			printf("%s: poll mode got an interrupt\n", ops->name);
			return;
		}
	}

	if (blk_negative_tests(ops->rw, ops->name, "irq") < 0 ||
	    blk_negative_tests(ops->rw_poll, ops->name, "poll") < 0) {
		return;
	}

	// FLUSH is negotiated; both completion interfaces must handle it
	if (ops->flush() != 0 || ops->flush_poll() != 0) {
		printf("%s flush failed\n", ops->name);
		return;
	}

	// verify a clean shutdown followed by a fresh init
	if (ops->close() || ops->init(ops->base) < 0) {
		printf("%s close/reinit failed\n", ops->name);
		return;
	}

	// one more request on the re-initialised device
	for (int i = 0; i < dlen; ++i) {
		buf[i] = (u8)(i + 0xA5);
	}
	req.addr = 0;
	req.data = buf;
	req.data_len = dlen;
	req.is_write = 1;
	if (ops->rw(&req) != 0) {
		printf("%s post-reinit write failed\n", ops->name);
		return;
	}

	for (int i = 0; i < dlen; ++i) {
		buf[i] = 0;
	}
	req.addr = 0;
	req.data = buf;
	req.data_len = dlen;
	req.is_write = 0;
	if (ops->rw(&req) != 0) {
		printf("%s post-reinit read failed\n", ops->name);
		return;
	}
	for (int j = 0; j < dlen; ++j) {
		if (buf[j] != (u8)(j + 0xA5)) {
			printf("%s post-reinit data mismatch\n", ops->name);
			return;
		}
	}

	printf("%s test passed!\n", ops->name);
}

static void rng_test(const struct rng_ops *ops)
{
	int r = ops->init(ops->base);
	printf("%s init: %d\n", ops->name, r);
	if (r < 0) return;

	u32 buf[4] = { 0 };

	for (int n = 0; n < 16; ++n) {
		printf("==== %s %d (%s) ====\n", ops->name, n, (n & 1) ? "poll" : "irq");
		u32 irqs_before = ops->irq_count();
		int rlen = (n & 1) ? ops->read_poll((u8 *)buf, sizeof(buf))
		                   : ops->read((u8 *)buf, sizeof(buf));
		if (rlen < 0) {
			printf("%s read failed\n", ops->name);
			return;
		}
		u32 irqs_after = ops->irq_count();
		if (!(n & 1) && irqs_after == irqs_before) {
			printf("%s: irq mode got no interrupt\n", ops->name);
			return;
		}
		if ((n & 1) && irqs_after != irqs_before) {
			printf("%s: poll mode got an interrupt\n", ops->name);
			return;
		}

		for (int i = 0; i < sizeof(buf)/sizeof(buf[0]); i += 4) {
			printf("0x%08x 0x%08x 0x%08x 0x%08x\n", buf[i], buf[i+1], buf[i+2], buf[i+3]);
		}

		for (int i = 0; i < sizeof(buf)/sizeof(buf[0]); ++i) {
			buf[i] = 0;
		}
	}

	// rejected inputs must not reach the device (both interfaces)
	int (*rng_rd[])(u8 *, int) = { ops->read, ops->read_poll };
	for (int k = 0; k < 2; ++k) {
		if (rng_rd[k](NULL, sizeof(buf)) >= 0 || rng_rd[k]((u8 *)buf, 0) >= 0) {
			printf("%s: invalid read accepted\n", ops->name);
			return;
		}
	}

	printf("%s test passed!\n", ops->name);
}

static void net_test(const struct net_ops *ops)
{
	int r = ops->init(ops->base);
	printf("%s init: %d\n", ops->name, r);
	if (r < 0) return;

	// a broadcast ARP for 192.168.1.100
	u8 buf[] = {0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0x12, 0x34, 0x56, 0x78, 0x90, 0xab, 0x08, 0x06, 0x00, 0x01,
			    0x08, 0x00, 0x06, 0x04, 0x00, 0x01, 0x12, 0x34, 0x56, 0x78, 0x90, 0xab, 0x00, 0x00, 0x00, 0x00,
	            0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0xc0, 0xa8, 0x01, 0x64 };

	for (int i = 0; i < 16; ++i) {
		// exercise both completion interfaces
		r = (i & 1) ? ops->tx_poll(buf, sizeof(buf))
		            : ops->tx(buf, sizeof(buf));
		if (r < 0) {
			printf("%s tx failed (%s)\n", ops->name, (i & 1) ? "poll" : "irq");
			return;
		}
	}

	// rejected inputs must not reach the device (both interfaces)
	int (*tx_fns[])(u8 *, int) = { ops->tx, ops->tx_poll };
	for (int k = 0; k < 2; ++k) {
		if (tx_fns[k](NULL, sizeof(buf)) >= 0 ||
		    tx_fns[k](buf, 0) >= 0 ||
		    tx_fns[k](buf, VIRTIO_NET_PKT_LEN + 1) >= 0) {
			printf("%s: invalid tx accepted\n", ops->name);
			return;
		}
	}

	printf("%s test done\n", ops->name);
}

/* ------------------------------------------------------------------ */
/* per transport entry points used by main()                           */
/* ------------------------------------------------------------------ */

void virtio_mmio_rng_test(void) { rng_test(&gs_rng_mmio); }
void virtio_mmio_blk_test(void) { blk_test(&gs_blk_mmio); }
void virtio_mmio_net_test(void) { net_test(&gs_net_mmio); }

void virtio_pci_rng_test(void) { rng_test(&gs_rng_pci); }
void virtio_pci_blk_test(void) { blk_test(&gs_blk_pci); }
void virtio_pci_net_test(void) { net_test(&gs_net_pci); }
