# Brick

Standalone x86 / x86_64 virtual machine for Apple Silicon macOS (with an OS-agnostic guest ABI for future Linux/KVM support), running unmodified `AuroraCsm` inside `Hypervisor.framework` EL1 with:

- **Apple Silicon Hardware TSO** (`HV_SYS_REG_ACTLR_EL1` bit 1 `EnTSO`, zero `DMB ISH` barriers in the AArch64 JIT)
- **4 KiB Stage-2 IPA Granule** (`HV_IPA_GRANULE_4KB`, macOS 26+) paired with **Bare-metal EL1 4 KiB Hardware Shadow MMU** (`AuroraCsmHwMmu.c`, mapping guest x86/x64 linear addresses into `TTBR1_EL1` with `TG1=4KB`, 16-bit rolling ASIDs, and native 2 MiB L2 superpages)
- **ARMv8.4+ Rosetta-class acceleration** (`FEAT_FlagM2`, `FEAT_AFP` with `FPCR.AH|NEP`, `FEAT_LSE` atomics, untrapped `CNTVCT_EL0` inline `RDTSC`)
- **Native macOS Desktop Frontend**: Metal `BGRA8Unorm` zero-swizzle display window, PS/2 + xHCI HID keyboard/mouse capture, CoreAudio real-time PCM output, sparse raw SATA/IDE disk backing, and optional `vmnet` shared networking
- **Clean C library (`libbrick`)** in `include/brick/brick.h` designed for both CLI usage and a future Swift/SwiftUI desktop shell

## Repository Layout

```text
brick/
├── include/brick/
│   ├── abi.h                # Shared host <-> guest EL1 IPA map & HVC #0 ABI
│   ├── brick.h              # Public C API (libbrick) for CLI & future Swift UI
│   └── ui.h                 # Native Metal/AppKit window frontend header
├── src/
│   ├── guest/               # Freestanding AArch64 EL1 runtime (compiled without AURORA_CSM_HOST)
│   │   ├── boot_el1.S       # EL1 entry, MAIR/TCR/TTBR0/SCTLR/VBAR setup, fallback panic vectors
│   │   ├── hyp_host.c       # CSM_HOST_OPS bridge over shared memory + HVC #0
│   │   ├── freestanding.c   # ZeroMem/CopyMem/CompareMem/SetMem + C memory primitives
│   │   ├── guest.ld         # Linker script placing image at IPA 0x1_0000_0000
│   │   └── uefi_shim/       # Minimal EDK2 type shims so AuroraCsm builds unmodified
│   ├── host/                # macOS Hypervisor.framework C VMM (libbrick.a) + Metal UI
│   │   ├── vm_hv.c          # VM/vCPU lifecycle, ACTLR_EL1.EnTSO, HVC dispatcher
│   │   ├── mem.c            # 2 MiB-aligned hv_vm_map regions & TTBR0_EL1 table builder
│   │   ├── disk.c           # Read-only ISO + read/write raw HDD + sparse image creation
│   │   ├── input.c          # Thread-safe keyboard/mouse/serial RX ring buffers
│   │   ├── audio_ca.c       # Real-time CoreAudio AudioUnit PCM output
│   │   ├── net_vmnet.c      # macOS vmnet.framework shared NAT bridge (for guest e1000)
│   │   ├── fb_ppm.c         # Framebuffer snapshot & PPM export
│   │   └── ui_metal.m       # Native AppKit + Metal window with keyboard/mouse capture
│   └── cli/main.c           # Signed CLI runner
├── third_party/aurora_csm/  # Unmodified upstream AuroraCsm (BSD-2-Clause-Patent)
├── entitlements/            # com.apple.security.hypervisor entitlement
└── tools/build_e2e_isos.py  # Generates Legacy BIOS + UEFI x64/IA32 E2E test ISOs
```

## Build & Run

Requires Xcode Command Line Tools (`xcrun clang`, `codesign`), Homebrew LLVM (`/opt/homebrew/opt/llvm/bin/{clang,llvm-objcopy}`, `/opt/homebrew/bin/ld.lld`), and **macOS 26+** on Apple Silicon (`nasm` + `python3` for `make test`).

```sh
make -j8
make test
```

Create a sparse 64 GiB raw disk image and boot an ISO interactively in the Metal window:

```sh
./build/brick --create-hdd win11.img 64
./build/brick --iso /path/to/windows11.iso --hdd win11.img --ram 4096 --boot uefi -v
```

### Metal Window Controls
- **Click inside window:** Capture pointer & keyboard (forwards `Cmd` as Windows key).
- **`Ctrl + Option`:** Release pointer capture.
- **`Cmd + F`** (when uncaptured): Toggle bilinear / nearest-neighbor pixel scaling.
- **`Cmd + Q` / Close window:** Stop VM cleanly and flush disks.

## Roadmap toward Windows 11 x64

- **Phase 1 (Complete):** Headless `Hypervisor.framework` EL1 + `ACTLR_EL1.EnTSO` + `AuroraCsmHwMmu` (`TG1=4KB`, 2 MiB superpages) + zero-copy disk & framebuffer capture.
- **Phase 2 (Complete):** Metal display window, PS/2 + xHCI HID keyboard/mouse capture, CoreAudio PCM output (`ICH6 HDA` / `SB16`), sparse raw HDD creation + read/write persistence, and `vmnet` shared networking bridge (`e1000`).
- **Phase 3 (Next — SMP & Windows 11 x64 Bring-Up):** Multi-vCPU `HVC_VCPU_START`/`STOP` (2–4 vCPUs with per-vCPU `EnTSO=1` and `HwMmuArena`), live Windows 11 x64 ISO boot/install testing (`bootmgfw.efi` -> `winload.efi` -> `ntoskrnl.exe`), and any missing Windows 11 UEFI/ACPI/CPU/TPM2 requirements.
