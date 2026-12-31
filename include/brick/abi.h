/*
 * Brick - Shared Host <-> Guest EL1 Memory Map & Hypercall ABI.
 *
 * OS-agnostic contract shared by the freestanding AArch64 EL1 guest payload
 * (src/guest/) and any VMM host backend (macOS Hypervisor.framework today,
 * Linux/KVM in the future).
 */

#ifndef BRICK_ABI_H_
#define BRICK_ABI_H_

#include <stdint.h>

#define BRICK_ABI_MAGIC         0x4B435242u  /* 'BRCK' */
#define BRICK_ABI_VERSION       1u
#define BRICK_MAX_VCPUS         8u

/*
 * Guest Intermediate Physical Address (IPA) Memory Map
 *
 * All regions are 2 MiB-aligned and 1:1 identity-mapped in guest TTBR0_EL1
 * (Normal WBWA RWX, 4 KiB granule, 2 MiB L2 block descriptors) so that
 * AuroraCsmHwMmu.c passes VerifyIdentityMap1to1() and uses native ARM64
 * 2 MiB L2 superpages for guest x86/x64 large pages.
 *
 * Total runtime footprint below Guest RAM: 2.0 GiB [0x1_0000_0000..0x1_8000_0000).
 * Guest x86/x64 RAM starts at 0x1_8000_0000 (6.0 GiB), leaving 58 GiB inside
 * a 36-bit (64 GiB) IPA space (8 GiB RAM ends at 14.0 GiB).
 * HWMMU and JIT regions are dynamically sized by the host to active num_vcpus,
 * and unused slots in .noinit (gStaticJitCtx/gHwMmuState) remain untouched (0 RSS).
 */
#define BRICK_IPA_GUEST_BASE    0x100000000ULL  /* 512 MiB: EL1 image, lazy .noinit gStaticJitCtx[8], stacks, HwMmuVecPage */
#define BRICK_IPA_GUEST_SIZE    (512ULL << 20)

#define BRICK_IPA_SHARED_BASE   0x120000000ULL  /* 2 MiB: brick_shared_t + initial TTBR0 tables */
#define BRICK_IPA_SHARED_SIZE   (2ULL << 20)

#define BRICK_IPA_VRAM_BASE     0x120200000ULL  /* 16 MiB: Guest VGA/VBE/GOP LFB (CSM_GPA_LFB_SIZE) */
#define BRICK_IPA_VRAM_SIZE     (16ULL << 20)

#define BRICK_IPA_SCRATCH_BASE  0x121200000ULL  /* 16 MiB: ROMs, CodePageBmp, bounce, ApVcpus, RenderBuf */
#define BRICK_IPA_SCRATCH_SIZE  (16ULL << 20)

#define BRICK_IPA_HWMMU_BASE    0x122200000ULL  /* Up to 288 MiB: N x 36 MiB per-vCPU HwMmuArena (2.09M ExTable entries) */
#define BRICK_IPA_HWMMU_STRIDE  (36ULL << 20)
#define BRICK_IPA_HWMMU_SIZE    (BRICK_IPA_HWMMU_STRIDE * BRICK_MAX_VCPUS)

#define BRICK_IPA_JIT_BASE      0x135000000ULL  /* Up to 1024 MiB: N x 128 MiB per-vCPU JIT code caches */
#define BRICK_IPA_JIT_BSP_SIZE  (128ULL << 20)
#define BRICK_IPA_JIT_AP_SIZE   (128ULL << 20)
#define BRICK_IPA_JIT_SIZE      (BRICK_IPA_JIT_BSP_SIZE + BRICK_IPA_JIT_AP_SIZE * (BRICK_MAX_VCPUS - 1u))

#define BRICK_IPA_RAM_BASE      0x180000000ULL  /* Guest x86/x64 RAM (6.0 GiB base, 2 MiB aligned, dynamic size) */

/* Layout inside BRICK_IPA_SHARED_BASE (2 MiB total) */
#define BRICK_SHARED_HDR_OFF    0x000000ULL     /* 4 KiB: brick_shared_t */
#define BRICK_SHARED_PT_OFF     0x010000ULL     /* 512 KiB (128 x 4 KiB pages): host-built TTBR0_EL1 tables */
#define BRICK_SHARED_PT_SIZE    0x080000ULL

/* Per-vCPU EL1 stack layout at the top of BRICK_IPA_GUEST_BASE */
#define BRICK_VCPU_STACK_SIZE   (256ULL << 10)  /* 256 KiB per vCPU */
#define BRICK_VCPU_STACK_TOP(v) (BRICK_IPA_GUEST_BASE + BRICK_IPA_GUEST_SIZE - ((uint64_t)(v) * BRICK_VCPU_STACK_SIZE))

/* Boot mode constants (mirror CSM_BOOT_MODE) */
#define BRICK_BOOT_AUTO         0u
#define BRICK_BOOT_LEGACY_BIOS  1u
#define BRICK_BOOT_UEFI_X64     2u
#define BRICK_BOOT_UEFI_IA32    3u

/* Shared boot/config/telemetry block at BRICK_IPA_SHARED_BASE */
typedef struct {
    uint32_t magic;
    uint32_t version;

    /* Host-filled boot configuration */
    uint64_t ttbr0_root_pa;     /* 4 KiB aligned L0 root table PA for 48-bit 4 KiB TTBR0_EL1 */
    uint64_t mair_el1;          /* MAIR_EL1 value (slot 0 = 0xFF Normal WBWA) */
    uint64_t ram_ipa;           /* BRICK_IPA_RAM_BASE */
    uint64_t ram_size;          /* Guest RAM size in bytes (2 MiB aligned) */
    uint64_t vram_ipa;          /* BRICK_IPA_VRAM_BASE */
    uint64_t scratch_ipa;       /* BRICK_IPA_SCRATCH_BASE */
    uint64_t scratch_size;      /* BRICK_IPA_SCRATCH_SIZE */
    uint64_t hwmmu_base_ipa;    /* BRICK_IPA_HWMMU_BASE */
    uint64_t hwmmu_stride;      /* BRICK_IPA_HWMMU_STRIDE */
    uint64_t jit_base_ipa;      /* BRICK_IPA_JIT_BASE */
    uint64_t jit_bsp_size;      /* BRICK_IPA_JIT_BSP_SIZE */
    uint64_t jit_ap_size;       /* BRICK_IPA_JIT_AP_SIZE */

    uint64_t max_steps;         /* 0 = unlimited */
    uint32_t num_vcpus;         /* 1..BRICK_MAX_VCPUS */
    uint32_t boot_mode;         /* BRICK_BOOT_* */
    uint32_t tso_hw_active;     /* 1 iff host verified ACTLR_EL1.EnTSO == 1 */
    uint32_t enable_jit;        /* 1 = enable AArch64 JIT */
    uint32_t enable_hwmmu;      /* 1 = allow EL1 4 KiB Hardware Shadow MMU */
    uint32_t boot_device_order; /* 0=Auto, 1=ISO, 2=USB, 3=HDD, 4=PXE */
    uint32_t disable_nic;
    uint32_t disable_pxe;
    uint32_t disable_audio;
    uint32_t disable_usb;
    uint32_t disable_ide;

    /* Guest-filled telemetry / exit summary */
    uint64_t guest_exit_reason;
    uint64_t guest_total_insns;
    uint64_t guest_rip;
    uint64_t hwmmu_active;
    uint64_t hwmmu_fills_4k;
    uint64_t hwmmu_fills_2m;
    uint64_t hwmmu_bails;
    uint64_t hwmmu_cr3_switches;
    uint64_t fb_present_count;
    uint32_t fb_width;
    uint32_t fb_height;

    /* Host-updated lock-free pending counters & static metadata (avoid poll/query HVCs) */
    uint32_t input_pending;
    uint32_t serial_rx_pending;
    uint32_t net_rx_pending;
    uint32_t net_link_up;
    uint64_t disk_size[2];
    uint8_t  net_mac[8];
} brick_shared_t;

/* Mirrors CSM_INPUT_EVENT binary layout (5 x 32-bit = 20 bytes) */
enum {
    BRICK_INPUT_NONE         = 0u,
    BRICK_INPUT_KEY_DOWN     = 1u,
    BRICK_INPUT_KEY_UP       = 2u,
    BRICK_INPUT_MOUSE_MOVE   = 3u,
    BRICK_INPUT_EXIT_REQUEST = 4u,
};

typedef struct {
    uint32_t kind;
    int32_t  param1;
    int32_t  param2;
    int32_t  param3;
    int32_t  param4;
} brick_input_event_t;

/*
 * HVC #0 Hypercall Numbers (passed in X0; arguments in X1..X5; return in X0..X1)
 */
enum {
    BRICK_HVC_EXIT          = 0x01u, /* x1=reason, x2=insns, x3=rip */
    BRICK_HVC_PANIC         = 0x02u, /* x1=esr, x2=far, x3=elr, x4=spsr, x5=vec_slot */
    BRICK_HVC_LOG           = 0x03u, /* x1=msg_ipa, x2=len */
    BRICK_HVC_SERIAL_OUT    = 0x04u, /* x1=byte */
    BRICK_HVC_SERIAL_IN     = 0x05u, /* -> x0=has_byte, x1=byte */
    BRICK_HVC_WALL_CLOCK    = 0x06u, /* -> x0=(year<<32)|(mon<<24)|(day<<16)|(hr<<8)|min, x1=sec */
    BRICK_HVC_DISK_SIZE     = 0x07u, /* x1=drive_id -> x0=size_bytes */
    BRICK_HVC_DISK_READ     = 0x08u, /* x1=drive_id, x2=off, x3=len, x4=buf_ipa -> x0=ok */
    BRICK_HVC_DISK_WRITE    = 0x09u, /* x1=drive_id, x2=off, x3=len, x4=buf_ipa -> x0=ok */
    BRICK_HVC_PRESENT_FB    = 0x0Au, /* x1=pixels_ipa, x2=w, x3=h, x4=pitch_pixels */
    BRICK_HVC_POLL_INPUT    = 0x0Bu, /* x1=events_ipa, x2=max_events -> x0=count */
    BRICK_HVC_AUDIO_PCM     = 0x0Cu, /* x1=samples_ipa, x2=frames, x3=rate_hz, x4=channels */
    BRICK_HVC_NET_TX        = 0x0Du, /* x1=frame_ipa, x2=len -> x0=ok */
    BRICK_HVC_NET_RX        = 0x0Eu, /* x1=buf_ipa, x2=max_len -> x0=len */
    BRICK_HVC_NET_INFO      = 0x0Fu, /* -> x0=link_up, x1=mac_lo48 */
    BRICK_HVC_VCPU_START    = 0x10u, /* x1=vcpu_id, x2=entry_ipa -> x0=ok */
    BRICK_HVC_VCPU_STOP     = 0x11u, /* current AP exiting */
    BRICK_HVC_YIELD         = 0x12u, /* x1=sleep_us */
    BRICK_HVC_VCPU_WAKE     = 0x13u, /* x1=target_vcpu_id */
};

#endif /* BRICK_ABI_H_ */
