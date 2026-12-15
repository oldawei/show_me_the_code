#include "riscv.h"
#include "printf/printf.h"
#include "pci.h"
#include "virtio-pci.h"
#include "virtio.h"

/*
pci bar layout:
type 	region 		offset 	length	bar
0x01	COMMON_CFG	0x0000	0x1000	4
0x03	ISR_CFG		0x1000	0x1000	4
0x04	DEVICE_CFG	0x2000	0x1000	4
0x02	NOTIFY_CFG	0x3000	0x1000	4
*/

/* Device feature bits and status values live in virtio.h. */
#define PCI_REG8(reg)   (*(volatile u8 *)(reg))
#define PCI_REG16(reg)  (*(volatile u16 *)(reg))
#define PCI_REG32(reg)  (*(volatile u32 *)(reg))

//struct virtio_pci_hw g_hw = { 0 };

static void *get_cfg_addr(u32 pci_base, struct virtio_pci_cap *cap)
{
    if (cap->bar >= 6) {
        printf("virtio-pci: invalid bar %u in capability\n", cap->bar);
        return NULL;
    }
    u32 reg = pci_base + PCI_ADDR_BAR0 + 4 * cap->bar;
    return (void *)((pci_config_read32(reg) & 0xFFFFFFF0) + cap->offset);
}

int virtio_pci_msix_rearm(virtio_pci_hw_t *hw, u32 pci_base, trap_handler_fn *msix_isr, int isr_cnt)
{
    if (hw->msix.cap_pos == 0) {
        return -1;
    }

    // reuses the irq numbers cached in hw->msix, so this is idempotent
    pci_set_msix(&hw->msix, pci_base, hw->msix.cap_pos, msix_isr, isr_cnt);
    return 0;
}

int virtio_pci_read_caps(virtio_pci_hw_t *hw, u32 pci_base, trap_handler_fn *msix_isr, int isr_cnt)
{
    struct virtio_pci_cap cap;
    u32 pos = 0;
    //struct virtio_pci_hw *hw = &g_hw;

    pos = pci_config_read8(pci_base + PCI_ADDR_CAP);
    VLOG("cap: 0x%08x\n", pci_base + PCI_ADDR_CAP);

    while (pos) {
        VLOG("pos: 0x%02x\n", pos);
        pos += pci_base;
        VLOG("cap: 0x%08x\n", pos);
        pci_config_read(&cap, sizeof(cap), pos);

        // never trust the capability chain: a short VNDR capability would
        // make the following reads walk off the end of the function's
        // config space. MSI/MSI-X capabilities have no length byte (their
        // third byte is part of the message control register), so only
        // check vendor capabilities here.
        if (cap.cap_vndr == PCI_CAP_ID_VNDR && cap.cap_len < sizeof(cap)) {
            printf("[%2x] short vendor cap (len %u < %u), stop\n",
                    pos, cap.cap_len, (u32)sizeof(cap));
            break;
        }

        if (cap.cap_vndr == PCI_CAP_ID_MSIX) {
            // enable msi-x
            pci_set_msix(&hw->msix, pci_base, pos, msix_isr, isr_cnt);
            // read cap again
            pci_config_read(&cap, sizeof(cap), pos);

            /* Transitional devices would also have this capability,
			 * that's why we also check if msix is enabled.
			 * 1st byte is cap ID; 2nd byte is the position of next
			 * cap; next two bytes are the flags.
			 */
			u16 flags = ((u16 *)&cap)[1];
             VLOG("flags: 0x%04x\n", flags);

			if (flags & PCI_MSIX_ENABLE)
				hw->use_msix = VIRTIO_MSIX_ENABLED;
			else
				hw->use_msix = VIRTIO_MSIX_DISABLED;
        }

        if (cap.cap_vndr != PCI_CAP_ID_VNDR) {
			VLOG("[%2x] skipping non VNDR cap id: %02x\n",
				    pos, cap.cap_vndr);
			goto next;
		}

        VLOG("[%2x] cfg type: %u, bar: %u, offset: %04x, len: %u\n",
			    pos, cap.cfg_type, cap.bar, cap.offset, cap.length);

        if (cap.bar >= 6) {
            printf("[%2x] invalid bar %u, skipped\n", pos, cap.bar);
            goto next;
        }

        if (cap.cfg_type == VIRTIO_PCI_CAP_NOTIFY_CFG &&
            cap.cap_len < sizeof(cap) + sizeof(u32)) {
            printf("[%2x] notify cap too short, skipped\n", pos);
            goto next;
        }

        switch (cap.cfg_type) {
		case VIRTIO_PCI_CAP_COMMON_CFG:
			hw->common_cfg = get_cfg_addr(pci_base, &cap);
			break;
		case VIRTIO_PCI_CAP_NOTIFY_CFG:
			pci_config_read(&hw->notify_off_multiplier,
					4, pos + sizeof(cap));
            hw->notify_cfg = get_cfg_addr(pci_base, &cap);
			break;
		case VIRTIO_PCI_CAP_DEVICE_CFG:
			hw->device_cfg = get_cfg_addr(pci_base, &cap);
			break;
		case VIRTIO_PCI_CAP_ISR_CFG:
			hw->isr_cfg = get_cfg_addr(pci_base, &cap);
			break;
		}
next:
		pos = cap.cap_next;
    }

    // device_cfg is optional: devices without a device-specific config
    // (e.g. virtio-rng) may omit that capability entirely
    if (hw->common_cfg == NULL || hw->notify_cfg == NULL ||
	    hw->isr_cfg == NULL) {
		printf("no modern virtio pci device found.\n");
		return -1;
	}

    // this driver only delivers interrupts through MSI-X (APLIC/IMSIC);
    // silently falling back to legacy INTx would never receive anything
    if (hw->use_msix != VIRTIO_MSIX_ENABLED) {
        printf("virtio-pci: msi-x is not available\n");
        return -2;
    }

    VLOG("found modern virtio pci device.\n");
    VLOG("use_msix: %d\n", hw->use_msix);
	VLOG("common cfg mapped at: %p\n", hw->common_cfg);
    VLOG("isr cfg mapped at: %p\n", hw->isr_cfg);
	VLOG("device cfg mapped at: %p\n", hw->device_cfg);
	VLOG("notify base: %p, notify off multiplier: %u\n", hw->notify_cfg, hw->notify_off_multiplier);

    return 0;
}

u64 virtio_pci_get_device_features(virtio_pci_hw_t *hw)
{
    struct virtio_pci_common_cfg *cfg = hw->common_cfg;

    PCI_REG32(&cfg->device_feature_select) = 0;
    dsb();
    u64 f1 = PCI_REG32(&cfg->device_feature);

    PCI_REG32(&cfg->device_feature_select) = 1;
    dsb();
    u64 f2 = PCI_REG32(&cfg->device_feature);

    return (f2 << 32) | f1;
}

u64 virtio_pci_get_driver_features(virtio_pci_hw_t *hw)
{
    struct virtio_pci_common_cfg *cfg = hw->common_cfg;

    PCI_REG32(&cfg->driver_feature_select) = 0;
    dsb();
    u64 f1 = PCI_REG32(&cfg->driver_feature);

    PCI_REG32(&cfg->driver_feature_select) = 1;
    dsb();
    u64 f2 = PCI_REG32(&cfg->driver_feature);

    return (f2 << 32) | f1;
}

u32 virtio_pci_get_config_generation(virtio_pci_hw_t *hw)
{
    struct virtio_pci_common_cfg *cfg = hw->common_cfg;
    return cfg->config_generation;
}

void virtio_pci_set_driver_features(virtio_pci_hw_t *hw, u64 features)
{
    struct virtio_pci_common_cfg *cfg = hw->common_cfg;
    PCI_REG32(&cfg->driver_feature_select) = 0;
    dsb();
    PCI_REG32(&cfg->driver_feature) = features & 0xFFFFFFFF;

    PCI_REG32(&cfg->driver_feature_select) = 1;
    dsb();
    PCI_REG32(&cfg->driver_feature) = features >> 32;
}

u32 virtio_pci_get_queue_size(virtio_pci_hw_t *hw, int qid)
{
    struct virtio_pci_common_cfg *cfg = hw->common_cfg;

    PCI_REG16(&cfg->queue_select) = qid;
    dsb();

    return PCI_REG16(&cfg->queue_size);
}

void virtio_pci_set_queue_size(virtio_pci_hw_t *hw, int qid, int qsize)
{
    struct virtio_pci_common_cfg *cfg = hw->common_cfg;

    PCI_REG16(&cfg->queue_select) = qid;
    dsb();

    PCI_REG16(&cfg->queue_size) = qsize;
}

void virtio_pci_set_queue_addr(virtio_pci_hw_t *hw, int qid, struct vring *vr)
{
    struct virtio_pci_common_cfg *cfg = hw->common_cfg;

    PCI_REG16(&cfg->queue_select) = qid;
    dsb();

    PCI_REG32(&cfg->queue_desc_lo) = (u32)vr->desc;
    PCI_REG32(&cfg->queue_desc_hi) = 0;
    PCI_REG32(&cfg->queue_avail_lo) = (u32)vr->avail;
    PCI_REG32(&cfg->queue_avail_hi) = 0;
    PCI_REG32(&cfg->queue_used_lo) = (u32)vr->used;
    PCI_REG32(&cfg->queue_used_hi) = 0;
}

u32 virtio_pci_get_queue_notify_off(virtio_pci_hw_t *hw, int qid)
{
    struct virtio_pci_common_cfg *cfg = hw->common_cfg;

    PCI_REG16(&cfg->queue_select) = qid;
    dsb();

    return PCI_REG16(&cfg->queue_notify_off);
}

void *virtio_pci_get_queue_notify_addr(virtio_pci_hw_t *hw, int qid)
{
    struct virtio_pci_common_cfg *cfg = hw->common_cfg;

    PCI_REG16(&cfg->queue_select) = qid;
    dsb();

    u16 notify_off = PCI_REG16(&cfg->queue_notify_off);
    return (void *)((u32)hw->notify_cfg + notify_off * hw->notify_off_multiplier);
}

void virtio_pci_set_queue_notify(virtio_pci_hw_t *hw, int qid)
{
    void *pt = virtio_pci_get_queue_notify_addr(hw, qid);
    PCI_REG32(pt) = 1;
}

void virtio_pci_set_queue_enable(virtio_pci_hw_t *hw, int qid)
{
    struct virtio_pci_common_cfg *cfg = hw->common_cfg;

    PCI_REG16(&cfg->queue_select) = qid;
    dsb();

    PCI_REG16(&cfg->queue_enable) = 1;;
}

u16 virtio_pci_get_queue_enable(virtio_pci_hw_t *hw, int qid)
{
    struct virtio_pci_common_cfg *cfg = hw->common_cfg;

    PCI_REG16(&cfg->queue_select) = qid;
    dsb();

    return PCI_REG16(&cfg->queue_enable);
}

void virtio_pci_disable_queue_msix(virtio_pci_hw_t *hw, int qid)
{
    struct virtio_pci_common_cfg *cfg = hw->common_cfg;

    PCI_REG16(&cfg->queue_select) = qid;
    dsb();

    PCI_REG16(&cfg->queue_msix_vector) = 0xffff;
}

void virtio_pci_set_queue_msix(virtio_pci_hw_t *hw, int qid, u16 msix_vector)
{
    struct virtio_pci_common_cfg *cfg = hw->common_cfg;

    PCI_REG16(&cfg->queue_select) = qid;
    dsb();

    PCI_REG16(&cfg->queue_msix_vector) = msix_vector;
}

void virtio_pci_disable_config_msix(virtio_pci_hw_t *hw)
{
    struct virtio_pci_common_cfg *cfg = hw->common_cfg;

    PCI_REG16(&cfg->config_msix_vector) = 0xffff;
    dsb();
}

void virtio_pci_set_config_msix(virtio_pci_hw_t *hw, u16 msix_vector)
{
    struct virtio_pci_common_cfg *cfg = hw->common_cfg;

    PCI_REG16(&cfg->config_msix_vector) = msix_vector;
    dsb();
}

u32 virtio_pci_clear_isr(virtio_pci_hw_t *hw)
{
    u32 irq = PCI_REG32(hw->isr_cfg);
    return irq;
}

u8 virtio_pci_get_status(virtio_pci_hw_t *hw)
{
    struct virtio_pci_common_cfg *cfg = hw->common_cfg;
    return PCI_REG8(&cfg->device_status);
}

void virtio_pci_set_status(virtio_pci_hw_t *hw, u8 status)
{
    struct virtio_pci_common_cfg *cfg = hw->common_cfg;
    PCI_REG8(&cfg->device_status) = status;
}

int virtio_pci_negotiate_driver_features(virtio_pci_hw_t *hw, u64 features)
{
    int status;
	u64 device_features = 0;

	/* Negotiate features */
	device_features = virtio_pci_get_device_features(hw);
	if (!(device_features & (1ULL << VIRTIO_F_VERSION_1))) {
		printf("Device does not support virtio 1.0 %llx\n", device_features);
		return -1;
	}

	//if (device_features & VIRTIO_F_ACCESS_PLATFORM)
	//	features |= VIRTIO_F_ACCESS_PLATFORM;

	virtio_pci_set_driver_features(hw, features);
	device_features = virtio_pci_get_device_features(hw);
	if ((device_features & features) != features) {
		printf("Features error %llx\n", features);
		return -2;
	}

	status = virtio_pci_get_status(hw);
	status |= VIRTIO_STAT_FEATURES_OK;
	virtio_pci_set_status(hw, status);

	/* Read back to verify the FEATURES_OK bit */
	status = virtio_pci_get_status(hw);
	if ((status & VIRTIO_STAT_FEATURES_OK) != VIRTIO_STAT_FEATURES_OK)
		return -3;

	return 0;
}

void virtio_pci_print_common_cfg(virtio_pci_hw_t *hw)
{
#if VIRTIO_DEBUG
    volatile u32 *cap = (volatile u32 *)hw->common_cfg;
    for (int i = 0; i < sizeof(struct virtio_pci_common_cfg)/sizeof(u32); ++i) {
        VLOG("cap[%d]: 0x%08x\n", i, cap[i]);
    }

    for (int i = 0; i < 8; ++i) {
        u32 qsize = virtio_pci_get_queue_size(hw, i);
        if (qsize == 0) continue;

        u32 notify_off = virtio_pci_get_queue_notify_off(hw, i);
        u32 vsize = virtio_vring_size(qsize);
        VLOG("queue[%d] qsize: 0x%08x, vsize: 0x%08x, notify_off: 0x%08x\n", i, qsize, vsize, notify_off);
    }
    u64 features = virtio_pci_get_device_features(hw);
    VLOG("features: 0x%016llx\n", features);
#else
    (void)hw;
#endif
}

u32 virtio_pci_get_config(virtio_pci_hw_t *hw, int offset, int size)
{
    u32 val = 0;

    if (hw->device_cfg == NULL) {
        return 0;   // device has no device-specific config
    }

    u32 addr = (u32)hw->device_cfg;

    switch (size) {
	case 1:
		val = PCI_REG8(addr + offset);
		break;
	case 2:
		val = PCI_REG16(addr + offset);
		break;
	case 4:
		val = PCI_REG32(addr + offset);
		break;
	}

	return val;
}

int virtio_pci_setup_queue(virtio_pci_hw_t *hw, struct vring *vr)
{
    u16 notify_off;
    u32 desc_addr, avail_addr, used_addr;
    struct virtio_pci_common_cfg *cfg = hw->common_cfg;

	desc_addr = (u32)vr->desc;
	avail_addr = (u32)vr->avail;
	used_addr = (u32)vr->used;

    PCI_REG16(&cfg->queue_select) = vr->qid;
    dsb();
    PCI_REG16(&cfg->queue_size) = vr->size;
    PCI_REG32(&cfg->queue_desc_lo) = desc_addr;
    PCI_REG32(&cfg->queue_desc_hi) = 0;
    PCI_REG32(&cfg->queue_avail_lo) = avail_addr;
    PCI_REG32(&cfg->queue_avail_hi) = 0;
    PCI_REG32(&cfg->queue_used_lo) = used_addr;
    PCI_REG32(&cfg->queue_used_hi) = 0;
    dsb();

    notify_off = PCI_REG16(&cfg->queue_notify_off);
    vr->notify_addr = (void *)((u8 *)hw->notify_cfg +
				notify_off * hw->notify_off_multiplier);

    PCI_REG16(&cfg->queue_enable) = 1;

	printf("queue %u addresses:\n", vr->qid);
	printf("\t desc_addr: 0x%08x\n", desc_addr);
	printf("\t aval_addr: 0x%08x\n", avail_addr);
	printf("\t used_addr: 0x%08x\n", used_addr);
	printf("\t notify addr: %p (notify offset: %u)\n",
		vr->notify_addr, notify_off);

	return 0;
}
