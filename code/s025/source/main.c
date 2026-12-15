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

void virtio_pci_net_test(void)
{
	int r = virtio_pci_net_init();
	printf("r: %d\n", r);
	if (r < 0) return;

	u8 buf[] = {0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0x12, 0x34, 0x56, 0x78, 0x90, 0xab, 0x08, 0x06, 0x00, 0x01,
			    0x08, 0x00, 0x06, 0x04, 0x00, 0x01, 0x12, 0x34, 0x56, 0x78, 0x90, 0xab, 0x00, 0x00, 0x00, 0x00,
	            0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0xc0, 0xa8, 0x01, 0x64 };
	printf("buf: %p\n", buf);
	for (int i = 0; i < 16; ++i) {
		// exercise both completion interfaces
		r = (i & 1) ? virtio_pci_net_tx_poll(buf, sizeof(buf))
		            : virtio_pci_net_tx(buf, sizeof(buf));
		if (r < 0) {
			printf("virtio-pci-net: tx failed (%s)\n", (i & 1) ? "poll" : "irq");
			return;
		}
	}

	// rejected inputs must not reach the device (both interfaces)
	int (*tx_fns[])(u8 *, int) = { virtio_pci_net_tx, virtio_pci_net_tx_poll };
	for (int k = 0; k < 2; ++k) {
		if (tx_fns[k](NULL, sizeof(buf)) >= 0 ||
		    tx_fns[k](buf, 0) >= 0 ||
		    tx_fns[k](buf, VIRTIO_NET_PKT_LEN + 1) >= 0) {
			printf("virtio-pci-net: invalid tx accepted\n");
			return;
		}
	}

	printf("done\n");

	// u8 buf2[VIRTIO_NET_PKT_LEN] = { 0 };
	// for (int i = 0; i < 16; ++i) {
	// 	virtio_pci_net_rx(buf2);
	// }
}

void virtio_pci_rng_test(void)
{
	int r = virtio_pci_rng_init();
	printf("r: %d\n", r);
	if (r < 0) return;

	u32 buf[4] = { 0 };

	for (int n = 0; n < 16; ++n){
		printf("==== %d (%s) ====\n", n, (n & 1) ? "poll" : "irq");
		u32 irqs_before = virtio_pci_rng_irq_count();
		int rlen = (n & 1) ? virtio_pci_rng_read_poll((u8 *)buf, sizeof(buf))
		                   : virtio_pci_rng_read((u8 *)buf, sizeof(buf));
		if (rlen < 0) {
			printf("virtio-pci-rng read failed\n");
			return;
		}
		u32 irqs_after = virtio_pci_rng_irq_count();
		if (!(n & 1) && irqs_after == irqs_before) {
			printf("virtio-pci-rng: irq mode got no interrupt\n");
			return;
		}
		if ((n & 1) && irqs_after != irqs_before) {
			printf("virtio-pci-rng: poll mode got an interrupt\n");
			return;
		}
		//printf("rlen: %d\n", rlen);

		for (int i = 0; i < sizeof(buf)/sizeof(buf[0]); i += 4) {
			printf("0x%08x 0x%08x 0x%08x 0x%08x\n", buf[i], buf[i+1], buf[i+2], buf[i+3]);
		}

		for (int i = 0; i < sizeof(buf)/sizeof(buf[0]); ++i) {
			buf[i] = 0;
		}
	}

	// rejected inputs must not reach the device (both interfaces)
	int (*rng_rd[])(u8 *, int) = { virtio_pci_rng_read, virtio_pci_rng_read_poll };
	for (int k = 0; k < 2; ++k) {
		if (rng_rd[k](NULL, sizeof(buf)) >= 0 || rng_rd[k]((u8 *)buf, 0) >= 0) {
			printf("virtio-pci-rng: invalid read accepted\n");
			return;
		}
	}

	printf("virtio-pci-rng test passed!\n");
}

#define DATA_LEN	(SECTOR_SIZE*2)
#define TEST_CNT  	(16) //(64*1024*1024/DATA_LEN) // 64MB

/*
 * Requests that must be rejected without touching the device. Because the
 * driver now returns an error code this doubles as an API contract test.
 */
static int blk_negative_tests(int (*rw)(struct blk_buf *), const char *name)
{
	u8 buf[SECTOR_SIZE] = { 0 };
	struct blk_buf req = { 0 };
	req.data = buf;
	req.data_len = SECTOR_SIZE;
	req.is_write = 0;

	req.addr = 1;	// not sector aligned
	if (rw(&req) == 0) {
		printf("%s: unaligned request accepted\n", name);
		return -1;
	}

	req.addr = 0;
	req.data_len = 0;	// empty transfer
	if (rw(&req) == 0) {
		printf("%s: empty request accepted\n", name);
		return -1;
	}

	req.data_len = SECTOR_SIZE;
	req.data = NULL;	// no data buffer
	if (rw(&req) == 0) {
		printf("%s: null data accepted\n", name);
		return -1;
	}

	req.data = buf;
	req.addr = 0xFFFFFE00u;	// aligned, but beyond the device capacity
	if (rw(&req) == 0) {
		printf("%s: out-of-range request accepted\n", name);
		return -1;
	}

	return 0;
}

void virtio_pci_blk_test(void)
{
	int r = virtio_pci_blk_init();
	printf("r: %d\n", r);
	if (r < 0) return;

	u8 buf[DATA_LEN] = { 0 };
	int dlen = DATA_LEN;

	struct blk_buf req = { 0 };
	printf("blk test...\n");
	for (int n = 0; n < TEST_CNT; ++n) {
		printf("==== n: %d (%s) ====\n", n, (n & 1) ? "poll" : "irq");
		// use a per-offset pattern so reading the wrong sector is detected
		for (int i = 0; i < dlen; ++i) {
			buf[i] = (u8)(i + n);
		}

		// exercise both completion interfaces
		int poll_mode = n & 1;
		int (*blk_rw)(struct blk_buf *) = poll_mode ? virtio_pci_blk_rw_poll
		                                            : virtio_pci_blk_rw;
		u32 irqs_before = virtio_pci_blk_irq_count();

		// blk write
		req.addr = n * dlen;
		req.data = buf;
		req.data_len = dlen;
		req.is_write = 1;
		if (blk_rw(&req) != 0) {
			printf("pci blk write failed at %d\n", req.addr);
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
			printf("pci blk read failed at %d\n", req.addr);
			return;
		}

		// check read data
		for (int j = 0; j < dlen; ++j) {
			if (buf[j] != (u8)(j + n)) {
				//printf("buf[%d] = %d\n", j, buf[j]);
				printf("blk write or read failed\n");
				return;
			}
		}

		// irq mode must be woken by an interrupt, poll mode must not be
		u32 irqs_after = virtio_pci_blk_irq_count();
		if (!poll_mode && irqs_after == irqs_before) {
			printf("pci blk: irq mode got no interrupt\n");
			return;
		}
		if (poll_mode && irqs_after != irqs_before) {
			printf("pci blk: poll mode got an interrupt\n");
			return;
		}
	}

	if (blk_negative_tests(virtio_pci_blk_rw, "virtio-pci-blk") < 0 ||
	    blk_negative_tests(virtio_pci_blk_rw_poll, "virtio-pci-blk-poll") < 0) {
		return;
	}

	// FLUSH is negotiated; both completion interfaces must handle it
	if (virtio_pci_blk_flush() != 0 || virtio_pci_blk_flush_poll() != 0) {
		printf("pci blk flush failed\n");
		return;
	}

	// verify a clean shutdown followed by a fresh init: the probe result
	// (BARs, MSI-X irq numbers) must be reused, only MSI-X is re-armed
	if (virtio_pci_blk_close() || virtio_pci_blk_init() < 0) {
		printf("pci blk close/reinit failed\n");
		return;
	}

	// one more request on the re-armed device
	for (int i = 0; i < dlen; ++i) {
		buf[i] = (u8)(i + 0xA5);
	}
	req.addr = 0;
	req.data = buf;
	req.data_len = dlen;
	req.is_write = 1;
	if (virtio_pci_blk_rw(&req) != 0) {
		printf("pci blk post-reinit write failed\n");
		return;
	}

	for (int i = 0; i < dlen; ++i) {
		buf[i] = 0;
	}
	req.addr = 0;
	req.data = buf;
	req.data_len = dlen;
	req.is_write = 0;
	if (virtio_pci_blk_rw(&req) != 0) {
		printf("pci blk post-reinit read failed\n");
		return;
	}
	for (int j = 0; j < dlen; ++j) {
		if (buf[j] != (u8)(j + 0xA5)) {
			printf("pci blk post-reinit data mismatch\n");
			return;
		}
	}

	printf("passed!\n");
}

/* ------------------------------------------------------------------ */
/* virtio-mmio test cases                                             */
/* ------------------------------------------------------------------ */

void virtio_mmio_rng_test(void)
{
	int r = virtio_rng_init(VIRTIO0_ADDR);
	printf("mmio rng init: %d\n", r);
	if (r < 0) return;

	u32 buf[4] = { 0 };

	for (int n = 0; n < 16; ++n) {
		printf("==== mmio rng %d (%s) ====\n", n, (n & 1) ? "poll" : "irq");
		u32 irqs_before = virtio_rng_irq_count();
		int rlen = (n & 1) ? virtio_rng_read_poll((u8 *)buf, sizeof(buf))
		                   : virtio_rng_read((u8 *)buf, sizeof(buf));
		if (rlen < 0) {
			printf("virtio-mmio-rng read failed\n");
			return;
		}
		u32 irqs_after = virtio_rng_irq_count();
		if (!(n & 1) && irqs_after == irqs_before) {
			printf("virtio-mmio-rng: irq mode got no interrupt\n");
			return;
		}
		if ((n & 1) && irqs_after != irqs_before) {
			printf("virtio-mmio-rng: poll mode got an interrupt\n");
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
	int (*rng_rd[])(u8 *, int) = { virtio_rng_read, virtio_rng_read_poll };
	for (int k = 0; k < 2; ++k) {
		if (rng_rd[k](NULL, sizeof(buf)) >= 0 || rng_rd[k]((u8 *)buf, 0) >= 0) {
			printf("virtio-mmio-rng: invalid read accepted\n");
			return;
		}
	}

	printf("virtio-mmio-rng test passed!\n");
}

void virtio_mmio_blk_test(void)
{
	int r = virtio_blk_init(VIRTIO1_ADDR);
	printf("mmio blk init: %d\n", r);
	if (r < 0) return;

	u8 buf[DATA_LEN] = { 0 };
	int dlen = DATA_LEN;

	struct blk_buf req = { 0 };
	printf("mmio blk test...\n");
	for (int n = 0; n < TEST_CNT; ++n) {
		printf("==== mmio blk %d (%s) ====\n", n, (n & 1) ? "poll" : "irq");
		// use a per-offset pattern so reading the wrong sector is detected
		for (int i = 0; i < dlen; ++i) {
			buf[i] = (u8)(i + n);
		}

		// exercise both completion interfaces
		int poll_mode = n & 1;
		int (*blk_rw)(struct blk_buf *) = poll_mode ? virtio_blk_rw_poll
		                                            : virtio_blk_rw;
		u32 irqs_before = virtio_blk_irq_count();

		// blk write
		req.addr = n * dlen;
		req.data = buf;
		req.data_len = dlen;
		req.is_write = 1;
		if (blk_rw(&req) != 0) {
			printf("mmio blk write failed at %d\n", req.addr);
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
			printf("mmio blk read failed at %d\n", req.addr);
			return;
		}

		// check read data
		for (int j = 0; j < dlen; ++j) {
			if (buf[j] != (u8)(j + n)) {
				printf("mmio blk write or read failed\n");
				return;
			}
		}

		// irq mode must be woken by an interrupt, poll mode must not be
		u32 irqs_after = virtio_blk_irq_count();
		if (!poll_mode && irqs_after == irqs_before) {
			printf("mmio blk: irq mode got no interrupt\n");
			return;
		}
		if (poll_mode && irqs_after != irqs_before) {
			printf("mmio blk: poll mode got an interrupt\n");
			return;
		}
	}

	if (blk_negative_tests(virtio_blk_rw, "virtio-mmio-blk") < 0 ||
	    blk_negative_tests(virtio_blk_rw_poll, "virtio-mmio-blk-poll") < 0) {
		return;
	}

	// FLUSH is negotiated; both completion interfaces must handle it
	if (virtio_blk_flush() != 0 || virtio_blk_flush_poll() != 0) {
		printf("mmio blk flush failed\n");
		return;
	}

	// verify a clean shutdown followed by a fresh init
	if (virtio_blk_close() || virtio_blk_init(VIRTIO1_ADDR) < 0) {
		printf("mmio blk close/reinit failed\n");
		return;
	}

	printf("virtio-mmio-blk test passed!\n");
}

void virtio_mmio_net_test(void)
{
	int r = virtio_net_init(VIRTIO2_ADDR);
	printf("mmio net init: %d\n", r);
	if (r < 0) return;

	u8 buf[] = {0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0x12, 0x34, 0x56, 0x78, 0x90, 0xab, 0x08, 0x06, 0x00, 0x01,
			    0x08, 0x00, 0x06, 0x04, 0x00, 0x01, 0x12, 0x34, 0x56, 0x78, 0x90, 0xab, 0x00, 0x00, 0x00, 0x00,
	            0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0xc0, 0xa8, 0x01, 0x64 };
	for (int i = 0; i < 16; ++i) {
		// exercise both completion interfaces
		r = (i & 1) ? virtio_net_tx_poll(buf, sizeof(buf))
		            : virtio_net_tx(buf, sizeof(buf));
		if (r < 0) {
			printf("virtio-mmio-net tx failed (%s)\n", (i & 1) ? "poll" : "irq");
			return;
		}
	}

	// rejected inputs must not reach the device (both interfaces)
	int (*tx_fns[])(u8 *, int) = { virtio_net_tx, virtio_net_tx_poll };
	for (int k = 0; k < 2; ++k) {
		if (tx_fns[k](NULL, sizeof(buf)) >= 0 ||
		    tx_fns[k](buf, 0) >= 0 ||
		    tx_fns[k](buf, VIRTIO_NET_PKT_LEN + 1) >= 0) {
			printf("virtio-mmio-net: invalid tx accepted\n");
			return;
		}
	}

	printf("virtio-mmio-net test done\n");
}
