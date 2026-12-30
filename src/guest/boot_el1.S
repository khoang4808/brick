/*
 * Brick - Freestanding AArch64 EL1 Guest Entry & Fallback Vector Table.
 *
 * Entered at EL1h with Stage-1 MMU off, X0 = vcpu_id (0 = BSP, 1..3 = AP).
 * Configures MAIR_EL1, TCR_EL1 (48-bit 4 KiB TTBR0, EPD1=1 for AuroraCsmHwMmu),
 * TTBR0_EL1 (host-built 1:1 identity map), CPACR_EL1 (FP/NEON), VBAR_EL1,
 * TPIDR_EL0, enables Stage-1 MMU + caches, zeros .bss on vCPU 0, and enters
 * brick_guest_main(vcpu_id).
 */

#define BRICK_IPA_GUEST_BASE    0x100000000
#define BRICK_IPA_GUEST_SIZE    0x008000000
#define BRICK_IPA_SHARED_BASE   0x108000000
#define BRICK_VCPU_STACK_SHIFT  18          /* 256 KiB per vCPU */

/* Offsets in brick_shared_t */
#define SH_OFF_TTBR0_ROOT_PA    8
#define SH_OFF_MAIR_EL1         16

#define BRICK_HVC_EXIT          0x01
#define BRICK_HVC_PANIC         0x02

.section .text.boot, "ax"
.global _start
.type _start, %function
_start:
    /* Preserve vcpu_id in x19 */
    mov     x19, x0

    /* Mask all asynchronous exceptions and use SP_EL1 */
    msr     daifset, #0xf
    msr     spsel, #1

    /* Store vcpu_id in TPIDR_EL0 (read by AuroraCsm CsmGetVcpuId) */
    msr     tpidr_el0, x19

    /* Enable FP/SIMD/NEON at EL0/EL1 (CPACR_EL1.FPEN = 0b11) */
    mov     x1, #(3 << 20)
    msr     cpacr_el1, x1

    /* Install fallback EL1 exception vector table (within +/-128 MiB of HwMmuVecPage) */
    adrp    x1, brick_el1_vectors
    add     x1, x1, :lo12:brick_el1_vectors
    msr     vbar_el1, x1

    /* Load host-prepared MAIR_EL1 and TTBR0_EL1 root from brick_shared_t */
    movz    x20, #0x0800, lsl #16
    movk    x20, #0x0001, lsl #32       /* x20 = 0x1_0800_0000 (BRICK_IPA_SHARED_BASE) */
    ldr     x1, [x20, #SH_OFF_MAIR_EL1]
    msr     mair_el1, x1
    ldr     x1, [x20, #SH_OFF_TTBR0_ROOT_PA]
    msr     ttbr0_el1, x1
    msr     ttbr1_el1, xzr

    /*
     * Build TCR_EL1 dynamically from ID_AA64MMFR0_EL1:
     *   T0SZ  = 16 (48-bit VA, 4-level 4 KiB walk)
     *   EPD0  = 0  (TTBR0 enabled)
     *   IRGN0 = 1, ORGN0 = 1 (Normal WB RA WA), SH0 = 3 (Inner Shareable), TG0 = 0 (4 KiB)
     *   T1SZ  = 16, A1 = 1, EPD1 = 1 (TTBR1 disabled initially for AuroraCsmHwMmu!),
     *   IRGN1 = 1, ORGN1 = 1, SH1 = 3, TG1 = 2 (4 KiB)
     *   IPS   = min(PARange, 5)
     *   AS    = 1 if 16-bit ASID supported
     */
    mrs     x2, id_aa64mmfr0_el1
    and     x3, x2, #0xf                /* PARange */
    cmp     x3, #5
    b.le    1f
    mov     x3, #5
1:
    /* Base constant: TG1=2(30) | SH1=3(28) | ORGN1=1(26) | IRGN1=1(24) |
     *                EPD1=1(23) | A1=1(22) | T1SZ=16(16) |
     *                TG0=0(14) | SH0=3(12) | ORGN0=1(10) | IRGN0=1(8) | T0SZ=16(0)
     * Value = 0xB5D03510
     */
    movz    x1, #0x3510
    movk    x1, #0xB5D0, lsl #16
    orr     x1, x1, x3, lsl #32         /* IPS */

    ubfx    x4, x2, #4, #4              /* ASIDBits */
    cmp     x4, #2
    b.ne    2f
    orr     x1, x1, #(1 << 36)          /* AS = 1 (16-bit ASID) */
2:
    msr     tcr_el1, x1

    /* Synchronize and clear TLB / I-cache before enabling MMU */
    dsb     sy
    isb
    tlbi    vmalle1
    ic      iallu
    dsb     sy
    isb

    /* Enable Stage-1 MMU (M=1), D-cache (C=1), I-cache (I=1); clear A, SA, SA0, WXN, E0E, EE */
    mrs     x1, sctlr_el1
    movz    x2, #0x001A                 /* A(1) | SA(3) | SA0(4) */
    movk    x2, #0x0308, lsl #16        /* WXN(19) | E0E(24) | EE(25) */
    bic     x1, x1, x2
    movz    x2, #0x1005                 /* M(0) | C(2) | I(12) */
    orr     x1, x1, x2
    msr     sctlr_el1, x1
    isb

    /* Set per-vCPU stack top: (BRICK_IPA_GUEST_BASE + BRICK_IPA_GUEST_SIZE) - (vcpu_id << 18) */
    movz    x1, #0x0800, lsl #16
    movk    x1, #0x0001, lsl #32        /* 0x1_0800_0000 */
    sub     x1, x1, x19, lsl #BRICK_VCPU_STACK_SHIFT
    mov     sp, x1

    /* Zero .bss on BSP (vcpu_id == 0) only */
    cbnz    x19, 4f
    adrp    x2, __bss_start
    add     x2, x2, :lo12:__bss_start
    adrp    x3, __bss_end
    add     x3, x3, :lo12:__bss_end
3:
    cmp     x2, x3
    b.hs    4f
    stp     xzr, xzr, [x2], #16
    b       3b

4:
    mov     x0, x19
    bl      brick_guest_main

    /* Should never return; signal host exit cleanly */
    mov     x0, #BRICK_HVC_EXIT
    mov     x1, #0
    mov     x2, #0
    mov     x3, #0
    hvc     #0
5:
    wfe
    b       5b

/*
 * Fallback 2 KiB-aligned EL1 Exception Vector Table (OrigVbar).
 * Any unhandled exception (or non-CSM fault forwarded by AuroraCsmHwMmu)
 * reports ESR_EL1 / FAR_EL1 / ELR_EL1 / SPSR_EL1 / slot via BRICK_HVC_PANIC.
 */
.macro VEC_SLOT slot
    .balign 128
    mov     x5, #\slot
    b       brick_el1_panic_trampoline
.endm

.section .text
.balign 2048
.global brick_el1_vectors
brick_el1_vectors:
    VEC_SLOT 0
    VEC_SLOT 1
    VEC_SLOT 2
    VEC_SLOT 3
    VEC_SLOT 4
    VEC_SLOT 5
    VEC_SLOT 6
    VEC_SLOT 7
    VEC_SLOT 8
    VEC_SLOT 9
    VEC_SLOT 10
    VEC_SLOT 11
    VEC_SLOT 12
    VEC_SLOT 13
    VEC_SLOT 14
    VEC_SLOT 15

brick_el1_panic_trampoline:
    mov     x0, #BRICK_HVC_PANIC
    mrs     x1, esr_el1
    mrs     x2, far_el1
    mrs     x3, elr_el1
    mrs     x4, spsr_el1
    hvc     #0
6:
    wfe
    b       6b
