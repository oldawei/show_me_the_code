# tools
PREFIX 		= riscv-none-elf-
CC 			= $(PREFIX)gcc
CPP			= $(PREFIX)cpp
OBJDUMP 	= $(PREFIX)objdump
OBJCOPY 	= $(PREFIX)objcopy
AR 			= $(PREFIX)ar
AS			= $(PREFIX)as
SZ 			= $(PREFIX)size
FE 			= $(PREFIX)readelf
GDB			= $(PREFIX)gdb
LD			= $(PREFIX)ld

ifeq ($(OS),Windows_NT)
DD			= busybox dd
else
DD			= dd
endif

# 	32b only
ABI = -mabi=ilp32 -march=rv32imac_zicsr_zifencei

BUILD_DIR  	= build
SOURCE_DIR	= source
BIN_NAME	= $(BUILD_DIR)/demo

all: DIR $(BIN_NAME).elf

# make DEBUG=1 adds the driver's verbose per-request logging. A stamp file
# records the value so toggling it rebuilds every object automatically.
DEBUG ?= 0
DEBUG_STAMP = $(BUILD_DIR)/.debug-$(DEBUG)

# make PACKED=1 offers VIRTIO_F_RING_PACKED on every virtio device, so the
# driver negotiates the packed virtqueue layout instead of the split one
ifeq ($(PACKED),1)
VIRTIO_PACKED_OPT = ,packed=on
else
VIRTIO_PACKED_OPT =
endif

CFLAGS = ${ABI} -Wall -O2
CFLAGS += -Werror -Wfatal-errors
CFLAGS += -funroll-all-loops -fno-common
CFLAGS += -std=c99 -fno-builtin -fno-strict-aliasing
CFLAGS += -fmessage-length=0 -fstack-usage -Wstack-usage=2048
CFLAGS += -ffunction-sections -fdata-sections
CFLAGS += --static -nostdlib -nodefaultlibs
#CFLAGS += -g3 -gdwarf-2
CFLAGS += -fno-builtin-printf -DPRINTF_INCLUDE_CONFIG_H=1 -DD_CLOCK_RATE=10000000
CFLAGS += -Iinclude -Isource/cpu -Isource/driver -Isource/library -Isource/platform
CFLAGS += -Isource/driver/virtio -Isource/driver/pcie

ifneq ($(DEBUG),0)
CFLAGS += -DVIRTIO_DEBUG=1 -DPCI_DEBUG=1
endif

LDFLAGS = -nostartfiles -ffunction-sections -fdata-sections -Tqemu.lds ${ABI} \
	-Wl,-Map,${BIN_NAME}.map -Wl,--gc-sections

SRCS = 	$(SOURCE_DIR)/driver/ns16550.c \
		$(SOURCE_DIR)/driver/cfiflash.c \
		$(SOURCE_DIR)/driver/rtc-goldfish.c \
		$(SOURCE_DIR)/driver/virtio/virtio-ring.c \
		$(SOURCE_DIR)/driver/virtio/virtio-mmio.c \
		$(SOURCE_DIR)/driver/virtio/virtio-rng.c \
		$(SOURCE_DIR)/driver/virtio/virtio-blk.c \
		$(SOURCE_DIR)/driver/virtio/virtio-net.c \
		$(SOURCE_DIR)/driver/virtio/virtio-pci.c \
		$(SOURCE_DIR)/driver/virtio/virtio-pci-rng.c \
		$(SOURCE_DIR)/driver/virtio/virtio-pci-blk.c \
		$(SOURCE_DIR)/driver/virtio/virtio-pci-net.c \
		$(SOURCE_DIR)/driver/pcie/pci.c \
		$(SOURCE_DIR)/cpu/riscv32.c \
		$(SOURCE_DIR)/platform/aplic.c \
		$(SOURCE_DIR)/platform/aclint_mtimer.c \
		$(SOURCE_DIR)/platform/imsic.c \
		$(SOURCE_DIR)/platform/riscv-virt.c \
		$(SOURCE_DIR)/library/printf/printf.c \
		$(SOURCE_DIR)/main.c

ASMS = $(SOURCE_DIR)/cpu/start.S

OBJS = $(SRCS:%.c=$(BUILD_DIR)/%.o) $(ASMS:%.S=$(BUILD_DIR)/%.o)
DEPS = $(SRCS:%.c=$(BUILD_DIR)/%.d) $(ASMS:%.S=$(BUILD_DIR)/%.d)
-include $(DEPS)

$(BUILD_DIR)/flash.img:
	${DD} if=/dev/zero of=$@ bs=32M count=1

$(BUILD_DIR)/blk.img:
	#${DD} if=/dev/zero of=$@ bs=64M count=1
	${DD} if=/dev/urandom of=$@ bs=64M count=1

# The qemu recipes start with "exec" so Ctrl+C (and timeout) terminates
# QEMU itself instead of leaving an orphan that still holds tap0.
qemu: ${BIN_NAME}.elf $(BUILD_DIR)/flash.img $(BUILD_DIR)/blk.img
	exec qemu-system-riscv32 -nographic -machine virt,aclint=on,aia=aplic-imsic -net none \
  		-chardev stdio,id=con,mux=on -serial chardev:con -smp 1 \
  		-global virtio-mmio.force-legacy=false \
  		-device virtio-rng-pci,bus=pcie.0,addr=1$(VIRTIO_PACKED_OPT) \
  		-drive file=$(BUILD_DIR)/blk.img,if=none,format=raw,id=x0 \
  		-device virtio-blk-pci,drive=x0,bus=pcie.0,addr=2$(VIRTIO_PACKED_OPT) \
  		-netdev tap,id=net0,ifname=tap0 \
  		-object filter-dump,id=net0,netdev=net0,file=$(BUILD_DIR)/packets.pcap \
  		-device virtio-net-pci,netdev=net0,mac=02:ca:fe:f0:0d:01,bus=pcie.0,addr=3$(VIRTIO_PACKED_OPT) \
  		-mon chardev=con,mode=readline -bios ${BIN_NAME}.bin \
  		-drive if=pflash,file=$(BUILD_DIR)/flash.img,format=raw,index=1

# same as qemu, but with a socket netdev back end (no tap driver needed)
qemu-socket: ${BIN_NAME}.elf $(BUILD_DIR)/flash.img $(BUILD_DIR)/blk.img
	exec qemu-system-riscv32 -nographic -machine virt,aclint=on,aia=aplic-imsic -net none \
  		-chardev stdio,id=con,mux=on -serial chardev:con -smp 1 \
  		-global virtio-mmio.force-legacy=false \
  		-device virtio-rng-pci,bus=pcie.0,addr=1$(VIRTIO_PACKED_OPT) \
  		-drive file=$(BUILD_DIR)/blk.img,if=none,format=raw,id=x0 \
  		-device virtio-blk-pci,drive=x0,bus=pcie.0,addr=2$(VIRTIO_PACKED_OPT) \
  		-netdev socket,id=net0,listen=127.0.0.1:12345 \
  		-object filter-dump,id=net0,netdev=net0,file=$(BUILD_DIR)/packets.pcap \
  		-device virtio-net-pci,netdev=net0,mac=02:ca:fe:f0:0d:01,bus=pcie.0,addr=3$(VIRTIO_PACKED_OPT) \
  		-mon chardev=con,mode=readline -bios ${BIN_NAME}.bin \
  		-drive if=pflash,file=$(BUILD_DIR)/flash.img,format=raw,index=1

# virtio-mmio run case: rng / blk / net are attached to the virtio-mmio
# transports (0x10001000, 0x10002000, 0x10003000) instead of PCI.
qemu-mmio: ${BIN_NAME}.elf $(BUILD_DIR)/blk.img
	exec qemu-system-riscv32 -nographic -machine virt,aclint=on,aia=aplic-imsic -smp 1 \
		-chardev stdio,id=con,mux=on -serial chardev:con \
		-global virtio-mmio.force-legacy=false \
		-device virtio-rng-device,bus=virtio-mmio-bus.0$(VIRTIO_PACKED_OPT) \
		-drive file=$(BUILD_DIR)/blk.img,if=none,format=raw,id=x0 \
		-device virtio-blk-device,drive=x0,bus=virtio-mmio-bus.1$(VIRTIO_PACKED_OPT) \
		-netdev tap,id=net0,ifname=tap0 \
		-object filter-dump,id=net0,netdev=net0,file=$(BUILD_DIR)/packets.pcap \
		-device virtio-net-device,netdev=net0,mac=02:ca:fe:f0:0d:01,bus=virtio-mmio-bus.2$(VIRTIO_PACKED_OPT) \
		-mon chardev=con,mode=readline -bios ${BIN_NAME}.bin

# same as qemu-mmio, but with a socket netdev back end
qemu-mmio-socket: ${BIN_NAME}.elf $(BUILD_DIR)/blk.img
	exec qemu-system-riscv32 -nographic -machine virt,aclint=on,aia=aplic-imsic -smp 1 \
		-chardev stdio,id=con,mux=on -serial chardev:con \
		-global virtio-mmio.force-legacy=false \
		-device virtio-rng-device,bus=virtio-mmio-bus.0$(VIRTIO_PACKED_OPT) \
		-drive file=$(BUILD_DIR)/blk.img,if=none,format=raw,id=x0 \
		-device virtio-blk-device,drive=x0,bus=virtio-mmio-bus.1$(VIRTIO_PACKED_OPT) \
		-netdev socket,id=net0,listen=127.0.0.1:12345 \
		-object filter-dump,id=net0,netdev=net0,file=$(BUILD_DIR)/packets.pcap \
		-device virtio-net-device,netdev=net0,mac=02:ca:fe:f0:0d:01,bus=virtio-mmio-bus.2$(VIRTIO_PACKED_OPT) \
		-mon chardev=con,mode=readline -bios ${BIN_NAME}.bin

${BIN_NAME}.elf: $(OBJS) qemu.lds Makefile
	@echo link $@
	@$(CC) $(LDFLAGS) $(OBJS) -o $@

	@echo generate ${BIN_NAME}.bin
	@$(OBJCOPY) -O binary -S $@ ${BIN_NAME}.bin

	@echo generate ${BIN_NAME}.asm
	@$(OBJDUMP) -S -dt $@ > ${BIN_NAME}.asm

	@echo 'File Size:'
	$(SZ) $@

	@echo 'File Headers:'
	$(FE) -l $@

$(DEBUG_STAMP):
	@mkdir -p $(BUILD_DIR)
	@rm -f $(BUILD_DIR)/.debug-*
	@touch $@

$(BUILD_DIR)/%.o: %.c Makefile $(DEBUG_STAMP)
	@mkdir -p $(@D)
	@echo building $<
	@$(CC) $(CFLAGS) -MMD -MP -c $< -o $@

$(BUILD_DIR)/%.o: %.S Makefile $(DEBUG_STAMP)
	@mkdir -p $(@D)
	@echo building $<
	@$(CC) $(CFLAGS) -MMD -MP -c $< -o $@


DIR:
	@mkdir -p ${BUILD_DIR} > /dev/null 2>&1

clean:
	rm -rf $(BUILD_DIR)
