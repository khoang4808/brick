/*
 * Linker script for Brick's freestanding AArch64 EL1 guest payload.
 * Loaded 1:1 at BRICK_IPA_GUEST_BASE (0x1_0000_0000).
 * Top 1 MiB of the 32 MiB window [0x1_01F0_0000..0x1_0200_0000) is reserved for
 * per-vCPU EL1 stacks (4 x 256 KiB).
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

    ASSERT(__bss_end <= 0x107F00000, "brick-guest image exceeds 127 MiB stack boundary")

    /DISCARD/ : {
        *(.comment)
        *(.eh_frame*)
        *(.note*)
    }
}
