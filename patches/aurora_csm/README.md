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
