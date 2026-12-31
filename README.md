# Brick

Standalone x86 / x86_64 virtual machine for Apple Silicon macOS (with an OS-agnostic guest ABI for future Linux/KVM support), running `AuroraCsm` inside `Hypervisor.framework` EL1 with:

- **Apple Silicon Hardware TSO** (`HV_SYS_REG_ACTLR_EL1` bit 1 `EnTSO`, zero `DMB ISH` barriers in the AArch64 JIT)
- **4 KiB Stage-2 IPA Granule** (`HV_IPA_GRANULE_4KB`, macOS 26+) paired with **Bare-metal EL1 4 KiB Hardware Shadow MMU** (`AuroraCsmHwMmu.c`, mapping guest x86/x64 linear addresses into `TTBR1_EL1` with `TG1=4KB`, 16-bit rolling ASIDs, and native 2 MiB L2 superpages)
- **Multi-vCPU SMP** (1–4 guest x86/x64 vCPUs via `HVC_VCPU_START`/`STOP`, per-vCPU `EnTSO=1`, per-vCPU 36 MiB `HwMmuArena` + 128 MiB JIT cache, and synchronized `CNTVCT_EL0` timers)
- **ARMv8.4+ Rosetta-class acceleration** (`FEAT_FlagM2`, `FEAT_AFP` with `FPCR.AH|NEP`, `FEAT_LSE` atomics, untrapped `CNTVCT_EL0` inline `RDTSC`)
- **Native macOS Desktop Frontend**: triple-buffered linear Metal `BGRA8Unorm` zero-swizzle display window (with identical-frame skip), PS/2 + xHCI HID keyboard/mouse capture, CoreAudio real-time PCM output, sparse raw SATA disk backing (with UEFI GPT FAT32 ESP boot), and `--net` networking (`vmnet` shared mode with automatic unprivileged `libslirp` NAT fallback for Windows 11's inbox Intel `e1000` driver)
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
│   │   ├── hyp_host.c       # CSM_HOST_OPS bridge over shared memory + HVC #0 + SMP AP bring-up
│   │   ├── freestanding.c   # ZeroMem/CopyMem/CompareMem/SetMem + C memory primitives
│   │   ├── guest.ld         # Linker script placing image at IPA 0x1_0000_0000
│   │   └── uefi_shim/       # Minimal EDK2 type shims for freestanding AuroraCsm build
│   ├── host/                # macOS Hypervisor.framework C VMM (libbrick.a) + Metal UI
│   │   ├── vm_hv.c          # Multi-vCPU VM lifecycle, ACTLR_EL1.EnTSO, HVC dispatcher
│   │   ├── mem.c            # 2 MiB-aligned hv_vm_map regions & TTBR0_EL1 table builder
│   │   ├── disk.c           # Read-only ISO + read/write raw HDD + sparse image creation
│   │   ├── input.c          # Thread-safe keyboard/mouse/serial RX ring buffers
│   │   ├── audio_ca.c       # Real-time CoreAudio AudioUnit PCM output
│   │   ├── net_vmnet.c      # macOS vmnet shared + unprivileged libslirp NAT bridge (e1000)
│   │   ├── fb_ppm.c         # Framebuffer snapshot & PPM export
│   │   └── ui_metal.m       # Native AppKit + Metal window with keyboard/mouse capture
│   └── cli/main.c           # Signed CLI runner
├── patches/aurora_csm/      # Atomic patches applied into build/aurora_csm_src/ at build time
├── third_party/mu/          # Shallow upstream aurora-silicon/mu submodule (pinned commit)
└── entitlements/            # com.apple.security.hypervisor entitlement
```

## Build & Run

Requires Xcode Command Line Tools (`xcrun clang`, `codesign`), Homebrew LLVM (`/opt/homebrew/opt/llvm/bin/{clang,llvm-objcopy}`, `/opt/homebrew/bin/ld.lld`), and **macOS 26+** on Apple Silicon (`libslirp` + `pkg-config` for unprivileged `--net`; `nasm` + `python3` for `make test`).

Initialize the pinned `aurora-silicon/mu` submodule (non-recursive — avoids pulling gigabytes of unrelated EDK2 submodules):

```sh
git submodule update --init third_party/mu
make -j8
make test
```

### Windows 11 x64 Install & Boot

Create a sparse 64 GiB raw disk image and boot the Windows 11 x64 ISO in the Metal window (UEFI mode exposes ICH9 AHCI 1.3 cleanly without duplicate legacy PIIX3 IDE disks):

```sh
./build/brick --create-hdd win11.img 64
./build/brick --iso /path/to/windows11.iso --hdd win11.img --ram 8192 --cpus 4 --boot uefi -v
```

Once installed, boot directly from the GPT EFI System Partition on `win11.img` (without the ISO, or with `--boot-order hdd`; default RAM is 8192 MiB; add `--net` for unprivileged `libslirp` / `vmnet` internet access):

```sh
./build/brick --hdd win11.img --ram 8192 --cpus 4 --boot uefi --net -v
```

### Metal Window Controls
- **Click inside window:** Capture pointer & keyboard (forwards `Cmd` as Windows key).
- **`Ctrl + Option`:** Release pointer capture.
- **`Cmd + F`** (when uncaptured): Toggle bilinear / nearest-neighbor pixel scaling.
- **`Cmd + Q` / Close window:** Stop VM cleanly and flush disks.

## Roadmap

- **Phase 1 (Complete):** Headless `Hypervisor.framework` EL1 + `ACTLR_EL1.EnTSO` + `AuroraCsmHwMmu` (`TG1=4KB`, 2 MiB superpages) + zero-copy disk & framebuffer capture.
- **Phase 2 (Complete):** Metal display window, PS/2 + xHCI HID keyboard/mouse capture, CoreAudio PCM output (`ICH6 HDA` / `SB16`), sparse raw HDD creation + read/write persistence, and `vmnet` shared networking bridge (`e1000`).
- **Phase 3 (Complete):** Multi-vCPU SMP (`--cpus 1..4` with per-vCPU `EnTSO=1` and `HwMmuArena`), upstream `aurora-silicon/mu` submodule + patch stack, Windows 11 24H2 x64 WinPE bring-up (`MOV CR2` JIT + 256-tick `RDTSC` floor), single-controller AHCI in UEFI mode (`DisableIde`), and UEFI GPT FAT32 ESP HDD boot (`bootmgfw.efi` + GPT partition handles).
- **Phase 4 (Complete — Windows 11 24H2 x64 Desktop + Internet):** `IA32_ARCH_CAPABILITIES` (`RDCL_NO`, 28× fewer global TLB flushes), 32 MiB HWMMU / 96+64 MiB 4-way JIT pools, cross-4 KiB-page straddling instruction JIT, full SSE1/SSE2/SSSE3/SSE4.1 + 64-bit MMX NEON JIT + `POPCNT`/`TZCNT`/`LZCNT`/`CRC32C` (patches `0004`–`0007`), upstream JIT zeroing-idiom `CMP WSP` → `CMP WZR, WZR` fix eliminating `dwm.exe` `0x8000FFFF` crashes (patch `0008`), smart interruptible BSP yield + zero-HVC shared-memory fast paths (~19× fewer HVCs, ~2,475 MIPS sustained interactive Windows 11), triple-buffered flicker-free Metal display, and unprivileged `libslirp` NAT networking with Windows 11's inbox `e1000` driver.
- **Phase 5 (Complete — 8 GiB RAM + Zero-Thrash JIT/HWMMU):** Default 8 GiB guest RAM (`--ram 8192`), exact 16 GiB HWMMU SMC 2 MiB-block & 4 KiB reverse-map surgical revocation (**196× fewer 2 MiB re-traps**), O(dirty) `MOV CR3` bloom clearing & 32-page sibling prefill (patch `0009`), 524K-slot 8-way compact JIT block cache + 128K `FastMap` + 4×126 MiB JIT caches + Ring-0 `STI` / 8-bit `LOCK` / 8+16-bit `ADC`/`SBB` / SSE4.2 `PCMPISTRI` JIT + lock-free `PM_TMR`/`HPET` reads (patch `0010`), zero-HVC shared `disk_size`/`net_info` caching, and per-HVC verbose telemetry.
