# tools
PREFIX 		= riscv-none-elf-
CC 			= $(PREFIX)gcc
OBJDUMP 	= $(PREFIX)objdump
OBJCOPY 	= $(PREFIX)objcopy
SZ 			= $(PREFIX)size
FE 			= $(PREFIX)readelf

ifeq ($(OS),Windows_NT)
# Windows has no /dev/zero-aware dd; use the busybox from Build-Tools
DD			= busybox dd
else
DD			= dd
endif

# LBA4K=1 adds 4 KiB logical/physical block size to the nvme device
ifeq ($(LBA4K),1)
NVME_LBA_OPT = ,logical_block_size=4096,physical_block_size=4096
else
NVME_LBA_OPT =
endif

# 	32b only
ABI = -mabi=ilp32 -march=rv32imac_zicsr_zifencei

BUILD_DIR  	= build
SOURCE_DIR	= source
BIN_NAME	= $(BUILD_DIR)/demo

all: DIR $(BIN_NAME).elf

DEBUG ?= 0
DEBUG_STAMP = $(BUILD_DIR)/.debug-$(DEBUG)

CFLAGS = ${ABI} -Wall -O2
CFLAGS += -Werror -Wfatal-errors
CFLAGS += -funroll-all-loops -fno-common
CFLAGS += -std=c99 -fno-builtin -fno-strict-aliasing
CFLAGS += -fmessage-length=0 -fstack-usage -Wstack-usage=4096
CFLAGS += -ffunction-sections -fdata-sections
CFLAGS += --static -nostdlib -nodefaultlibs
CFLAGS += -fno-builtin-printf -DPRINTF_INCLUDE_CONFIG_H=1 -DD_CLOCK_RATE=10000000
CFLAGS += -Iinclude -Isource/cpu -Isource/driver -Isource/library -Isource/platform
CFLAGS += -Isource/driver/pcie -Isource/nvme -Isource/cli

ifneq ($(DEBUG),0)
CFLAGS += -DPCI_DEBUG=1
endif

LDFLAGS = -nostartfiles -ffunction-sections -fdata-sections -Tqemu.lds ${ABI} \
	-Wl,-Map,${BIN_NAME}.map -Wl,--gc-sections

SRCS = 	$(SOURCE_DIR)/driver/ns16550.c \
		$(SOURCE_DIR)/driver/pcie/pci.c \
		$(SOURCE_DIR)/nvme/nvme.c \
		$(SOURCE_DIR)/nvme/nvme_caps.c \
		$(SOURCE_DIR)/nvme/nvme_test.c \
		$(SOURCE_DIR)/nvme/nvme_cli.c \
		$(SOURCE_DIR)/cli/cli.c \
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

$(BUILD_DIR)/nvme.img:
	@mkdir -p $(BUILD_DIR)
	${DD} if=/dev/zero of=$@ bs=1M count=16

qemu: ${BIN_NAME}.elf $(BUILD_DIR)/nvme.img
	exec qemu-system-riscv32 -nographic -machine virt,aclint=on,aia=aplic-imsic -net none \
  		-chardev stdio,id=con,mux=on -serial chardev:con -monitor chardev:con -smp 1 \
  		-drive if=none,id=nvme0,file=$(BUILD_DIR)/nvme.img,format=raw \
  		-device nvme,drive=nvme0,serial=deadbeef,bus=pcie.0,addr=4$(NVME_LBA_OPT) \
  		-bios ${BIN_NAME}.bin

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