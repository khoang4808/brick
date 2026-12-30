# Brick

Standalone x86 / x86_64 virtual machine for Apple Silicon macOS (with an OS-agnostic guest ABI for future Linux/KVM support), running unmodified `AuroraCsm` inside `Hypervisor.framework` EL1 with:

- **Apple Silicon Hardware TSO** (`HV_SYS_REG_ACTLR_EL1` bit 1 `EnTSO`, zero `DMB ISH` barriers in the AArch64 JIT)
- **Bare-metal EL1 4 KiB Hardware Shadow MMU** (`AuroraCsmHwMmu.c`, mapping guest x86/x64 linear addresses into `TTBR1_EL1` with `TG1=4KB`, 16-bit rolling ASIDs, and native 2 MiB L2 superpages)
- **ARMv8.4+ Rosetta-class acceleration** (`FEAT_FlagM2`, `FEAT_AFP` with `FPCR.AH|NEP`, `FEAT_LSE` atomics, untrapped `CNTVCT_EL0` inline `RDTSC`)
- **Clean C library (`libbrick`)** in `include/brick/brick.h` designed for both CLI usage and a future Swift/SwiftUI desktop shell

## Repository Layout

```text
brick/
├── include/brick/
│   ├── abi.h                # Shared host <-> guest EL1 IPA map & HVC #0 ABI
│   └── brick.h              # Public C API (libbrick) for CLI & future Swift UI
├── src/
│   ├── guest/               # Freestanding AArch64 EL1 runtime (compiled without AURORA_CSM_HOST)
│   │   ├── boot_el1.S       # EL1 entry, MAIR/TCR/TTBR0/SCTLR/VBAR setup, fallback panic vectors
│   │   ├── hyp_host.c       # CSM_HOST_OPS bridge over shared memory + HVC #0
│   │   ├── freestanding.c   # ZeroMem/CopyMem/CompareMem/SetMem + C memory primitives
│   │   ├── guest.ld         # Linker script placing image at IPA 0x1_0000_0000
│   │   └── uefi_shim/       # Minimal EDK2 type shims so AuroraCsm builds unmodified
│   ├── host/                # macOS Hypervisor.framework C VMM (libbrick.a)
│   │   ├── vm_hv.c          # VM/vCPU lifecycle, ACTLR_EL1.EnTSO, HVC dispatcher
│   │   ├── mem.c            # 2 MiB-aligned hv_vm_map regions & TTBR0_EL1 table builder
│   │   ├── disk.c           # Read-only ISO + read/write raw HDD backing
│   │   └── fb_ppm.c         # Framebuffer snapshot & PPM export
│   └── cli/main.c           # Signed CLI runner
├── third_party/aurora_csm/  # Unmodified upstream AuroraCsm (BSD-2-Clause-Patent)
├── entitlements/            # com.apple.security.hypervisor entitlement
└── tools/build_e2e_isos.py  # Generates Legacy BIOS + UEFI x64/IA32 E2E test ISOs
```

## Build & Run (Phase 1)

Requires Xcode Command Line Tools (`xcrun clang`, `codesign`), Homebrew LLVM (`/opt/homebrew/opt/llvm/bin/{clang,llvm-objcopy}`, `/opt/homebrew/bin/ld.lld`), and macOS 15+ on Apple Silicon (`nasm` + `python3` for `make test`).

```sh
make -j8
make test
```

Boot an ISO directly (e.g., 4 GiB RAM, UEFI x64, optional PPM framebuffer capture):

```sh
./build/brick --iso /path/to/windows11.iso --hdd /path/to/disk.img --ram 4096 --boot uefi -v
```

## Roadmap toward Windows 11 x64

- **Phase 1 (Complete):** Headless `Hypervisor.framework` EL1 + `ACTLR_EL1.EnTSO` + `AuroraCsmHwMmu` (`TG1=4KB`, 2 MiB superpages) + zero-copy disk & framebuffer capture; verified on Legacy BIOS -> 64-bit Long Mode, UEFI x64, UEFI IA32, 4 GiB RAM split, and `HV_IPA_GRANULE_4KB`.
- **Phase 2 (Interactive macOS Desktop):** Metal framebuffer window, keyboard/mouse -> `CSM_INPUT_EVENT` (PS/2 + xHCI HID tablet), CoreAudio PCM output (`CSM_AUDIO_HOST_OPS`), persistent SATA HDD images, and networking (`vmnet` or userspace SLIRP -> e1000).
- **Phase 3 (SMP & Windows 11 x64 Bring-Up):** Multi-vCPU `HVC_VCPU_START`/`STOP` (2–4 vCPUs with per-vCPU `EnTSO=1` and `HwMmuArena`), HLT idle sleep, Windows 11 x64 boot/install testing (UEFI x64 GOP, GPT/UDF/WIM boot, AHCI, ACPI, x86-64-v2 instructions, and optional vTPM 2.0 / Secure Boot stubs as needed).
