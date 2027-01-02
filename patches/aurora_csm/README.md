# AuroraCsm Patch Stack

Brick pins upstream `AuroraCsm` via the shallow git submodule at `third_party/mu`
(`https://github.com/aurora-silicon/mu.git`, pinned to commit
`63c114a126ffb70a4dd19c58a75d2da78100a77c`,
`Silicon/Apple/AppleSiliconPkg/Application/AuroraCsm/`, license `BSD-2-Clause-Patent`),
which includes pinned `XMM0..XMM15` in `V16..V31`, SSE2/SSE3 NEON JIT lowering, the SMP
`JitShouldBreakForIrq` fix, VGA BAR2 DISPI/WDDM/VSync/G7_ACCEL2D hooks, and NT6 PS/2
wheel probing with atomic packet enqueue.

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

5. **`0005-jit-cmov16.patch`**
   - Adds 16-bit `CMOVcc` (`66 0F 40..4F`) JIT lowering and flag-liveness prescan support
     (the SSE2 integer/shift/unpack/shuffle ops previously in patch 0005 were upstreamed in
     `d8cd191673` on top of pinned `XMM0..XMM15`).

6. **`0006-jit-cross-page-and-hot-scalar-ops.patch`**
   - Adds non-faulting cross-4 KiB-page straddling instruction fetch and translation in
     `CsmJitRunBurst`/`JitTranslateBlock` with dual-page SMC (`PageGen2`) and CR3/TLB
     (`CrossTlbGen`) coherency, eliminating 10–20M/10s interpreter fallbacks on instructions
     crossing 4 KiB page boundaries.
   - Adds JIT support for 8/16-bit variable-CL shifts/rotates (`0xD2`/`0xD3`), 16-bit
     `BT`/`BTS`/`BTR`/`BTC` (`0F A3/AB/B3/BB/BA`), 8/16-bit `[LOCK] CMPXCHG` (`0F B0`/`B1`),
     `POPCNT` (`F3 0F B8`), `TZCNT`/`LZCNT` (`F3 0F BC`/`BD`), hardware ARMv8.4 `CRC32C`
     (`F2 0F 38 F0/F1`), `PUSHFQ`/`PUSHFD` (`0x9C`), and multi-byte NOPs including CET
     `RDSSP`/`ENDBR64` (`0F 18..1F`).

7. **`0007-jit-sse41-ssse3-and-mmx.patch`**
   - Adds native AArch64 NEON JIT fast paths on pinned `XMM0..XMM15` (`V16..V31`) for hot
     Windows 11 WARP/DWM/DirectWrite SSSE3, SSE4.1, and 64-bit MMX instructions (the SSE1/SSE2
     FP/pack/mul/shift ops previously in patch 0007 were upstreamed in `d8cd191673`):
     - **SSE4.1 / SSSE3**: `PINSRB/D/Q`, `PEXTRB/W/D/Q`, `EXTRACTPS`, `PMULDQ`, `PMULLD`,
       `PMOVZX*`/`PMOVSX*`, `PMIN*`/`PMAX*` (`SB`/`SD`/`UW`/`UD`), `PSHUFB`, `PABSB/W/D`,
       `PACKUSDW`, `PCMPEQQ`, `PCMPGTQ`, `PBLENDVB`/`BLENDVPS`/`BLENDVPD`,
       `BLENDPS`/`BLENDPD`/`PBLENDW`, `PALIGNR`, `ROUNDPS`/`ROUNDPD`/`ROUNDSS`/`ROUNDSD`,
       `PTEST`, `MOVNTDQA`.
     - **64-bit MMX** & `MOV r/m, Sreg` (`0x8C`): `MOVQ`/`MOVD`, `MOVQ2DQ`/`MOVDQ2Q`, `EMMS`,
       `PADDB/W/D/Q`, `PSUBB/W/D/Q`, `PAND/PANDN/POR/PXOR`, `PCMPEQ*/PCMPGT*`, `PUNPCKL*/H*`,
       `PACK*`, `PMULLW`/`PMULHW`/`PMULHUW`/`PMADDWD`/`PMULUDQ`, `PMIN*`/`PMAX*`, `PAVG*`,
       `PSHUFW`, `PSHUFB`, `PMOVMSKB`, `PINSRW`/`PEXTRW`, and immediate/variable `PSRL`/`PSRA`/`PSLL`
       (with zero-`NZCV`-clobber NEON `UQXTN`+`UMIN` shift-count saturation).

8. **`0008-jit-fix-zero-idiom-cmp-wzr-and-nzcv-hygiene.patch`**
   - Fixes a critical upstream `AuroraCsmJitA64.c` bug in `EmitAluDirectRegReg()` where the
     `XOR reg, reg` / `SUB reg, reg` zeroing idiom emitted `EmitCmpImm12(E, FALSE, A64_XZR, 0)`
     when `E->NeedNzcv` was true. On ARM64, `SUBS (immediate)` interprets `Rn=31` as `WSP`
     (stack pointer) rather than `WZR`, setting `ZF=0` whenever `SP != 0` — causing Windows 11
     `dwmcore.dll` (`+0x14c761: sub rax, rax; jne`) to branch into `ModuleFailFastForHRESULT`
     (`0x8000FFFF`) and repeatedly crash `dwm.exe` on mouse movement. Fixed by emitting
     `EmitCmpReg(E, FALSE, A64_XZR, A64_XZR)` (`SUBS WZR, WZR, WZR`), which unconditionally
     sets `N=0, Z=1, C=1, V=0`.
   - Replaces MXCSR rounding-mode `TST`+`B.NE` bails (`CVTSD2SI`/`CVTSS2SI`, `CVTPS2DQ`,
     `CVTPD2DQ`) with `UBFX`+`CBNZ`, replaces the SSE variable-shift `CMP X0, #64; CSEL` clamp
     with NEON `UQXTN`+`UMIN` so live `NZCV` is never clobbered, and calls `JitDiscardVirtCc(E)`
     when `POPCNT` or `PTEST` flags are dead.

9. **`0009-hwmmu-exact-smc-tracking-and-fast-cr3.patch`**
   - Eliminates 1 GiB modulo aliasing in `AuroraCsmHwMmu.c`'s SMC write-tracking bloom filter
     (which previously caused ~7,200 full `HwMmuResetAll()` global shadow-tree flushes per vCPU
     during an 8 GiB Windows 11 boot) by tracking writable 2 MiB kernel superpages in an exact
     16 GiB bitmap + 4,096-entry L2 slot table (`GlobalWritten2M`) and writable 4 KiB kernel
     pages in an exact 16 GiB bitmap + 131K-entry 4-way reverse map (`GlobalWritten4KRev[32768][4]`)
     with a `GlobalL3BaseVa` surgical L3 pool scan fallback — revoking only the single matching
     L2/L3 entry with `tlbi vaae1` (reducing `fills2M` re-traps by **196×**, from 267k to 1.36k).
   - Adds a 512-byte dirty-word summary bitmap (`LocalWrittenSummary[64]`) so `HwMmuResetLocal()`
     clears `LocalWrittenBloom` in O(dirty words) on `MOV CR3` instead of zeroing 32 KiB per
     context switch.
   - Skips the `UserL0` walk on upper-half kernel `INVLPG`, widens the sibling zero-walk shadow-PTE
     prefill window from 16 to 32 pages (128 KiB), expands `ExTable` to 4,096 pages (2.09M entries),
     and serializes `SmcCodeMarkRing[256]` writes on SMP with `M->SmcRingLock`.

10. **`0010-jit-scale-cache-and-hot-win11-ops.patch`**
    - Eliminates desktop JIT code-cache thrashing (previously 37–68 full cache resets and ~43M
      block recompilations in 60s on Windows 11) by compacting `CSM_JIT_BLOCK` (160B → 88B via
      32-bit `CodeBase` word offsets and 12-bit same-page target offsets), scaling the block cache
      4× to **524,288 slots** (`65,536 sets × 8 ways` with second-chance clock replacement and
      improved hash mixing), doubling `FastMap` to **128K slots** (`JIT_FASTMAP_BITS = 17`),
      expanding all BSP and AP JIT code caches to **126 MiB**, recovering cross-page shared-DLL
      blocks across `MOV CR3` via `PhysPage2Idx`, and batching `JitUnpatchCrossChains` I-cache
      invalidations.
    - Adds JIT fast paths for top measured Windows 11 desktop unjitted opcodes (verified across
      267,080/267,080 JIT-vs-Interpreter differential cases):
      - Ring-0 `STI` (`0xFB`): inline no-op when `IF=1`, inline `IF=1` when `LapicIrrMaxVec |
        IrqCheckPending == 0`, bailing to interpreter only when an IRQ is actually pending
        (paired with `PicUpdateCascade` setting `IrqCheckPending` for legacy PIC).
      - 8-bit `LOCK` atomics via `LDAXRB`/`STLXRB`: `LOCK INC/DEC m8` (`0xFE /0,/1`),
        `LOCK ALU m8, imm8` (`0x80`), and `LOCK ALU m8, r8` (`0x00/08/20/28/30`).
      - 8-bit & 16-bit `ADC`/`SBB` (`0x10..15`, `0x18..1D`, `0x80..83 /2,/3`).
      - SSE4.2 `PCMPISTRI` (`66 0F 3A 63`, all 32 `EqualEach` 8-bit & 16-bit variants using
        branchless AArch64 NEON `CMEQ`+`SHRN`+`RBIT`+`CLZ`).
    - Adds lock-free fast paths in `AuroraCsmDevices.c` for ACPI `PM_TMR` (`0x0608..0x060B`) and
      running `HPET` main counter (`0x0F0`) reads so AP vCPUs never stall behind `CsmDevLock`
      during disk I/O.

11. **`0011-smp-8-vcpus-topology-and-contention-tuning.patch`**
    - Scales `CSM_MAX_VCPUS` from `4` to **`8`** across `AuroraCsmMachine.h` (`HwMmuArena[CSM_MAX_VCPUS]`),
      fixes `CPUID 0x01:EBX[23:16]` (`MaxIds = next_pow2(N) = 8` for 5–8 vCPUs) and `CPUID 0x0B`
      SubLeaf 1 `EAX` package shift (`3` bits for 5–8 vCPUs) in `AuroraCsmMmu.c`.
    - Places `gStaticJitCtx[CSM_MAX_VCPUS]` and `gHwMmuState[CSM_MAX_VCPUS]` in `.noinit` on EL1
      so unused vCPU slots cost 0 ms boot zeroing and 0 bytes physical RSS.
    - Adds `ApIdle` and `WakeVcpu` hooks in `CSM_HOST_OPS` for KVM-style hybrid spin-then-sleep
      idle on APs and BSP with instant IPI/NMI/INIT/SIPI and AHCI deferred-completion wakeups,
      replaces the 32-iteration `LapicHighestBit256` bit scan with `31 - __builtin_clz`, widens
      SMP JIT bursts from `16384` to `32768` insns, and runs BSP LAPIC timer ticks lock-free
      while throttling full `CsmDevLock` device polling on SMP to 250 µs (4 kHz) unless AHCI
      has pending work.

12. **`0012-smp-exact-jit-smc-idle-and-hot-sse42.patch`**
    - Replaces per-vCPU 8,192-slot `PageGen` (which suffered 256:1 physical-page modulo aliasing
      at 8 GiB RAM) with a single shared exact 16 GiB `gSharedPageGen[4194304]` table in `.noinit`
      plus monotonic per-vCPU `CompiledPageBmp` / `CompiledGlobalBmp` bitmaps and split
      `LocalSmcGen` / `GlobalSmcGen` counters so SMC writes only notify vCPUs that actually
      compiled from that page and user-space SMC never invalidates kernel `GlobalKeyGen` entries.
    - Expands `SmcCodeMarkRing` from `256` to `4096` entries (eliminating ring-overflow HWMMU
      global flushes on waking APs), switches `JitMarkCodePage` local `TlbWrite` invalidation to
      `TlbWriteDirty` bitmap iteration, raises AP timer-clamped idle sleep cap to 10 ms (with
      300 µs halt-poll spin and CAS `HostSleeping: 1 -> 2` wakeup deduplication), cutting idle
      `YIELD`/`VCPU_WK` HVCs by ~35%.
    - Adds JIT fast paths for top 6-vCPU Windows 11 fallbacks (verified 77,763/77,763 bit-exact
      against the interpreter): all 4 SSE4.2 `PCMPISTRI` (`66 0F 3A 63`) aggregation modes
      (`EqualAny`, signed/unsigned `Ranges`, `EqualEach`, `EqualOrdered` in 8/16-bit NEON),
      SSSE3 `PMADDUBSW` (`66 0F 38 04`), and Ring-0 `RDMSR` (`0F 32`, covering `MPERF`/`APERF`/
      `SPEC_CTRL`/`APIC_BASE`/`EFER`/`FS_BASE`/`GS_BASE`/`KERNEL_GS_BASE`/`TSC_AUX`).

13. **`0013-jit-pmtmr-surgical-cross-chains-and-split-exec-bloom.patch`**
    - Replaces the single-hash 64K-bit `ExecVaBloom` with split 2-hash 128K-bit
      `ExecUserBloom` / `ExecKernBloom` filters so data-page and user-space `INVLPG` instructions
      no longer false-positive into bumping `TlbGlobalGen` and wiping kernel `GlobalCrossChains`.
    - Tracks `DstPhysIdx` / `DstPhysIdx2` on every `CSM_JIT_CROSS_CHAIN` + a 1,024-entry
      `SmcGlobalRing` so kernel SMC writes surgically unpatch only matching chains (`UnpGlb`
      cut by ~66%).
    - Adds a 7-instruction Ring-0 `IN EAX, DX` (`0xED`) JIT fast path for ACPI `PM_TMR` (`0x0608`)
      using `CNTVCT_EL0` + precomputed 64-bit `UMULH` reciprocal, eliminating ~4.7M interpreter
      fallbacks during Windows 11 boot and HAL timing loops (and adds centered runtime-stub
      support for >128 MiB caches if ever configured).

14. **`0014-display-1280x720-gop-vbe-edid.patch`**
    - Defaults UEFI GOP (`gGopModes[0]`) and Bochs BGA (`BgaRegs[1..2]`) to **1280×720×32 (16:9)**
      in `AuroraCsmUefi.c` and `AuroraCsmDevices.c`.
    - Updates the pre-assembled 16-bit Legacy VGA / VBE 3.0 Option ROM (`AuroraCsmVgaRom.h`) to
      advertise VBE mode `0x0142` (`1280×720×32`) and a CEA-861 `1280×720 @ 60Hz` 16:9 preferred
      EDID (`48cm × 27cm`, 74.25 MHz, product ID `0x0002`) so Windows `BasicDisplay.sys` boots
      natively into 1280×720 rather than downgrading to 1024×768 / 800×600, while keeping standard
      legacy VBE modes (including `0x0115` `800×600×32`) in `vbe_mode_table` for direct `INT 10h`
      callers.

15. **`0015-isa-aesni-pclmulqdq-shani.patch`**
    - Adds full Intel SDM interpreter + native Apple Silicon ARMv8 Crypto Extension JIT lowering
      for all 14 **AES-NI**, **PCLMULQDQ**, and **SHA-NI** instructions:
      - **AES-NI / PCLMULQDQ**: `AESIMC`, `AESENC`, `AESENCLAST`, `AESDEC`, `AESDECLAST`,
        `AESKEYGENASSIST`, and `PCLMULQDQ` (lowered via `AESE`/`AESMC`, `AESD`/`AESIMC`, `PMULL`/
        `PMULL2` with exact 128-bit endianness/round-key semantics).
      - **SHA-NI**: `SHA1NEXTE`, `SHA1MSG1`, `SHA1MSG2`, `SHA1RNDS4`, `SHA256RNDS2` (2-round
        extraction via lanes 2..3 of `SHA256H`/`SHA256H2`), `SHA256MSG1` (`SHA256SU0`), and
        `SHA256MSG2` (`SHA256SU1`).
    - Probes `ID_AA64ISAR0_EL1` (`FeatAes`, `FeatSha1`, `FeatSha2`) at JIT init, advertises
      `CPUID.01H:ECX[1]` (`PCLMULQDQ`), `CPUID.01H:ECX[25]` (`AES`), and `CPUID.07H.0:EBX[29]`
      (`SHA`), and verified 899/899 bit-exact against FIPS-197 (AES-128) and FIPS-180-4
      (SHA-1/SHA-256) test vectors.

16. **`0016-isa-xsave-avx-avx2-fma3-f16c-bmi-interp.patch`**
    - Adds `CSM_XMM YmmHi[16]` to `CSM_CPU_STATE` (`AuroraCsmMachine.h`), implements full
      `XSAVE`/`XSAVEOPT`/`XRSTOR` (`AuroraCsmSseFpu.c`, including 64-byte alignment, `XSTATE_BV`/
      `XCOMP_BV`/reserved-byte `#GP` validation, `YMM_Hi128` at `+576`, and init-state reset),
      and enforces `CR4.OSXSAVE` and `XCR0` validation in `XGETBV`/`XSETBV` (`AuroraCsmCpu.c`).
    - Adds a complete VEX (`0xC4`/`0xC5`, with 32-bit `LES`/`LDS` disambiguation) interpreter in
      `AuroraCsmVex.inc` covering **BMI1** (`ANDN`, `BEXTR`, `BLSI`, `BLSMSK`, `BLSR`),
      **BMI2** (`BZHI`, `MULX`, `PDEP`, `PEXT`, `RORX`, `SARX`, `SHLX`, `SHRX`), **F16C**
      (`VCVTPH2PS`, `VCVTPS2PH`), all 30 **FMA3** opcodes (`96..BF`, W0/W1, L0/L1, single-rounding
      ARM64 `fmadd`), and complete **AVX / AVX2** (128/256-bit Map 1/2/3 ALU, all 32 `VCMP`
      predicates, broadcasts, cross-lane permutes, masked loads/stores, variable shifts, VSIB
      gathers, `VZEROUPPER`/`VZEROALL`, `VAES*`, `VPCLMULQDQ`).
    - Exposes full x86-64-v3 `CPUID` leaves in `AuroraCsmMmu.c`: Leaf `0x00` max leaf `0x0D`;
      Leaf `0x01:ECX` `FMA(12)`, `MOVBE(22)`, `XSAVE(26)`, dynamic `OSXSAVE(27)`, `AVX(28)`,
      `F16C(29)`; Leaf `0x07.0:EBX` `BMI1(3)`, `AVX2(5)`, `BMI2(8)`; Leaf `0x0D` SubLeaves `0..2`
      (`XSAVEOPT`, `YMM_Hi128` size 256 at offset 576); Leaf `0x80000001:ECX` `ABM/LZCNT(5)`.

17. **`0017-jit-vex-avx-avx2-fma3-f16c-bmi-movbe.patch`**
    - Adds native AArch64 NEON / FMA / Crypto / GPR JIT lowering in `AuroraCsmJitVexA64.inc`
      (included from `AuroraCsmJitA64.c`) for `MOVBE`, **BMI1/BMI2** (`RORX`, `SHLX`, `SARX`,
      `SHRX`, `MULX`, `ANDN`, `BLSR`, `BLSMSK`, `BLSI`, `BZHI`), `VZEROUPPER`/`VZEROALL`, and
      128-bit & 256-bit **AVX / AVX2 / FMA3 / F16C / VAES / VPCLMULQDQ** across VEX Maps 1, 2,
      and 3 (verified 2,979/2,979 VEX + 899/899 Crypto + 4,942/4,942 core JIT differential cases
      with 0 failures).
    - Keeps `XMM0..15` permanently pinned in `V16..V31` and `YmmHi[0..15]` in L1-hot
      `CSM_CPU_STATE`, uses single-instruction fault-atomic `LDP Q`/`STP Q` with HWMMU ExTable
      tracking for 256-bit memory operands, keys JIT blocks on `AvxReady` (`CR4.OSXSAVE` +
      `XCR0[2:1]==3` + `!CR0.TS` + `!CR0.EM`), and wires VEX/BMI/MOVBE flag liveness into
      `JitPrescanFlagLiveness`.

18. **`0018-jit-vex-prescan-atomic-ldp-and-df-diag.patch`**
    - Tightens `JitPrescanFlagLiveness` in `AuroraCsmJitA64.c` so VEX Maps 1–3, BMI1/2,
      AES-NI/SHA-NI, and SSE4.1 `ROUND*` match `JitTranslateOne`/`JitTranslateVex` 1-to-1
      (verified 179,328/179,328 encodings across 64-bit AVX+HWMMU, 64-bit SSE-only, and 32-bit
      with 0 mismatches), preventing dead-flag elision from scanning past unsupported VEX
      instructions or missing bail-capable instructions.
    - Stages 256-bit `VMOV*`/`VMOVNTDQA` `LDP Q` loads through scratch `V4/V5` before writing
      pinned `V16..V31` so cross-page Data Aborts never partially corrupt `XMM[dst]`, flushes
      `VirtCc` before `MULX` operand loads, and enriches `CsmDeliverPendingException` triple-fault
      logging with originating/escalated vectors, `CR3`, `RSP`, `CPL`, `TR`, and `IDTR`.

19. **`0019-hda-rirb-batch-irq-and-24bit-pcm.patch`**
    - Fixes Windows 11 Intel ICH6 HDA audio initialization (`X` in taskbar / zero PCM output
      when `hdaudbus.sys` sets `RINTCNT = 0xC0`) in `AuroraCsmAudioUsb.c`: asserts `RIRBSTS.RINTFL`
      when `HdaProcessCorb()` finishes draining a CORB command batch with pending RIRB responses
      (per Intel HDA 1.0a Sec 4.4.2.2 RIRB response interrupt timeout), preventing IRQ-driven
      codec enumeration from stalling after 10 verbs.
    - Adds 8-bit and 20/24/32-bit MSB-justified container PCM-to-S16 conversion in `CsmHdaTick()`
      so all advertised HDA codec sample depths render cleanly through CoreAudio.

20. **`0020-jit-crosspage-recovery-rdmsr-and-hot-vex-bmi2-ops.patch`**
    - Eliminates cross-page JIT code-cache thrashing across `MOV CR3` context switches (previously
      causing 54 full 126 MiB code-cache resets in 6 minutes on Windows 11 + Geekbench 7):
      `JitLookupBlock()` now performs a non-faulting `CsmLinearTranslate()` fallback when
      `TlbExec[NextLin]` missed after a `MOV CR3`, recovering `CrossTlbGen` in place with zero
      bytes leaked into `CodeUsed`, and `JitTranslateBlock()` reuses any exact-key slot before
      allocating a new way.
    - Fixes the Ring-0 `RDMSR` fast-path shift bug (`EmitMovz(..., 0xC000u, 16u)` → `1u`, which
      previously caused 100% of `0xC000_xxxx` MSR reads including `IA32_KERNEL_GS_BASE` to bail
      720k+ times/min) and adds `0x10A` (`IA32_ARCH_CAPABILITIES`) and `0x1A0` (`IA32_MISC_ENABLE`).
    - Adds native AArch64 NEON / GPR JIT lowering and exact 1-to-1 `JitPrescanFlagLiveness` rules
      (verified 179,328/179,328 prescan encodings and 3,776/3,776 VEX/scalar differential tests,
      0 failures) for the top measured Windows 11 & Geekbench 7 fallbacks:
      - **BMI1/BMI2**: `PDEP` (`F2 0F 38 F5`, branchless set-bit-only loop, zero `NZCV` clobber),
        `PEXT` (`F3 0F 38 F5`), and `BEXTR` (`00 0F 38 F7`).
      - **x86 Scalar**: `JRCXZ`/`JECXZ` (`0xE3`, direct chaining), `LAHF` (`0x9F`), `SAHF` (`0x9E`),
        `[LOCK] XCHG r/m8, r8` (`0x86`), and fault-atomic `POP r/m64/32` (`0x8F /0`, exact post-pop
        `RSP` EA).
      - **VEX Map 1 Moves**: `VMOVLPS`/`VMOVLPD`/`VMOVHLPS` (`0F 12/13`) and `VMOVHPS`/`VMOVHPD`/
        `VMOVLHPS` (`0F 16/17`).
      - **VEX Map 2 & Legacy SSSE3**: `VPSIGNB/W/D` (`08..0A`), `VPHADDW/D/SW` (`01..03`),
        `VPHSUBW/D/SW` (`05..07`), `VPMULHRSW` (`0B`, exact widening `SMULL`+`RSHRN #15`),
        `VPERMILPS`/`VPERMILPD` variable (`0C/0D`), `VPMASKMOVD/Q` (`8C/8E`) and `VMASKMOVPS/PD`
        (`2C..2F`, race-free per-lane conditional stores), plus matching legacy `66 0F 38 01..0B`.
      - **VEX Map 3 & Legacy SSE4.1/4.2**: `VINSERTPS`/`INSERTPS` (`21`), unfused bit-exact
        `VDPPS`/`DPPS` (`40`) and `VDPPD`/`DPPD` (`41`), and `VPCMPISTRI` (`63`, sharing the
        native NEON `EmitPcmpistriBody`).
