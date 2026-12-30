# AuroraCsm Patch Stack

Brick pins upstream `AuroraCsm` via the shallow git submodule at `third_party/mu`
(`https://github.com/aurora-silicon/mu.git`, pinned to commit
`449acaddf7f5741ae86060d55ff71dd26f4c974b`,
`Silicon/Apple/AppleSiliconPkg/Application/AuroraCsm/`, license `BSD-2-Clause-Patent`).

During `make`, the pristine submodule files are staged into `build/aurora_csm_src/`
and patched in lexical order using the patches in this directory, keeping
`third_party/mu` completely clean and reproducible until explicitly bumped.

## Active Patches

1. **`0001-win11-jit-mov-cr2-and-rdtsc-floor.patch`**
   - Adds Ring-0 `MOV r, CR2` / `MOV CR2, r` JIT fast path in `AuroraCsmJitA64.c`
     (used as serializing fences in Windows 11 24H2 `ntoskrnl!HalpTimerReadCounterPair`).
   - Raises same-tick `RDTSC`/`RDTSCP` monotonic floor from `24` to `256` ticks in
     `AuroraCsmJitA64.c` and `AuroraCsmMmu.c` so Windows 11's `MaxTscDelta` calibration
     does not undershoot a single 24 MHz `CNTVCT_EL0` tick (100 emulated TSC ticks).

2. **`0002-disable-legacy-ide-option.patch`**
   - Adds `CSM_HOST_OPS.DisableIde` so UEFI guests expose ICH9 AHCI 1.3 (`00:1F.2`)
     as the single storage controller without duplicating disks through legacy PIIX3 IDE (`00:01.1`).

3. **`0003-uefi-gpt-hdd-esp-boot.patch`**
   - Parses GPT partition tables on `CSM_DRIVE_HDD`, mounts the FAT12/16/32 EFI System
     Partition (`{C12A7328-F81F-11D2-BA4B-00A0C93EC93B}`), and exposes UEFI `BlockIo` /
     `DiskIo` / `DevicePath` (`Acpi/Pci(1F,2)/Sata(1,FFFF,0)/HD(...,GPT,PartGuid)`)
     handles for every GPT partition (fixing CD-ROM to `Sata(0,FFFF,0)`).
   - Supports booting `\EFI\Microsoft\Boot\bootmgfw.efi` (and `\EFI\BOOT\BOOTX64.EFI`)
     directly from a GPT HDD and prefers UEFI GPT over Legacy BIOS protective MBR in `CSM_BOOT_AUTO`.

4. **`0004-win11-perf-arch-caps-and-hwmmu-pools.patch`**
   - Advertises `CPUID.07.0:EDX[29]` and `MSR 0x10A` (`IA32_ARCH_CAPABILITIES`: `RDCL_NO`,
     `SKIP_L1DFL_VMENTRY`, `SSB_NO`, `MDS_NO`, `TAA_NO`) so Windows 11 24H2 disables Meltdown
     KVA Shadowing (`CR3` + `CR4.PGE` global TLB flush on every syscall/IRQ), cutting global
     HWMMU flushes by ~28×.
   - Skips redundant `HwMmuResetAll` on already-empty shadow trees and expands per-vCPU HWMMU
     pools (32 MiB arena, 1.57M ExTable entries, 16K non-global kernel PTE slots), 4-way JIT
     block associativity (128K blocks/vCPU), and 96 MiB BSP / 64 MiB AP JIT caches.

5. **`0005-jit-sse2-integer-shifts-unpack-and-cmov16.patch`**
   - Adds native AArch64 NEON JIT fast paths (plus flag-liveness prescanning) for hot Windows 11
     SSE2/SHA-256/WARP/DWM opcodes: `MOVNTPS`/`MOVNTPD`, `MOVHLPS`/`MOVLPS`/`MOVLPD`/`MOVLHPS`/
     `MOVHPS`/`MOVHPD`, `PADDB/W/D/Q`, `PSUBB/W/D/Q`, `PCMPEQB/W/D`, `PCMPGTB/W/D`, `PMULLW`,
     `PUNPCKL*/H*`, `PSRLW/D/Q`, `PSRAW/D`, `PSLLW/D/Q`, `PSRLDQ`/`PSLLDQ`, `PSHUFD`, `SHUFPS`,
     and 16-bit `CMOVcc`.
