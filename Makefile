# Brick — x86/x86_64 VM on Apple Silicon via Hypervisor.framework + AuroraCsm

LLVM_BIN     ?= /opt/homebrew/opt/llvm/bin
GUEST_CC     := $(LLVM_BIN)/clang
GUEST_LD     := /opt/homebrew/bin/ld.lld
GUEST_OBJCPY := $(LLVM_BIN)/llvm-objcopy

HOST_CC      := xcrun clang
HOST_AR      := xcrun ar
CODESIGN     := /usr/bin/codesign

BUILD_DIR    := build
GUEST_OBJ    := $(BUILD_DIR)/obj-guest
HOST_OBJ     := $(BUILD_DIR)/obj-host

# Freestanding AArch64 EL1 flags (NO AURORA_CSM_HOST so CSM_HWMMU_EL1 & sysreg probes activate!)
GUEST_CFLAGS := --target=aarch64-none-elf -march=armv8.4-a \
                -ffreestanding -fno-builtin -fno-stack-protector -fno-pic -fno-pie \
                -fno-common -fno-asynchronous-unwind-tables -mcmodel=small -O3 -g \
                -Wall -Wextra -Wno-unused-function -Wno-unused-variable -Wno-unused-parameter \
                -Iinclude -Isrc/guest/uefi_shim -Ithird_party/aurora_csm

GUEST_ASFLAGS := --target=aarch64-none-elf -march=armv8.4-a -g -Iinclude

HOST_CFLAGS    := -std=c11 -mmacosx-version-min=26.0 -O2 -g -Wall -Wextra -Wno-unused-parameter \
                  -Iinclude -Isrc/host
HOST_OBJCFLAGS := -mmacosx-version-min=26.0 -O2 -g -Wall -Wextra -Wno-unused-parameter \
                  -Iinclude -Isrc/host
HOST_LDFLAGS   := -mmacosx-version-min=26.0 -framework Hypervisor -framework AudioToolbox -framework vmnet \
                  -framework AppKit -framework Metal -framework QuartzCore -framework Carbon

CSM_SRCS := \
	third_party/aurora_csm/AuroraCsmAcpi.c \
	third_party/aurora_csm/AuroraCsmAudioUsb.c \
	third_party/aurora_csm/AuroraCsmBios.c \
	third_party/aurora_csm/AuroraCsmCore.c \
	third_party/aurora_csm/AuroraCsmCpu.c \
	third_party/aurora_csm/AuroraCsmDevices.c \
	third_party/aurora_csm/AuroraCsmHwMmu.c \
	third_party/aurora_csm/AuroraCsmJitA64.c \
	third_party/aurora_csm/AuroraCsmMmu.c \
	third_party/aurora_csm/AuroraCsmNetPxe.c \
	third_party/aurora_csm/AuroraCsmSseFpu.c \
	third_party/aurora_csm/AuroraCsmStorage.c \
	third_party/aurora_csm/AuroraCsmUefi.c

GUEST_C_SRCS := \
	src/guest/freestanding.c \
	src/guest/hyp_host.c \
	$(CSM_SRCS)

GUEST_S_SRCS := \
	src/guest/boot_el1.S

GUEST_OBJS := \
	$(patsubst %.S,$(GUEST_OBJ)/%.o,$(GUEST_S_SRCS)) \
	$(patsubst %.c,$(GUEST_OBJ)/%.o,$(GUEST_C_SRCS))

HOST_LIB_SRCS := \
	src/host/mem.c \
	src/host/disk.c \
	src/host/fb_ppm.c \
	src/host/input.c \
	src/host/audio_ca.c \
	src/host/net_vmnet.c \
	src/host/vm_hv.c

HOST_LIB_OBJS := $(patsubst %.c,$(HOST_OBJ)/%.o,$(HOST_LIB_SRCS))
UI_OBJ        := $(HOST_OBJ)/src/host/ui_metal.o
CLI_OBJ       := $(HOST_OBJ)/src/cli/main.o

.PHONY: all clean test-isos test

all: $(BUILD_DIR)/brick-guest.bin $(BUILD_DIR)/libbrick.a $(BUILD_DIR)/brick

$(GUEST_OBJ)/%.o: %.S
	@mkdir -p $(dir $@)
	$(GUEST_CC) $(GUEST_ASFLAGS) -c $< -o $@

$(GUEST_OBJ)/%.o: %.c
	@mkdir -p $(dir $@)
	$(GUEST_CC) $(GUEST_CFLAGS) -c $< -o $@

$(BUILD_DIR)/brick-guest.elf: $(GUEST_OBJS) src/guest/guest.ld
	@mkdir -p $(BUILD_DIR)
	$(GUEST_LD) -T src/guest/guest.ld --gc-sections -Map=$(BUILD_DIR)/brick-guest.map -o $@ $(GUEST_OBJS)

$(BUILD_DIR)/brick-guest.bin: $(BUILD_DIR)/brick-guest.elf
	$(GUEST_OBJCPY) -O binary $< $@

$(HOST_OBJ)/%.o: %.c
	@mkdir -p $(dir $@)
	$(HOST_CC) $(HOST_CFLAGS) -c $< -o $@

$(HOST_OBJ)/%.o: %.m
	@mkdir -p $(dir $@)
	$(HOST_CC) $(HOST_OBJCFLAGS) -c $< -o $@

$(BUILD_DIR)/libbrick.a: $(HOST_LIB_OBJS)
	@mkdir -p $(BUILD_DIR)
	$(HOST_AR) rcs $@ $(HOST_LIB_OBJS)

$(BUILD_DIR)/brick: $(CLI_OBJ) $(UI_OBJ) $(BUILD_DIR)/libbrick.a entitlements/brick.entitlements
	$(HOST_CC) $(HOST_CFLAGS) $(CLI_OBJ) $(UI_OBJ) $(BUILD_DIR)/libbrick.a $(HOST_LDFLAGS) -o $@
	$(CODESIGN) --sign - --entitlements entitlements/brick.entitlements --force $@

test-isos:
	@mkdir -p $(BUILD_DIR)/isos
	python3 tools/build_e2e_isos.py $(BUILD_DIR)/isos

test: all test-isos
	@echo "=== Running E2E Legacy BIOS -> 64-bit Long Mode ISO (headless) ==="
	$(BUILD_DIR)/brick --headless --iso $(BUILD_DIR)/isos/e2e-legacy-csm.iso --ram 256 --boot bios --fb-ppm $(BUILD_DIR)/legacy.ppm -v
	@echo "=== Running E2E UEFI x64 ISO (headless) ==="
	$(BUILD_DIR)/brick --headless --iso $(BUILD_DIR)/isos/e2e-uefi-x64.iso --ram 256 --boot uefi --fb-ppm $(BUILD_DIR)/uefi.ppm -v
	@echo "=== Running E2E UEFI x64 ISO (4 GiB RAM, 4 KiB IPA granule, --no-audio) ==="
	$(BUILD_DIR)/brick --headless --iso $(BUILD_DIR)/isos/e2e-uefi-x64.iso --ram 4096 --boot uefi --no-audio -v

clean:
	rm -rf $(BUILD_DIR)
