# Brick — x86/x86_64 VM on Apple Silicon via Hypervisor.framework + AuroraCsm

LLVM_BIN     ?= /opt/homebrew/opt/llvm/bin
GUEST_CC     := $(LLVM_BIN)/clang
GUEST_LD     := /opt/homebrew/bin/ld.lld
GUEST_OBJCPY := $(LLVM_BIN)/llvm-objcopy

HOST_CC      := xcrun clang
HOST_AR      := xcrun ar
CODESIGN     := /usr/bin/codesign

BUILD_DIR       := build
GUEST_OBJ       := $(BUILD_DIR)/obj-guest
HOST_OBJ        := $(BUILD_DIR)/obj-host

AURORA_UPSTREAM := third_party/mu/Silicon/Apple/AppleSiliconPkg/Application/AuroraCsm
AURORA_PATCHES  := $(sort $(wildcard patches/aurora_csm/*.patch))
AURORA_SRC      := $(BUILD_DIR)/aurora_csm_src
AURORA_STAMP    := $(AURORA_SRC)/.patched.stamp

# Freestanding AArch64 EL1 flags (NO AURORA_CSM_HOST so CSM_HWMMU_EL1 & sysreg probes activate!)
GUEST_CFLAGS := --target=aarch64-none-elf -march=armv8.4-a \
                -ffreestanding -fno-builtin -fno-stack-protector -fno-pic -fno-pie \
                -fno-common -fno-asynchronous-unwind-tables -mcmodel=small -O3 -g -MMD -MP \
                -Wall -Wextra -Wno-unused-function -Wno-unused-variable -Wno-unused-parameter \
                -Iinclude -Isrc/guest/uefi_shim -I$(AURORA_SRC)

GUEST_ASFLAGS := --target=aarch64-none-elf -march=armv8.4-a -g -Iinclude

SLIRP_CFLAGS   := $(shell pkg-config --exists slirp 2>/dev/null && printf '%s ' -DBRICK_HAVE_SLIRP && pkg-config --cflags slirp)
SLIRP_LIBS     := $(shell pkg-config --exists slirp 2>/dev/null && pkg-config --libs slirp)

HOST_CFLAGS    := -std=c11 -mmacosx-version-min=26.0 -O2 -g -MMD -MP -Wall -Wextra -Wno-unused-parameter \
                  -Iinclude -Isrc/host $(SLIRP_CFLAGS)
HOST_OBJCFLAGS := -mmacosx-version-min=26.0 -O2 -g -MMD -MP -Wall -Wextra -Wno-unused-parameter \
                  -Iinclude -Isrc/host
HOST_LDFLAGS   := -mmacosx-version-min=26.0 -framework Hypervisor -framework AudioToolbox -framework vmnet \
                  -framework AppKit -framework Metal -framework QuartzCore -framework Carbon $(SLIRP_LIBS)

CSM_NAMES := \
	AuroraCsmAcpi.c \
	AuroraCsmAudioUsb.c \
	AuroraCsmBios.c \
	AuroraCsmCore.c \
	AuroraCsmCpu.c \
	AuroraCsmDevices.c \
	AuroraCsmHwMmu.c \
	AuroraCsmJitA64.c \
	AuroraCsmMmu.c \
	AuroraCsmNetPxe.c \
	AuroraCsmSseFpu.c \
	AuroraCsmStorage.c \
	AuroraCsmUefi.c

CSM_SRCS      := $(addprefix $(AURORA_SRC)/,$(CSM_NAMES))
CSM_OBJS      := $(patsubst $(AURORA_SRC)/%.c,$(GUEST_OBJ)/aurora_csm/%.o,$(CSM_SRCS))

GUEST_LOCAL_C := \
	src/guest/freestanding.c \
	src/guest/hyp_host.c

GUEST_S_SRCS  := \
	src/guest/boot_el1.S

GUEST_OBJS := \
	$(patsubst %.S,$(GUEST_OBJ)/%.o,$(GUEST_S_SRCS)) \
	$(patsubst %.c,$(GUEST_OBJ)/%.o,$(GUEST_LOCAL_C)) \
	$(CSM_OBJS)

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

.PHONY: all clean test-isos test aurora-src

all: $(BUILD_DIR)/brick-guest.bin $(BUILD_DIR)/libbrick.a $(BUILD_DIR)/brick

aurora-src: $(AURORA_STAMP)

$(AURORA_STAMP): $(wildcard $(AURORA_UPSTREAM)/*.c $(AURORA_UPSTREAM)/*.h $(AURORA_UPSTREAM)/*.inc) $(AURORA_PATCHES)
	@if [ ! -f "$(AURORA_UPSTREAM)/AuroraCsmCore.c" ]; then \
		echo "Error: AuroraCsm submodule not initialized."; \
		echo "Run: git submodule update --init third_party/mu"; \
		exit 1; \
	fi
	@rm -rf $(AURORA_SRC).tmp
	@mkdir -p $(AURORA_SRC).tmp $(AURORA_SRC)
	@cp $(AURORA_UPSTREAM)/*.c $(AURORA_UPSTREAM)/*.h $(AURORA_UPSTREAM)/*.inc $(AURORA_SRC).tmp/
	@for p in $(AURORA_PATCHES); do \
		echo "  PATCH  $$p"; \
		patch -p1 -d $(AURORA_SRC).tmp --batch --forward --silent -r - < "$$p" || exit 1; \
	done
	@for f in $(AURORA_SRC).tmp/*; do \
		b=$$(basename "$$f"); \
		if [ ! -f "$(AURORA_SRC)/$$b" ] || ! cmp -s "$$f" "$(AURORA_SRC)/$$b"; then \
			cp "$$f" "$(AURORA_SRC)/$$b"; \
		fi; \
	done
	@rm -rf $(AURORA_SRC).tmp
	@touch $@

$(CSM_SRCS): $(AURORA_STAMP)

$(GUEST_OBJ)/%.o: %.S
	@mkdir -p $(dir $@)
	$(GUEST_CC) $(GUEST_ASFLAGS) -c $< -o $@

$(GUEST_OBJ)/src/guest/%.o: src/guest/%.c $(AURORA_STAMP)
	@mkdir -p $(dir $@)
	$(GUEST_CC) $(GUEST_CFLAGS) -c $< -o $@

$(GUEST_OBJ)/aurora_csm/%.o: $(AURORA_SRC)/%.c $(AURORA_STAMP)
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
	@if [ ! -f "$(AURORA_UPSTREAM)/tests/build_e2e_isos.py" ]; then \
		echo "Error: AuroraCsm submodule not initialized."; \
		echo "Run: git submodule update --init third_party/mu"; \
		exit 1; \
	fi
	@mkdir -p $(BUILD_DIR)/isos
	python3 $(AURORA_UPSTREAM)/tests/build_e2e_isos.py $(BUILD_DIR)/isos

test: all test-isos
	@echo "=== Running E2E Legacy BIOS -> 64-bit Long Mode ISO (1 vCPU, headless) ==="
	$(BUILD_DIR)/brick --headless --iso $(BUILD_DIR)/isos/e2e-legacy-csm.iso --ram 256 --cpus 1 --boot bios --fb-ppm $(BUILD_DIR)/legacy.ppm -v
	@echo "=== Running E2E UEFI x64 ISO (2 vCPUs SMP, headless) ==="
	$(BUILD_DIR)/brick --headless --iso $(BUILD_DIR)/isos/e2e-uefi-x64.iso --ram 256 --cpus 2 --boot uefi --fb-ppm $(BUILD_DIR)/uefi.ppm -v
	@echo "=== Running E2E UEFI x64 ISO (8 GiB RAM, 6 vCPUs SMP, 4 KiB IPA granule, --no-audio) ==="
	$(BUILD_DIR)/brick --headless --iso $(BUILD_DIR)/isos/e2e-uefi-x64.iso --ram 8192 --cpus 6 --boot uefi --no-audio -v

clean:
	rm -rf $(BUILD_DIR)

-include $(GUEST_OBJS:.o=.d) $(HOST_LIB_OBJS:.o=.d) $(UI_OBJ:.o=.d) $(CLI_OBJ:.o=.d)
