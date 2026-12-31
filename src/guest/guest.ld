/*
 * Linker script for Brick's freestanding AArch64 EL1 guest payload.
 * Loaded 1:1 at BRICK_IPA_GUEST_BASE (0x1_0000_0000).
 * Top 2 MiB of the 512 MiB window [0x1_1FE0_0000..0x1_2000_0000) is reserved for
 * per-vCPU EL1 stacks (8 x 256 KiB).
 * Large per-vCPU arrays (gStaticJitCtx[8], gHwMmuState[8]) reside in .noinit
 * AFTER __bss_end so unused vCPU slots are never zeroed or faulted into RSS.
 */

ENTRY(_start)

SECTIONS {
    . = 0x100000000;

    .text : {
        KEEP(*(.text.boot))
        *(.text .text.*)
    }

    . = ALIGN(4096);
    .rodata : {
        *(.rodata .rodata.*)
    }

    . = ALIGN(4096);
    .data : {
        *(.data .data.*)
    }

    . = ALIGN(4096);
    __bss_start = .;
    .bss (NOLOAD) : {
        *(.bss.page_aligned)
        *(.bss .bss.*)
        *(COMMON)
    }
    . = ALIGN(4096);
    __bss_end = .;

    .noinit (NOLOAD) : {
        *(.noinit .noinit.*)
    }
    . = ALIGN(4096);
    __noinit_end = .;

    ASSERT(__noinit_end <= 0x11FE00000, "brick-guest image exceeds 510 MiB stack boundary")

    /DISCARD/ : {
        *(.comment)
        *(.eh_frame*)
        *(.note*)
    }
}
