#include "riscv.h"
#include "virtio.h"
#include "virtio-mmio.h"
#include "printf/printf.h"

/*
 * The transport base is a parameter of every accessor: several virtio-mmio
 * devices share the bus, and each driver keeps its own base in its device
 * structure so an interrupt can ack the device that raised it.
 * (Do not reintroduce a file-global base here.)
 */

#define VTMO_ADDR(base, addr)   ((base) + (addr))
#define VTMO_REG(base, reg)     (*(volatile u32 *)VTMO_ADDR(base, reg))
#define VTMO_REG8(base, reg)    (*(volatile u8 *)VTMO_ADDR(base, reg))

void virtio_mmio_init(u32 base)
{
    VLOG("0x%08x\n", virtio_mmio_read_reg(base, VIRTIO_MMIO_MAGIC_VALUE));
    VLOG("0x%08x\n", virtio_mmio_read_reg(base, VIRTIO_MMIO_VERSION));
    VLOG("0x%08x\n", virtio_mmio_read_reg(base, VIRTIO_MMIO_DEVICE_ID));
    VLOG("0x%08x\n", virtio_mmio_read_reg(base, VIRTIO_MMIO_VENDOR_ID));
}

u32 virtio_mmio_read_reg(u32 base, u32 addr)
{
    return VTMO_REG(base, addr);
}

u8 virtio_mmio_read_reg8(u32 base, u32 addr)
{
    return VTMO_REG8(base, addr);
}

u32 virtio_mmio_get_status(u32 base)
{
    return VTMO_REG(base, VIRTIO_MMIO_STATUS);
}

void virtio_mmio_set_status(u32 base, u32 status)
{
    VTMO_REG(base, VIRTIO_MMIO_STATUS) = status;
}

void virtio_mmio_reset_device(u32 base)
{
	virtio_mmio_set_status(base, 0);
}

u64 virtio_mmio_get_host_features(u32 base)
{
    // Read the full 64-bit device features field
	u64 features = 0;
	VTMO_REG(base, VIRTIO_MMIO_HOST_FEATURES_SEL) = 0;
	dsb();
	features = VTMO_REG(base, VIRTIO_MMIO_HOST_FEATURES);

	VTMO_REG(base, VIRTIO_MMIO_HOST_FEATURES_SEL) = 1;
	dsb();
	features |= ((u64)VTMO_REG(base, VIRTIO_MMIO_HOST_FEATURES) << 32);

	return features;
}

void virtio_mmio_set_guest_features(u32 base, u64 features)
{
    u32 f0 = features & 0xFFFFFFFF;
    u32 f1 = (features >> 32) & 0xFFFFFFFF;

    // DriverFeatures* not DeviceFeatures*: writing the device selector here
    // makes both words land in the low 32 bits, silently losing VERSION_1
    VTMO_REG(base, VIRTIO_MMIO_GUEST_FEATURES_SEL) = 0;
	dsb();
    VTMO_REG(base, VIRTIO_MMIO_GUEST_FEATURES) = f0;

    VTMO_REG(base, VIRTIO_MMIO_GUEST_FEATURES_SEL) = 1;
	dsb();
    VTMO_REG(base, VIRTIO_MMIO_GUEST_FEATURES) = f1;
}

int virtio_mmio_get_queue_ready(u32 base, int qnum)
{
    VTMO_REG(base, VIRTIO_MMIO_QUEUE_SEL) = qnum;
	dsb();

    return VTMO_REG(base, VIRTIO_MMIO_QUEUE_READY);
}

void virtio_mmio_set_queue_ready(u32 base, int qnum)
{
    VTMO_REG(base, VIRTIO_MMIO_QUEUE_SEL) = qnum;
	dsb();

    VTMO_REG(base, VIRTIO_MMIO_QUEUE_READY) = 1;
}

int virtio_mmio_get_queue_size(u32 base, int qnum)
{
    VTMO_REG(base, VIRTIO_MMIO_QUEUE_SEL) = qnum;
	dsb();
    return VTMO_REG(base, VIRTIO_MMIO_QUEUE_NUM_MAX);
}

void virtio_mmio_set_queue_size(u32 base, int qnum, u32 qsize)
{
    VTMO_REG(base, VIRTIO_MMIO_QUEUE_SEL) = qnum;
	dsb();

    VTMO_REG(base, VIRTIO_MMIO_QUEUE_NUM) = qsize;
}

void virtio_mmio_set_queue_addr(u32 base, int qnum, struct vring *vr)
{
    VTMO_REG(base, VIRTIO_MMIO_QUEUE_SEL) = qnum;
	dsb();

    // packed ring: descriptor ring / driver area / device area
    u32 desc  = vr->packed ? (u32)vr->pdesc        : (u32)vr->desc;
    u32 avail = vr->packed ? (u32)vr->driver_event : (u32)vr->avail;
    u32 used  = vr->packed ? (u32)vr->device_event : (u32)vr->used;

    VTMO_REG(base, VIRTIO_MMIO_QUEUE_DESC_LOW) = desc;
    VTMO_REG(base, VIRTIO_MMIO_QUEUE_DESC_HIGH) = 0;
    VTMO_REG(base, VIRTIO_MMIO_QUEUE_AVAIL_LOW) = avail;
    VTMO_REG(base, VIRTIO_MMIO_QUEUE_AVAIL_HIGH) = 0;
    VTMO_REG(base, VIRTIO_MMIO_QUEUE_USED_LOW) = used;
    VTMO_REG(base, VIRTIO_MMIO_QUEUE_USED_HIGH) = 0;
}

void virtio_mmio_set_notify(u32 base, int qnum)
{
    VTMO_REG(base, VIRTIO_MMIO_QUEUE_NOTIFY) = qnum;
	dsb();
}

void virtio_mmio_set_ack(u32 base)
{
    u32 status = VTMO_REG(base, VIRTIO_MMIO_INTERRUPT_STATUS);
    VTMO_REG(base, VIRTIO_MMIO_INTERRUPT_ACK) = status & 0x3;
	dsb();
}
