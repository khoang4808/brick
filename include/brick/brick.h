/*
 * Brick - Public C Library Interface (libbrick).
 *
 * Designed to be embedded both by the standalone `brick` CLI and by a future
 * macOS Swift/SwiftUI application via a C bridging header or SwiftPM module.
 */

#ifndef BRICK_H_
#define BRICK_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct brick_vm brick_vm_t;

typedef enum {
    BRICK_VM_BOOT_AUTO        = 0,
    BRICK_VM_BOOT_LEGACY_BIOS = 1,
    BRICK_VM_BOOT_UEFI_X64    = 2,
    BRICK_VM_BOOT_UEFI_IA32   = 3,
} brick_boot_mode_t;

typedef enum {
    BRICK_VM_EXIT_NONE         = 0,
    BRICK_VM_EXIT_SHUTDOWN     = 1,
    BRICK_VM_EXIT_REBOOT       = 2,
    BRICK_VM_EXIT_USER_ESC     = 3,
    BRICK_VM_EXIT_TRIPLE_FAULT = 4,
    BRICK_VM_EXIT_BOOT_ERROR   = 5,
    BRICK_VM_EXIT_MAX_STEPS    = 6,
    BRICK_VM_EXIT_GUEST_PANIC  = 7,
    BRICK_VM_EXIT_HOST_ERROR   = 8,
} brick_exit_reason_t;

typedef enum {
    BRICK_BOOT_ORDER_AUTO = 0,
    BRICK_BOOT_ORDER_ISO  = 1,
    BRICK_BOOT_ORDER_HDD  = 3,
} brick_boot_order_t;

typedef enum {
    BRICK_NET_NONE         = 0,
    BRICK_NET_VMNET_SHARED = 1, /* macOS vmnet.framework NAT shared mode */
} brick_net_mode_t;

/*
 * Host UI / embedding callbacks (all optional; NULL uses built-in host defaults).
 * Framebuffer `pixels` points directly into shared XRGB8888 guest memory and is
 * valid for the duration of the callback (or while the VM is alive).
 */
typedef struct {
    void *user_data;
    void (*on_present_fb)(void *user_data, const uint32_t *pixels,
                          uint32_t width, uint32_t height, uint32_t pitch_pixels);
    void (*on_serial_out)(void *user_data, uint8_t byte);
    void (*on_log)(void *user_data, const char *msg, size_t len);
    void (*on_audio_pcm)(void *user_data, const int16_t *samples,
                         uint32_t frame_count, uint32_t sample_rate_hz, uint32_t channels);
} brick_callbacks_t;

typedef struct {
    const char        *guest_bin_path;  /* Path to brick-guest.bin EL1 payload */
    const char        *cdrom_path;      /* Boot ISO image (drive 0, read-only) */
    const char        *hdd_path;        /* Optional SATA/IDE disk image (drive 1, r/w) */
    const char        *fb_ppm_path;     /* Optional PPM path written on exit */

    uint64_t           ram_mb;          /* Guest RAM in MiB (default: 4096 for Win11, min 64) */
    uint32_t           num_vcpus;       /* 1..4 (default: 2 for Win11 SMP) */
    brick_boot_mode_t  boot_mode;       /* Default: BRICK_VM_BOOT_AUTO */
    brick_boot_order_t boot_order;      /* Default: BRICK_BOOT_ORDER_AUTO */
    uint64_t           max_steps;       /* 0 = unlimited */

    bool               enable_tso;        /* Default: true (ACTLR_EL1.EnTSO) */
    bool               enable_jit;        /* Default: true */
    bool               enable_hwmmu;      /* Default: true (EL1 TTBR1 4 KiB Shadow MMU) */
    bool               enable_audio;      /* Default: true (CoreAudio output unless on_audio_pcm set) */
    bool               enable_legacy_ide; /* Default: false (UEFI disables duplicate PIIX3 IDE; AHCI only) */
    brick_net_mode_t   net_mode;          /* Default: BRICK_NET_NONE */
    bool               use_4kb_ipa;     /* Default: true (macOS 26+ HV_IPA_GRANULE_4KB) */
    bool               verbose_log;     /* Print CSM diagnostic logs to stderr */

    brick_callbacks_t  callbacks;
} brick_config_t;

typedef struct {
    brick_exit_reason_t exit_reason;
    bool                tso_active;
    bool                hwmmu_active;
    bool                net_link_up;
    uint32_t            num_vcpus;
    uint32_t            fb_width;
    uint32_t            fb_height;
    uint64_t            total_insns;
    uint64_t            last_rip;
    uint64_t            hwmmu_fills_4k;
    uint64_t            hwmmu_fills_2m;
    uint64_t            hwmmu_bails;
    uint64_t            hwmmu_cr3_switches;
    uint64_t            fb_present_count;
    uint64_t            hvc_count;
    double              elapsed_sec;
} brick_stats_t;

/* Initialize config with sensible defaults (4 GiB RAM, TSO + JIT + HWMMU + Audio on). */
void brick_config_init(brick_config_t *cfg);

/* Create a new sparse raw disk image of `size_mb` MiB (fails if file already exists). */
bool brick_disk_create_raw(const char *path, uint64_t size_mb, char *err_buf, size_t err_cap);

/* Create VM, allocate and map guest IPA space, load EL1 payload, initialize audio/net. */
brick_vm_t *brick_vm_create(const brick_config_t *cfg, char *err_buf, size_t err_cap);

/* Install/override embedding callbacks before brick_vm_run() (e.g. from UI frontend). */
void brick_vm_set_callbacks(brick_vm_t *vm, const brick_callbacks_t *callbacks);

/* Run the VM synchronously on the calling thread until shutdown, error, or brick_vm_stop(). */
brick_exit_reason_t brick_vm_run(brick_vm_t *vm, brick_stats_t *stats_out);

/* Request asynchronous stop from another thread (e.g. UI close or SIGINT). */
void brick_vm_stop(brick_vm_t *vm);

/* Thread-safe live telemetry snapshot for HUD / SwiftUI status bar. */
void brick_vm_get_live_stats(const brick_vm_t *vm, brick_stats_t *out);

/* Thread-safe input injection (PS/2 Set-1 scancode with 0x100 for E0 extended). */
void brick_vm_push_key(brick_vm_t *vm, uint16_t scancode, uint8_t ascii, bool down);
void brick_vm_push_mouse(brick_vm_t *vm, int32_t dx, int32_t dy, uint8_t buttons, int32_t wheel);
void brick_vm_push_serial_in(brick_vm_t *vm, uint8_t byte);
void brick_vm_push_exit_request(brick_vm_t *vm);

/* Destroy VM, unmap memory, stop audio/net, and close disk descriptors. */
void brick_vm_destroy(brick_vm_t *vm);

const char *brick_exit_reason_str(brick_exit_reason_t reason);

#ifdef __cplusplus
}
#endif

#endif /* BRICK_H_ */
