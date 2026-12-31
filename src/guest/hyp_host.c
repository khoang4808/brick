/*
 * Brick - Freestanding AArch64 EL1 Guest Host Bridge for AuroraCsm.
 *
 * Implements CSM_HOST_OPS over shared memory and HVC #0 traps to the macOS
 * Hypervisor.framework (or future Linux/KVM) VMM, enabling EL1 4 KiB
 * Hardware Shadow MMU + Apple Silicon hardware TSO.
 */

#include <brick/abi.h>
#include "AuroraCsmMachine.h"

_Static_assert(sizeof(brick_input_event_t) == sizeof(CSM_INPUT_EVENT),
               "brick_input_event_t must match CSM_INPUT_EVENT layout");

/* Embedded CSM machine instance and 4 KiB RWX HWMMU vector page (near OrigVbar) */
static CSM_MACHINE g_machine;
static uint8_t     g_hwmmu_vec_page[4096] __attribute__((section(".bss.page_aligned"), aligned(4096)));

typedef struct {
    brick_shared_t *sh;
    uint64_t        cntfrq;
    uint64_t        last_stats_ns;
    uint64_t        last_audio_flush_ns;
    uint64_t        bsp_halt_start_ns;
    CSM_BOOL        tso_active;

    /* Guest-side PCM batch buffer (~5.3 ms at 48 kHz stereo) to avoid per-tick HVC storms */
    CSM_S16         audio_buf[1024];
    CSM_U32         audio_frames;
    CSM_U32         audio_rate;
    CSM_U32         audio_chans;
} brick_guest_ctx_t;

static brick_guest_ctx_t g_ctx;

static inline uint64_t brick_hvc(uint64_t op, uint64_t a1, uint64_t a2,
                                 uint64_t a3, uint64_t a4, uint64_t a5,
                                 uint64_t *out1) {
    register uint64_t x0 __asm__("x0") = op;
    register uint64_t x1 __asm__("x1") = a1;
    register uint64_t x2 __asm__("x2") = a2;
    register uint64_t x3 __asm__("x3") = a3;
    register uint64_t x4 __asm__("x4") = a4;
    register uint64_t x5 __asm__("x5") = a5;

    __asm__ volatile(
        "hvc #0"
        : "+r"(x0), "+r"(x1)
        : "r"(x2), "r"(x3), "r"(x4), "r"(x5)
        : "memory"
    );
    if (out1) {
        *out1 = x1;
    }
    return x0;
}

/* -------------------------------------------------------------------------
 * CSM_HOST_OPS Callbacks
 * ------------------------------------------------------------------------- */

static CSM_U64 hyp_get_disk_size(void *ctx, CSM_U32 drive_id) {
    brick_guest_ctx_t *g = (brick_guest_ctx_t *)ctx;
    if (g && g->sh && drive_id < 2u) {
        return g->sh->disk_size[drive_id];
    }
    return brick_hvc(BRICK_HVC_DISK_SIZE, (uint64_t)drive_id, 0, 0, 0, 0, NULL);
}

static CSM_BOOL hyp_read_disk(void *ctx, CSM_U32 drive_id, CSM_U64 byte_offset,
                              CSM_U32 length, void *out_buf) {
    (void)ctx;
    if (length == 0u) {
        return CSM_TRUE;
    }
    if (!out_buf) {
        return CSM_FALSE;
    }
    uint64_t ok = brick_hvc(BRICK_HVC_DISK_READ, (uint64_t)drive_id, byte_offset,
                            (uint64_t)length, (uint64_t)(uintptr_t)out_buf, 0, NULL);
    return ok ? CSM_TRUE : CSM_FALSE;
}

static CSM_BOOL hyp_write_disk(void *ctx, CSM_U32 drive_id, CSM_U64 byte_offset,
                               CSM_U32 length, const void *in_buf) {
    (void)ctx;
    if (length == 0u) {
        return CSM_TRUE;
    }
    if (!in_buf) {
        return CSM_FALSE;
    }
    uint64_t ok = brick_hvc(BRICK_HVC_DISK_WRITE, (uint64_t)drive_id, byte_offset,
                            (uint64_t)length, (uint64_t)(uintptr_t)in_buf, 0, NULL);
    return ok ? CSM_TRUE : CSM_FALSE;
}

static void hyp_present_fb(void *ctx, const CSM_U32 *pixels,
                           CSM_U32 width, CSM_U32 height, CSM_U32 pitch_pixels) {
    brick_guest_ctx_t *g = (brick_guest_ctx_t *)ctx;
    if (!pixels || width == 0u || height == 0u) {
        return;
    }
    if (g && g->sh) {
        g->sh->fb_present_count++;
        g->sh->fb_width          = width;
        g->sh->fb_height         = height;
        g->sh->guest_total_insns = CsmTotalInsnCount(&g_machine);
        g->sh->guest_rip         = g_machine.Cpu.Rip;
    }
    brick_hvc(BRICK_HVC_PRESENT_FB, (uint64_t)(uintptr_t)pixels,
              (uint64_t)width, (uint64_t)height, (uint64_t)pitch_pixels, 0, NULL);
}

static CSM_U32 hyp_poll_input(void *ctx, CSM_INPUT_EVENT *events, CSM_U32 max_events) {
    brick_guest_ctx_t *g = (brick_guest_ctx_t *)ctx;
    if (!events || max_events == 0u) {
        return 0u;
    }
    if (g && g->sh &&
        __atomic_load_n(&g->sh->input_pending, __ATOMIC_ACQUIRE) == 0u) {
        return 0u;
    }
    return (CSM_U32)brick_hvc(BRICK_HVC_POLL_INPUT, (uint64_t)(uintptr_t)events,
                              (uint64_t)max_events, 0, 0, 0, NULL);
}

static void hyp_serial_out(void *ctx, CSM_U8 byte) {
    (void)ctx;
    brick_hvc(BRICK_HVC_SERIAL_OUT, (uint64_t)byte, 0, 0, 0, 0, NULL);
}

static CSM_BOOL hyp_serial_in(void *ctx, CSM_U8 *out_byte) {
    brick_guest_ctx_t *g = (brick_guest_ctx_t *)ctx;
    if (g && g->sh &&
        __atomic_load_n(&g->sh->serial_rx_pending, __ATOMIC_ACQUIRE) == 0u) {
        return CSM_FALSE;
    }
    uint64_t b = 0;
    uint64_t ok = brick_hvc(BRICK_HVC_SERIAL_IN, 0, 0, 0, 0, 0, &b);
    if (ok && out_byte) {
        *out_byte = (CSM_U8)(b & 0xFFu);
        return CSM_TRUE;
    }
    return CSM_FALSE;
}

static CSM_U64 hyp_get_ticks_ns(void *ctx) {
    brick_guest_ctx_t *g = (brick_guest_ctx_t *)ctx;
    uint64_t vct = 0;
    __asm__ volatile("mrs %0, cntvct_el0" : "=r"(vct));
    if (g->cntfrq == 24000000ULL) {
        /* Exact integer conversion for Apple Silicon 24 MHz counter: * 1000 / 24 = * 125 / 3 */
        return (vct / 3ULL) * 125ULL + ((vct % 3ULL) * 125ULL) / 3ULL;
    }
    if (g->cntfrq == 0ULL) {
        return vct;
    }
    uint64_t sec = vct / g->cntfrq;
    uint64_t rem = vct % g->cntfrq;
    return sec * 1000000000ULL + (rem * 1000000000ULL) / g->cntfrq;
}

static void hyp_get_wall_clock(void *ctx, CSM_U16 *year, CSM_U8 *mon, CSM_U8 *day,
                               CSM_U8 *hour, CSM_U8 *min, CSM_U8 *sec) {
    (void)ctx;
    uint64_t sec_val = 0;
    uint64_t packed = brick_hvc(BRICK_HVC_WALL_CLOCK, 0, 0, 0, 0, 0, &sec_val);
    if (year) *year = (CSM_U16)((packed >> 32) & 0xFFFFu);
    if (mon)  *mon  = (CSM_U8)((packed >> 24) & 0xFFu);
    if (day)  *day  = (CSM_U8)((packed >> 16) & 0xFFu);
    if (hour) *hour = (CSM_U8)((packed >> 8) & 0xFFu);
    if (min)  *min  = (CSM_U8)(packed & 0xFFu);
    if (sec)  *sec  = (CSM_U8)(sec_val & 0xFFu);
}

static CSM_BOOL hyp_set_tso(void *ctx, CSM_BOOL enable) {
    brick_guest_ctx_t *g = (brick_guest_ctx_t *)ctx;
    if (!enable) {
        g->tso_active = CSM_FALSE;
        return CSM_FALSE;
    }
    g->tso_active = (g->sh && g->sh->tso_hw_active != 0u) ? CSM_TRUE : CSM_FALSE;
    return g->tso_active;
}

static CSM_BOOL hyp_query_tso(void *ctx) {
    brick_guest_ctx_t *g = (brick_guest_ctx_t *)ctx;
    return g->tso_active;
}

static void hyp_log(void *ctx, const char *msg) {
    (void)ctx;
    if (!msg) {
        return;
    }
    CSM_SIZE len = CsmStrLen(msg);
    if (len == 0u) {
        return;
    }
    brick_hvc(BRICK_HVC_LOG, (uint64_t)(uintptr_t)msg, (uint64_t)len, 0, 0, 0, NULL);
}

static void *hyp_alloc_jit(void *ctx, CSM_SIZE bytes) {
    brick_guest_ctx_t *g = (brick_guest_ctx_t *)ctx;
    CSM_U32 vid = CsmGetVcpuId();
    if (!g || !g->sh || vid >= BRICK_MAX_VCPUS) {
        return NULL;
    }
    if (vid == 0u) {
        if (bytes > g->sh->jit_bsp_size) {
            return NULL;
        }
        return (void *)(uintptr_t)g->sh->jit_base_ipa;
    }
    if (bytes > g->sh->jit_ap_size) {
        return NULL;
    }
    uint64_t addr = g->sh->jit_base_ipa + g->sh->jit_bsp_size +
                    (uint64_t)(vid - 1u) * g->sh->jit_ap_size;
    return (void *)(uintptr_t)addr;
}

static void hyp_free_jit(void *ctx, void *ptr, CSM_SIZE bytes) {
    (void)ctx;
    (void)ptr;
    (void)bytes;
}

static void hyp_audio_flush(brick_guest_ctx_t *g, uint64_t now_ns) {
    if (!g || g->audio_frames == 0u || g->audio_chans == 0u) {
        return;
    }
    brick_hvc(BRICK_HVC_AUDIO_PCM, (uint64_t)(uintptr_t)g->audio_buf,
              (uint64_t)g->audio_frames, (uint64_t)g->audio_rate,
              (uint64_t)g->audio_chans, 0, NULL);
    g->audio_frames        = 0u;
    g->last_audio_flush_ns = now_ns;
}

static CSM_BOOL hyp_bsp_can_sleep_now(brick_guest_ctx_t *g) {
    if (!g_machine.Cpu.Halted || g_machine.MaxSteps != 0ULL ||
        !__atomic_load_n(&g_machine.Running, __ATOMIC_ACQUIRE)) {
        return CSM_FALSE;
    }
    /* Never sleep while spinning inside CsmDevLock */
    if (__atomic_load_n(&g_machine.DevLockOwner, __ATOMIC_RELAXED) != 0u) {
        return CSM_FALSE;
    }
    /* Never sleep if BSP already has an NMI or deliverable IRQ waiting for CoreServiceInterrupts */
    if (__atomic_load_n(&g_machine.BspPendingNmi, __ATOMIC_ACQUIRE) != 0u) {
        return CSM_FALSE;
    }
    if ((g_machine.Cpu.Rflags & X86_FLAG_IF) != 0ULL && g_machine.Cpu.InhibitIrq == 0u) {
        if (__atomic_load_n(&g_machine.Cpu.LapicIrrMaxVec, __ATOMIC_ACQUIRE) != 0u ||
            __atomic_load_n(&g_machine.Cpu.IrqCheckPending, __ATOMIC_ACQUIRE) != 0u ||
            (g_machine.Pic.Master.Irr & (CSM_U8)~g_machine.Pic.Master.Imr) != 0u ||
            (g_machine.Pic.Slave.Irr  & (CSM_U8)~g_machine.Pic.Slave.Imr)  != 0u) {
            return CSM_FALSE;
        }
    }
    /* Never sleep if host input, serial RX, or network RX is waiting */
    if (g && g->sh &&
        (__atomic_load_n(&g->sh->input_pending, __ATOMIC_ACQUIRE) != 0u ||
         __atomic_load_n(&g->sh->serial_rx_pending, __ATOMIC_ACQUIRE) != 0u ||
         __atomic_load_n(&g->sh->net_rx_pending, __ATOMIC_ACQUIRE) != 0u)) {
        return CSM_FALSE;
    }
    /* Never sleep while an AHCI deferred completion (40 us) is pending */
    for (CSM_U32 p = 0u; p < CSM_AHCI_PORTS; p++) {
        if (__atomic_load_n(&g_machine.Ahci.Ports[p].PendingCi, __ATOMIC_ACQUIRE) != 0u) {
            return CSM_FALSE;
        }
    }
    return CSM_TRUE;
}

static uint64_t hyp_bsp_idle_sleep_us(brick_guest_ctx_t *g, uint64_t now_ns) {
    if (!hyp_bsp_can_sleep_now(g)) {
        return 0ULL;
    }
    /* Hybrid halt-poll: spin 300 us in EL1 for <200ns IPI latency before sleeping on host */
    if (g->bsp_halt_start_ns == 0ULL || (now_ns - g->bsp_halt_start_ns) < 300000ULL) {
        return 0ULL;
    }
    /* Never sleep past the 60 Hz display present deadline */
    static const uint64_t kFrameNs = 16666667ULL;
    uint64_t sleep_ns = 250000ULL; /* 250 us cap guarantees >=4 kHz device tick & snappy wake */
    if (now_ns >= g_machine.LastPresentNs) {
        uint64_t since_fb = now_ns - g_machine.LastPresentNs;
        if (since_fb >= kFrameNs) {
            return 0ULL;
        }
        uint64_t rem_fb = kFrameNs - since_fb;
        if (rem_fb < sleep_ns) {
            sleep_ns = rem_fb;
        }
    }
    if (g_machine.Lapic.TimerInit != 0u && g_machine.Lapic.TimerPeriodNs != 0ULL) {
        uint64_t dl = g_machine.Lapic.TimerStartNs + g_machine.Lapic.TimerPeriodNs;
        if (dl <= now_ns) {
            return 0ULL;
        }
        uint64_t rem = dl - now_ns;
        if (rem < sleep_ns) {
            sleep_ns = rem;
        }
    }
    if (sleep_ns < 50000ULL) {
        return 0ULL;
    }
    return sleep_ns / 1000ULL;
}

static void hyp_ap_idle(void *ctx, CSM_U32 vcpu_id, CSM_U64 sleep_us) {
    (void)ctx;
    (void)vcpu_id;
    if (sleep_us > 0ULL) {
        brick_hvc(BRICK_HVC_YIELD, sleep_us, 0, 0, 0, 0, NULL);
    }
}

static void hyp_wake_vcpu(void *ctx, CSM_U32 vcpu_id) {
    (void)ctx;
    if (vcpu_id < BRICK_MAX_VCPUS) {
        brick_hvc(BRICK_HVC_VCPU_WAKE, (uint64_t)vcpu_id, 0, 0, 0, 0, NULL);
    }
}

static void hyp_bsp_service(void *ctx) {
    brick_guest_ctx_t *g = (brick_guest_ctx_t *)ctx;
    uint64_t now_ns = hyp_get_ticks_ns(g);

    /* Throttle shared HUD telemetry writes to 20 Hz to avoid cross-core cache bouncing on Ap->Cpu.InsnCount */
    if (g && g->sh && (now_ns - g->last_stats_ns >= 50000000ULL)) {
        g->last_stats_ns         = now_ns;
        g->sh->guest_total_insns = CsmTotalInsnCount(&g_machine);
        g->sh->guest_rip         = g_machine.Cpu.Rip;
        CsmHwMmuGetStats(&g_machine.Cpu,
                         &g->sh->hwmmu_fills_4k,
                         &g->sh->hwmmu_fills_2m,
                         &g->sh->hwmmu_bails,
                         &g->sh->hwmmu_cr3_switches);
    }

    /* Flush any partial guest audio batch every ~8 ms when not spinning on DevLock */
    if (g && g->audio_frames > 0u &&
        __atomic_load_n(&g_machine.DevLockOwner, __ATOMIC_RELAXED) == 0u &&
        (now_ns - g->last_audio_flush_ns >= 8000000ULL)) {
        hyp_audio_flush(g, now_ns);
    }

    if (!g_machine.Cpu.Halted) {
        if (g) {
            g->bsp_halt_start_ns = 0ULL;
        }
        return;
    }
    if (g && g->bsp_halt_start_ns == 0ULL) {
        g->bsp_halt_start_ns = now_ns;
    }

    uint64_t sleep_us = hyp_bsp_idle_sleep_us(g, now_ns);
    if (sleep_us > 0ULL) {
        hyp_audio_flush(g, now_ns);
        __atomic_store_n(&g_machine.BspHostSleeping, 1u, __ATOMIC_SEQ_CST);
        if (hyp_bsp_can_sleep_now(g)) {
            brick_hvc(BRICK_HVC_YIELD, sleep_us, 0, 0, 0, 0, NULL);
        }
        __atomic_store_n(&g_machine.BspHostSleeping, 0u, __ATOMIC_RELEASE);
    }
}

/* -------------------------------------------------------------------------
 * Audio & Network Host Callbacks
 * ------------------------------------------------------------------------- */

static void hyp_audio_out_pcm(void *ctx, const CSM_S16 *samples, CSM_U32 frame_count,
                              CSM_U32 sample_rate_hz, CSM_U32 channels) {
    brick_guest_ctx_t *g = (brick_guest_ctx_t *)ctx;
    if (!samples || frame_count == 0u || channels == 0u || channels > 8u) {
        return;
    }
    if (!g) {
        brick_hvc(BRICK_HVC_AUDIO_PCM, (uint64_t)(uintptr_t)samples,
                  (uint64_t)frame_count, (uint64_t)sample_rate_hz, (uint64_t)channels, 0, NULL);
        return;
    }

    CSM_U32 max_batch_frames = (CSM_U32)(sizeof(g->audio_buf) / sizeof(g->audio_buf[0])) / channels;
    if (max_batch_frames > 256u) {
        max_batch_frames = 256u;
    }

    if (g->audio_frames > 0u &&
        (g->audio_rate != sample_rate_hz || g->audio_chans != channels)) {
        hyp_audio_flush(g, hyp_get_ticks_ns(g));
    }
    g->audio_rate  = sample_rate_hz;
    g->audio_chans = channels;

    if (frame_count >= max_batch_frames) {
        uint64_t now_ns = hyp_get_ticks_ns(g);
        hyp_audio_flush(g, now_ns);
        brick_hvc(BRICK_HVC_AUDIO_PCM, (uint64_t)(uintptr_t)samples,
                  (uint64_t)frame_count, (uint64_t)sample_rate_hz, (uint64_t)channels, 0, NULL);
        g->last_audio_flush_ns = now_ns;
        return;
    }

    if (g->audio_frames + frame_count > max_batch_frames) {
        hyp_audio_flush(g, hyp_get_ticks_ns(g));
    }
    CSM_SIZE dst_off = (CSM_SIZE)g->audio_frames * (CSM_SIZE)channels;
    CSM_SIZE n_samp  = (CSM_SIZE)frame_count * (CSM_SIZE)channels;
    for (CSM_SIZE i = 0u; i < n_samp; i++) {
        g->audio_buf[dst_off + i] = samples[i];
    }
    g->audio_frames += frame_count;
    if (g->audio_frames >= max_batch_frames) {
        hyp_audio_flush(g, hyp_get_ticks_ns(g));
    }
}

static CSM_BOOL hyp_net_tx(void *ctx, const CSM_U8 *frame, CSM_U32 len) {
    (void)ctx;
    if (!frame || len == 0u) {
        return CSM_FALSE;
    }
    return brick_hvc(BRICK_HVC_NET_TX, (uint64_t)(uintptr_t)frame,
                     (uint64_t)len, 0, 0, 0, NULL) ? CSM_TRUE : CSM_FALSE;
}

static CSM_U32 hyp_net_rx(void *ctx, CSM_U8 *out_frame, CSM_U32 max_len) {
    brick_guest_ctx_t *g = (brick_guest_ctx_t *)ctx;
    if (!out_frame || max_len == 0u) {
        return 0u;
    }
    if (g && g->sh &&
        __atomic_load_n(&g->sh->net_rx_pending, __ATOMIC_ACQUIRE) == 0u) {
        return 0u;
    }
    return (CSM_U32)brick_hvc(BRICK_HVC_NET_RX, (uint64_t)(uintptr_t)out_frame,
                              (uint64_t)max_len, 0, 0, 0, NULL);
}

static CSM_BOOL hyp_net_link_up(void *ctx) {
    brick_guest_ctx_t *g = (brick_guest_ctx_t *)ctx;
    if (g && g->sh) {
        return __atomic_load_n(&g->sh->net_link_up, __ATOMIC_ACQUIRE) ? CSM_TRUE : CSM_FALSE;
    }
    return brick_hvc(BRICK_HVC_NET_INFO, 0, 0, 0, 0, 0, NULL) ? CSM_TRUE : CSM_FALSE;
}

static void hyp_net_get_mac(void *ctx, CSM_U8 out_mac[6]) {
    brick_guest_ctx_t *g = (brick_guest_ctx_t *)ctx;
    if (!out_mac) {
        return;
    }
    if (g && g->sh) {
        for (int i = 0; i < 6; i++) {
            out_mac[i] = g->sh->net_mac[i];
        }
        return;
    }
    uint64_t mac_lo = 0;
    (void)brick_hvc(BRICK_HVC_NET_INFO, 0, 0, 0, 0, 0, &mac_lo);
    for (int i = 0; i < 6; i++) {
        out_mac[i] = (CSM_U8)((mac_lo >> (i * 8)) & 0xFFu);
    }
}

/* -------------------------------------------------------------------------
 * Guest EL1 Main Entry Point (called from boot_el1.S with MMU enabled)
 * ------------------------------------------------------------------------- */
void brick_guest_main(uint64_t vcpu_id) {
    brick_shared_t *sh = (brick_shared_t *)(uintptr_t)BRICK_IPA_SHARED_BASE;

    if (vcpu_id > 0u) {
        CsmSetVcpuId((CSM_U32)vcpu_id);
        CsmRunApWorker(&g_machine, (CSM_U32)vcpu_id);
        brick_hvc(BRICK_HVC_VCPU_STOP, vcpu_id, 0, 0, 0, 0, NULL);
        for (;;) {
            __asm__ volatile("wfe");
        }
    }

    if (sh->magic != BRICK_ABI_MAGIC || sh->version != BRICK_ABI_VERSION) {
        brick_hvc(BRICK_HVC_EXIT, (uint64_t)CSM_EXIT_BOOT_ERROR, 0, 0, 0, 0, NULL);
        return;
    }

    g_ctx.sh = sh;
    __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(g_ctx.cntfrq));
    g_ctx.tso_active = (sh->tso_hw_active != 0u) ? CSM_TRUE : CSM_FALSE;

    CSM_HOST_OPS ops;
    CsmZeroMem(&ops, sizeof(ops));
    ops.Ctx             = &g_ctx;
    ops.GetDiskSize     = hyp_get_disk_size;
    ops.ReadDisk        = hyp_read_disk;
    ops.WriteDisk       = hyp_write_disk;
    ops.PresentFb       = hyp_present_fb;
    ops.PollInput       = hyp_poll_input;
    ops.SerialOut       = hyp_serial_out;
    ops.SerialIn        = hyp_serial_in;
    ops.GetTicksNs      = hyp_get_ticks_ns;
    ops.GetWallClock    = hyp_get_wall_clock;
    ops.SetTso          = hyp_set_tso;
    ops.QueryTso        = hyp_query_tso;
    ops.Log             = hyp_log;
    ops.AllocJit        = hyp_alloc_jit;
    ops.FreeJit         = hyp_free_jit;
    ops.FlushICache     = NULL;  /* Uses AuroraCsmJitA64 inline dc cvau + ic ivau */
    ops.JitWriteProtect = NULL;  /* Guest EL1 TTBR0 is identity-mapped RWX */
    ops.BspService      = hyp_bsp_service;
    ops.ApIdle          = hyp_ap_idle;
    ops.WakeVcpu        = hyp_wake_vcpu;
    ops.NumVcpus        = (sh->num_vcpus >= 1u && sh->num_vcpus <= BRICK_MAX_VCPUS)
                            ? sh->num_vcpus : 1u;
    ops.BootDeviceOrder = (CSM_U8)sh->boot_device_order;
    ops.DisableNic      = (CSM_U8)sh->disable_nic;
    ops.DisablePxe      = (CSM_U8)sh->disable_pxe;
    ops.DisableAudio    = (CSM_U8)sh->disable_audio;
    ops.DisableUsb      = (CSM_U8)sh->disable_usb;
    ops.DisableIde      = (CSM_U8)sh->disable_ide;

    if (!sh->disable_audio) {
        ops.Audio.Ctx         = &g_ctx;
        ops.Audio.AudioOutPcm = hyp_audio_out_pcm;
    }
    if (!sh->disable_nic) {
        ops.Net.Ctx        = &g_ctx;
        ops.Net.NetTx      = hyp_net_tx;
        ops.Net.NetRx      = hyp_net_rx;
        ops.Net.NetLinkUp  = hyp_net_link_up;
        ops.Net.NetGetMac  = hyp_net_get_mac;
        ops.Net.GetTicksNs = hyp_get_ticks_ns;
    }

    if (sh->enable_hwmmu != 0u && sh->hwmmu_stride >= CsmHwMmuRequiredArenaBytes()) {
        ops.HwMmuVecPage    = g_hwmmu_vec_page;
        ops.HwMmuArenaBytes = (CSM_SIZE)sh->hwmmu_stride;
        for (CSM_U32 v = 0u; v < ops.NumVcpus; v++) {
            ops.HwMmuArena[v] = (void *)(uintptr_t)(sh->hwmmu_base_ipa + (uint64_t)v * sh->hwmmu_stride);
        }
    }

    CSM_BOOL ok = CsmMachineInit(
        &g_machine,
        &ops,
        (CSM_U8 *)(uintptr_t)sh->ram_ipa,
        sh->ram_size,
        (CSM_U8 *)(uintptr_t)sh->vram_ipa,
        (CSM_U8 *)(uintptr_t)sh->scratch_ipa,
        (CSM_SIZE)sh->scratch_size,
        (CSM_BOOT_MODE)sh->boot_mode,
        (sh->tso_hw_active != 0u) ? CSM_TRUE : CSM_FALSE,
        (sh->enable_jit != 0u) ? CSM_TRUE : CSM_FALSE
    );

    if (!ok) {
        sh->guest_exit_reason = (uint64_t)CSM_EXIT_BOOT_ERROR;
        brick_hvc(BRICK_HVC_EXIT, (uint64_t)CSM_EXIT_BOOT_ERROR, 0, 0, 0, 0, NULL);
        return;
    }

    g_machine.MaxSteps = sh->max_steps;
    sh->hwmmu_active = g_machine.HwMmuEnabled ? 1ULL : 0ULL;

    /* Launch secondary vCPUs (APs) via BRICK_HVC_VCPU_START before entering CsmMachineRun */
    uint32_t launched_aps = 0u;
    for (CSM_U32 v = 1u; v < g_machine.NumVcpus; v++) {
        uint64_t started = brick_hvc(BRICK_HVC_VCPU_START, (uint64_t)v,
                                     BRICK_IPA_GUEST_BASE, 0, 0, 0, NULL);
        if (started) {
            CSM_AP_VCPU *ap = CsmGetApVcpu(&g_machine, v);
            CSM_U64 deadline = hyp_get_ticks_ns(&g_ctx) + 2000000000ULL;
            while (ap && __atomic_load_n(&ap->HostOnline, __ATOMIC_ACQUIRE) == 0u &&
                   hyp_get_ticks_ns(&g_ctx) < deadline) {
                __asm__ volatile("yield");
            }
            if (ap && __atomic_load_n(&ap->HostOnline, __ATOMIC_ACQUIRE) != 0u) {
                launched_aps++;
                CsmLogMsg(&g_machine, "[brick-guest] SMP: vCPU%u online (HWMMU=%u JIT ready)\n",
                          v, ap->Cpu.HwMmu ? 1u : 0u);
            } else {
                CsmLogMsg(&g_machine, "[brick-guest] SMP: vCPU%u startup timeout\n", v);
            }
        }
    }

    CSM_EXIT_REASON reason = CsmMachineRun(&g_machine);

    /* Wait for all secondary vCPUs to tear down JIT/HWMMU and go offline before CsmMachineDestroy */
    if (launched_aps > 0u) {
        CSM_U64 deadline = hyp_get_ticks_ns(&g_ctx) + 2000000000ULL;
        for (CSM_U32 v = 1u; v < g_machine.NumVcpus; v++) {
            CSM_AP_VCPU *ap = CsmGetApVcpu(&g_machine, v);
            while (ap && __atomic_load_n(&ap->HostOnline, __ATOMIC_ACQUIRE) != 0u &&
                   hyp_get_ticks_ns(&g_ctx) < deadline) {
                __asm__ volatile("yield");
            }
        }
    }

    /* Capture HWMMU telemetry before teardown clears Cpu.HwMmu */
    CSM_U64 fills4k = 0, fills2m = 0, bails = 0, cr3s = 0;
    CsmHwMmuGetStats(&g_machine.Cpu, &fills4k, &fills2m, &bails, &cr3s);

    sh->guest_exit_reason  = (uint64_t)reason;
    sh->guest_total_insns  = CsmTotalInsnCount(&g_machine);
    sh->guest_rip          = g_machine.Cpu.Rip;
    sh->hwmmu_fills_4k     = fills4k;
    sh->hwmmu_fills_2m     = fills2m;
    sh->hwmmu_bails        = bails;
    sh->hwmmu_cr3_switches = cr3s;

    CsmMachineDestroy(&g_machine);

    brick_hvc(BRICK_HVC_EXIT, (uint64_t)reason, sh->guest_total_insns, sh->guest_rip, 0, 0, NULL);
}
