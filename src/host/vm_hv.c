/*
 * Brick - macOS Hypervisor.framework VMM Engine (EL1 + Apple Silicon TSO + SMP).
 */

#include "brick_internal.h"

#include <errno.h>
#include <fcntl.h>
#include <mach/mach_time.h>
#include <pthread/qos.h>
#include <stdarg.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

_Static_assert(offsetof(brick_shared_t, ttbr0_root_pa) == 8u, "boot_el1.S SH_OFF_TTBR0_ROOT_PA mismatch");
_Static_assert(offsetof(brick_shared_t, mair_el1) == 16u, "boot_el1.S SH_OFF_MAIR_EL1 mismatch");

typedef struct {
    brick_vm_t *vm;
    uint32_t    vcpu_id;
    uint64_t    entry_ipa;
} brick_ap_start_t;

static void set_err(char *err, size_t cap, const char *fmt, ...) {
    if (!err || cap == 0u) {
        return;
    }
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(err, cap, fmt, ap);
    va_end(ap);
}

static double now_monotonic_sec(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9;
}

void brick_config_init(brick_config_t *cfg) {
    if (!cfg) {
        return;
    }
    memset(cfg, 0, sizeof(*cfg));
    cfg->ram_mb            = 8192ULL;
    cfg->num_vcpus         = 2u;
    cfg->boot_mode         = BRICK_VM_BOOT_AUTO;
    cfg->boot_order        = BRICK_BOOT_ORDER_AUTO;
    cfg->enable_tso        = true;
    cfg->enable_jit        = true;
    cfg->enable_hwmmu      = true;
    cfg->enable_audio      = true;
    cfg->enable_legacy_ide = false;
    cfg->net_mode          = BRICK_NET_NONE;
    cfg->use_4kb_ipa  = true;
    cfg->verbose_log  = false;
}

const char *brick_exit_reason_str(brick_exit_reason_t reason) {
    switch (reason) {
        case BRICK_VM_EXIT_NONE:         return "NONE";
        case BRICK_VM_EXIT_SHUTDOWN:     return "SHUTDOWN";
        case BRICK_VM_EXIT_REBOOT:       return "REBOOT";
        case BRICK_VM_EXIT_USER_ESC:     return "USER_ESC";
        case BRICK_VM_EXIT_TRIPLE_FAULT: return "TRIPLE_FAULT";
        case BRICK_VM_EXIT_BOOT_ERROR:   return "BOOT_ERROR";
        case BRICK_VM_EXIT_MAX_STEPS:    return "MAX_STEPS";
        case BRICK_VM_EXIT_GUEST_PANIC:  return "GUEST_PANIC";
        case BRICK_VM_EXIT_HOST_ERROR:   return "HOST_ERROR";
        default:                         return "UNKNOWN";
    }
}

void brick_vm_set_callbacks(brick_vm_t *vm, const brick_callbacks_t *callbacks) {
    if (!vm) {
        return;
    }
    if (callbacks) {
        vm->cfg.callbacks = *callbacks;
    } else {
        memset(&vm->cfg.callbacks, 0, sizeof(vm->cfg.callbacks));
    }
}

void brick_vm_get_live_stats(const brick_vm_t *vm, brick_stats_t *out) {
    if (!out) {
        return;
    }
    memset(out, 0, sizeof(*out));
    if (!vm || !vm->shared) {
        return;
    }
    out->tso_active         = vm->tso_active;
    out->hwmmu_active       = (vm->shared->hwmmu_active != 0ULL);
    out->net_link_up        = brick_net_link_up(vm->net);
    out->num_vcpus          = vm->shared->num_vcpus;
    out->fb_width           = vm->shared->fb_width;
    out->fb_height          = vm->shared->fb_height;
    out->total_insns        = vm->shared->guest_total_insns;
    out->last_rip           = vm->shared->guest_rip;
    out->hwmmu_fills_4k     = vm->shared->hwmmu_fills_4k;
    out->hwmmu_fills_2m     = vm->shared->hwmmu_fills_2m;
    out->hwmmu_bails        = vm->shared->hwmmu_bails;
    out->hwmmu_cr3_switches = vm->shared->hwmmu_cr3_switches;
    out->fb_present_count   = vm->shared->fb_present_count;
    out->hvc_count          = atomic_load_explicit(&vm->hvc_count, memory_order_relaxed);
    if (vm->run_start_sec > 0.0) {
        out->elapsed_sec = now_monotonic_sec() - vm->run_start_sec;
    }
}

static bool load_guest_binary(brick_vm_t *vm, const char *path, char *err, size_t err_cap) {
    if (!path || path[0] == '\0') {
        set_err(err, err_cap, "guest_bin_path is required");
        return false;
    }
    int fd = open(path, O_RDONLY);
    if (fd < 0) {
        set_err(err, err_cap, "failed to open guest payload '%s': %s", path, strerror(errno));
        return false;
    }
    struct stat st;
    if (fstat(fd, &st) != 0) {
        set_err(err, err_cap, "fstat('%s') failed: %s", path, strerror(errno));
        close(fd);
        return false;
    }
    uint64_t max_img = BRICK_IPA_GUEST_SIZE - (BRICK_MAX_VCPUS * BRICK_VCPU_STACK_SIZE);
    if (st.st_size <= 0 || (uint64_t)st.st_size > max_img) {
        set_err(err, err_cap, "invalid guest payload size %lld (max %llu)",
                (long long)st.st_size, (unsigned long long)max_img);
        close(fd);
        return false;
    }

    size_t done = 0u;
    size_t total = (size_t)st.st_size;
    while (done < total) {
        ssize_t n = read(fd, vm->guest_img_hva + done, total - done);
        if (n < 0) {
            if (errno == EINTR) continue;
            set_err(err, err_cap, "read('%s') failed: %s", path, strerror(errno));
            close(fd);
            return false;
        }
        if (n == 0) break;
        done += (size_t)n;
    }
    close(fd);
    if (done != total) {
        set_err(err, err_cap, "short read on '%s' (%zu / %zu)", path, done, total);
        return false;
    }
    return true;
}

static void log_host_line(brick_vm_t *vm, const char *msg, size_t len) {
    pthread_mutex_lock(&vm->io_lock);
    if (vm->cfg.callbacks.on_log) {
        vm->cfg.callbacks.on_log(vm->cfg.callbacks.user_data, msg, len);
    } else if (vm->cfg.verbose_log) {
        fwrite(msg, 1u, len, stderr);
        fflush(stderr);
    }
    pthread_mutex_unlock(&vm->io_lock);
}

static bool configure_vcpu_tso(hv_vcpu_t vcpu, bool enable, uint32_t vcpu_id) {
    if (!enable) {
        return false;
    }
    uint64_t actlr = 0ULL;
    hv_vcpu_get_sys_reg(vcpu, HV_SYS_REG_ACTLR_EL1, &actlr);
    hv_return_t trc = hv_vcpu_set_sys_reg(vcpu, HV_SYS_REG_ACTLR_EL1, actlr | (1ULL << 1));
    uint64_t readback = 0ULL;
    hv_vcpu_get_sys_reg(vcpu, HV_SYS_REG_ACTLR_EL1, &readback);
    if (trc == HV_SUCCESS && (readback & (1ULL << 1)) != 0ULL) {
        return true;
    }
    fprintf(stderr, "[brick] WARNING: vCPU%u ACTLR_EL1.EnTSO failed (rc=0x%x, readback=0x%llx)\n",
            vcpu_id, (unsigned)trc, (unsigned long long)readback);
    return false;
}

static void dump_vcpu_crash(brick_vm_t *vm, uint32_t vcpu_id, hv_vcpu_t vcpu, const hv_vcpu_exit_t *ex) {
    uint64_t pc = 0, cpsr = 0, sp1 = 0, sctlr = 0, tcr = 0, ttbr0 = 0, ttbr1 = 0, vbar = 0;
    hv_vcpu_get_reg(vcpu, HV_REG_PC, &pc);
    hv_vcpu_get_reg(vcpu, HV_REG_CPSR, &cpsr);
    hv_vcpu_get_sys_reg(vcpu, HV_SYS_REG_SP_EL1, &sp1);
    hv_vcpu_get_sys_reg(vcpu, HV_SYS_REG_SCTLR_EL1, &sctlr);
    hv_vcpu_get_sys_reg(vcpu, HV_SYS_REG_TCR_EL1, &tcr);
    hv_vcpu_get_sys_reg(vcpu, HV_SYS_REG_TTBR0_EL1, &ttbr0);
    hv_vcpu_get_sys_reg(vcpu, HV_SYS_REG_TTBR1_EL1, &ttbr1);
    hv_vcpu_get_sys_reg(vcpu, HV_SYS_REG_VBAR_EL1, &vbar);
    pthread_mutex_lock(&vm->io_lock);
    fprintf(stderr,
            "\n[brick] UNEXPECTED VM EXIT vCPU%u reason=%u ESR=0x%llx (EC=0x%02x) VA=0x%llx IPA=0x%llx\n"
            "  PC=0x%llx CPSR=0x%llx SP_EL1=0x%llx\n"
            "  SCTLR=0x%llx TCR=0x%llx TTBR0=0x%llx TTBR1=0x%llx VBAR=0x%llx\n",
            vcpu_id,
            (unsigned)ex->reason,
            (unsigned long long)ex->exception.syndrome,
            (unsigned)((ex->exception.syndrome >> 26) & 0x3Fu),
            (unsigned long long)ex->exception.virtual_address,
            (unsigned long long)ex->exception.physical_address,
            (unsigned long long)pc, (unsigned long long)cpsr, (unsigned long long)sp1,
            (unsigned long long)sctlr, (unsigned long long)tcr,
            (unsigned long long)ttbr0, (unsigned long long)ttbr1, (unsigned long long)vbar);
    pthread_mutex_unlock(&vm->io_lock);
}

void brick_vm_wake_vcpu(brick_vm_t *vm, uint32_t vcpu_id) {
    if (!vm || vcpu_id >= BRICK_MAX_VCPUS) {
        return;
    }
    pthread_mutex_lock(&vm->yield_lock[vcpu_id]);
    vm->yield_wake_pending[vcpu_id] = true;
    pthread_cond_signal(&vm->yield_cv[vcpu_id]);
    pthread_mutex_unlock(&vm->yield_lock[vcpu_id]);
}

void brick_vm_wake_yield(brick_vm_t *vm) {
    brick_vm_wake_vcpu(vm, 0u);
}

static bool handle_hvc(brick_vm_t *vm, uint32_t vcpu_id, hv_vcpu_t vcpu,
                       brick_exit_reason_t *exit_out);

static void *ap_vcpu_thread_main(void *arg) {
    brick_ap_start_t info = *(brick_ap_start_t *)arg;
    free(arg);

    /* Pin AP vCPU threads onto Apple Silicon Performance cores */
    pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);

    brick_vm_t *vm      = info.vm;
    uint32_t    vcpu_id = info.vcpu_id;

    hv_vcpu_t vcpu = 0;
    hv_vcpu_exit_t *vcpu_exit = NULL;
    hv_return_t rc = hv_vcpu_create(&vcpu, &vcpu_exit, NULL);
    if (rc != HV_SUCCESS) {
        pthread_mutex_lock(&vm->io_lock);
        fprintf(stderr, "[brick] AP vCPU%u hv_vcpu_create() failed: 0x%x\n", vcpu_id, (unsigned)rc);
        pthread_mutex_unlock(&vm->io_lock);
        return NULL;
    }

    vm->vcpus[vcpu_id] = vcpu;
    atomic_store_explicit(&vm->vcpu_active[vcpu_id], true, memory_order_release);

    (void)configure_vcpu_tso(vcpu, vm->cfg.enable_tso, vcpu_id);
    hv_vcpu_set_vtimer_offset(vcpu, vm->boot_mach_time);
    hv_vcpu_set_vtimer_mask(vcpu, true);

    hv_vcpu_set_reg(vcpu, HV_REG_PC, info.entry_ipa);
    hv_vcpu_set_reg(vcpu, HV_REG_X0, (uint64_t)vcpu_id);
    hv_vcpu_set_reg(vcpu, HV_REG_CPSR, 0x3C5ULL);

    brick_exit_reason_t ap_exit = BRICK_VM_EXIT_NONE;
    while (!atomic_load_explicit(&vm->stop_requested, memory_order_acquire)) {
        rc = hv_vcpu_run(vcpu);
        if (rc != HV_SUCCESS) {
            pthread_mutex_lock(&vm->io_lock);
            fprintf(stderr, "[brick] AP vCPU%u hv_vcpu_run() failed: 0x%x\n", vcpu_id, (unsigned)rc);
            pthread_mutex_unlock(&vm->io_lock);
            break;
        }

        switch (vcpu_exit->reason) {
            case HV_EXIT_REASON_EXCEPTION: {
                uint32_t ec = (uint32_t)((vcpu_exit->exception.syndrome >> 26) & 0x3Fu);
                if (ec == 0x16u) {
                    if (!handle_hvc(vm, vcpu_id, vcpu, &ap_exit)) {
                        goto ap_done;
                    }
                } else if (ec == 0x01u) {
                    uint64_t pc = 0;
                    hv_vcpu_get_reg(vcpu, HV_REG_PC, &pc);
                    hv_vcpu_set_reg(vcpu, HV_REG_PC, pc + 4ULL);
                    usleep(500);
                } else {
                    dump_vcpu_crash(vm, vcpu_id, vcpu, vcpu_exit);
                    goto ap_done;
                }
                break;
            }

            case HV_EXIT_REASON_VTIMER_ACTIVATED:
                hv_vcpu_set_vtimer_mask(vcpu, true);
                break;

            case HV_EXIT_REASON_CANCELED:
                if (atomic_load_explicit(&vm->stop_requested, memory_order_acquire)) {
                    goto ap_done;
                }
                break;

            default:
                dump_vcpu_crash(vm, vcpu_id, vcpu, vcpu_exit);
                goto ap_done;
        }
    }

ap_done:
    atomic_store_explicit(&vm->vcpu_active[vcpu_id], false, memory_order_release);
    hv_vcpu_destroy(vcpu);
    return NULL;
}

static bool handle_hvc(brick_vm_t *vm, uint32_t vcpu_id, hv_vcpu_t vcpu,
                       brick_exit_reason_t *exit_out) {
    uint64_t op = 0, a1 = 0, a2 = 0, a3 = 0, a4 = 0, a5 = 0;
    hv_vcpu_get_reg(vcpu, HV_REG_X0, &op);
    hv_vcpu_get_reg(vcpu, HV_REG_X1, &a1);
    hv_vcpu_get_reg(vcpu, HV_REG_X2, &a2);
    hv_vcpu_get_reg(vcpu, HV_REG_X3, &a3);
    hv_vcpu_get_reg(vcpu, HV_REG_X4, &a4);
    hv_vcpu_get_reg(vcpu, HV_REG_X5, &a5);

    atomic_fetch_add_explicit(&vm->hvc_count, 1ULL, memory_order_relaxed);
    if (op < 24ULL) {
        atomic_fetch_add_explicit(&vm->hvc_op_counts[op], 1ULL, memory_order_relaxed);
    }
    uint64_t ret0 = 0ULL;
    uint64_t ret1 = 0ULL;

    switch (op) {
        case BRICK_HVC_EXIT:
            *exit_out = (brick_exit_reason_t)a1;
            return false;

        case BRICK_HVC_VCPU_STOP:
            return false;

        case BRICK_HVC_VCPU_START: {
            uint32_t target_id = (uint32_t)a1;
            uint64_t entry_ipa = a2;
            if (vcpu_id == 0u && target_id >= 1u && target_id < vm->shared->num_vcpus &&
                target_id < BRICK_MAX_VCPUS && !vm->ap_spawned[target_id]) {
                brick_ap_start_t *arg = (brick_ap_start_t *)malloc(sizeof(*arg));
                if (arg) {
                    arg->vm        = vm;
                    arg->vcpu_id   = target_id;
                    arg->entry_ipa = entry_ipa;
                    if (pthread_create(&vm->ap_threads[target_id], NULL, ap_vcpu_thread_main, arg) == 0) {
                        vm->ap_spawned[target_id] = true;
                        ret0 = 1ULL;
                    } else {
                        free(arg);
                    }
                }
            }
            break;
        }

        case BRICK_HVC_PANIC: {
            pthread_mutex_lock(&vm->io_lock);
            fprintf(stderr,
                    "\n[brick] GUEST EL1 EXCEPTION vCPU%u (slot=%llu): ESR=0x%016llx FAR=0x%016llx ELR=0x%016llx SPSR=0x%016llx\n",
                    vcpu_id, (unsigned long long)a5, (unsigned long long)a1,
                    (unsigned long long)a2, (unsigned long long)a3,
                    (unsigned long long)a4);
            pthread_mutex_unlock(&vm->io_lock);
            vm->guest_panic_code = a1;
            *exit_out = BRICK_VM_EXIT_GUEST_PANIC;
            return false;
        }

        case BRICK_HVC_LOG: {
            uint64_t len = (a2 > 4096ULL) ? 4096ULL : a2;
            const char *msg = (const char *)brick_ipa_to_hva(vm, a1, len);
            if (msg && len > 0ULL) {
                log_host_line(vm, msg, (size_t)len);
            }
            break;
        }

        case BRICK_HVC_SERIAL_OUT: {
            uint8_t ch = (uint8_t)(a1 & 0xFFu);
            pthread_mutex_lock(&vm->io_lock);
            if (vm->cfg.callbacks.on_serial_out) {
                vm->cfg.callbacks.on_serial_out(vm->cfg.callbacks.user_data, ch);
            } else {
                fputc((int)ch, stdout);
                fflush(stdout);
            }
            pthread_mutex_unlock(&vm->io_lock);
            break;
        }

        case BRICK_HVC_SERIAL_IN: {
            uint8_t b = 0u;
            if (brick_input_pop_serial(&vm->input, &b)) {
                ret0 = 1ULL;
                ret1 = (uint64_t)b;
            }
            break;
        }

        case BRICK_HVC_WALL_CLOCK: {
            time_t now = time(NULL);
            struct tm gmt;
            gmtime_r(&now, &gmt);
            uint64_t year = (uint64_t)(gmt.tm_year + 1900);
            uint64_t mon  = (uint64_t)(gmt.tm_mon + 1);
            uint64_t day  = (uint64_t)gmt.tm_mday;
            uint64_t hr   = (uint64_t)gmt.tm_hour;
            uint64_t min  = (uint64_t)gmt.tm_min;
            ret0 = (year << 32) | (mon << 24) | (day << 16) | (hr << 8) | min;
            ret1 = (uint64_t)gmt.tm_sec;
            break;
        }

        case BRICK_HVC_DISK_SIZE:
            if (a1 < 2ULL) {
                ret0 = brick_disk_size(&vm->disks[a1]);
            }
            break;

        case BRICK_HVC_DISK_READ: {
            if (a1 < 2ULL && a3 <= (64ULL << 20)) {
                void *dst = brick_ipa_to_hva(vm, a4, a3);
                if (dst && brick_disk_read(&vm->disks[a1], a2, (uint32_t)a3, dst)) {
                    ret0 = 1ULL;
                }
            }
            break;
        }

        case BRICK_HVC_DISK_WRITE: {
            if (a1 < 2ULL && a3 <= (64ULL << 20)) {
                const void *src = brick_ipa_to_hva(vm, a4, a3);
                if (src && brick_disk_write(&vm->disks[a1], a2, (uint32_t)a3, src)) {
                    ret0 = 1ULL;
                }
            }
            break;
        }

        case BRICK_HVC_PRESENT_FB: {
            uint32_t w = (uint32_t)a2;
            uint32_t h = (uint32_t)a3;
            uint32_t pitch = (uint32_t)a4;
            if (w > 0u && h > 0u && pitch >= w && h <= 4096u && pitch <= 8192u) {
                uint64_t bytes = (uint64_t)h * (uint64_t)pitch * 4ULL;
                const uint32_t *px = (const uint32_t *)brick_ipa_to_hva(vm, a1, bytes);
                if (px) {
                    if (vm->fb_ppm_path[0] != '\0') {
                        brick_fb_capture(vm, px, w, h, pitch);
                    }
                    if (vm->cfg.callbacks.on_present_fb) {
                        vm->cfg.callbacks.on_present_fb(vm->cfg.callbacks.user_data, px, w, h, pitch);
                    }
                }
            }
            break;
        }

        case BRICK_HVC_POLL_INPUT: {
            uint32_t max_ev = (a2 > 64ULL) ? 64u : (uint32_t)a2;
            if (max_ev > 0u) {
                brick_input_event_t *dst = (brick_input_event_t *)brick_ipa_to_hva(
                    vm, a1, (uint64_t)max_ev * sizeof(brick_input_event_t));
                if (dst) {
                    ret0 = (uint64_t)brick_input_pop(&vm->input, dst, max_ev);
                }
            }
            break;
        }

        case BRICK_HVC_AUDIO_PCM: {
            uint32_t frames   = (uint32_t)a2;
            uint32_t rate_hz  = (uint32_t)a3;
            uint32_t channels = (uint32_t)a4;
            if (frames > 0u && frames <= 8192u && channels >= 1u && channels <= 8u) {
                uint64_t bytes = (uint64_t)frames * (uint64_t)channels * sizeof(int16_t);
                const int16_t *pcm = (const int16_t *)brick_ipa_to_hva(vm, a1, bytes);
                if (pcm) {
                    if (vm->cfg.callbacks.on_audio_pcm) {
                        vm->cfg.callbacks.on_audio_pcm(vm->cfg.callbacks.user_data,
                                                       pcm, frames, rate_hz, channels);
                    } else if (vm->audio) {
                        brick_audio_write_pcm(vm->audio, pcm, frames, rate_hz, channels);
                    }
                }
            }
            break;
        }

        case BRICK_HVC_NET_TX: {
            if (vm->net && a2 > 0ULL && a2 <= 2048ULL) {
                const uint8_t *frame = (const uint8_t *)brick_ipa_to_hva(vm, a1, a2);
                if (frame && brick_net_tx(vm->net, frame, (uint32_t)a2)) {
                    ret0 = 1ULL;
                }
            }
            break;
        }

        case BRICK_HVC_NET_RX: {
            if (vm->net && a2 > 0ULL && a2 <= 2048ULL) {
                uint8_t *dst = (uint8_t *)brick_ipa_to_hva(vm, a1, a2);
                if (dst) {
                    ret0 = (uint64_t)brick_net_rx(vm->net, dst, (uint32_t)a2);
                }
            }
            break;
        }

        case BRICK_HVC_NET_INFO: {
            uint8_t mac[6];
            brick_net_get_mac(vm->net, mac);
            ret0 = brick_net_link_up(vm->net) ? 1ULL : 0ULL;
            ret1 = (uint64_t)mac[0] |
                   ((uint64_t)mac[1] << 8) |
                   ((uint64_t)mac[2] << 16) |
                   ((uint64_t)mac[3] << 24) |
                   ((uint64_t)mac[4] << 32) |
                   ((uint64_t)mac[5] << 40);
            break;
        }

        case BRICK_HVC_YIELD:
            if (vcpu_id < BRICK_MAX_VCPUS && a1 > 0ULL && a1 <= 50000ULL &&
                !atomic_load_explicit(&vm->stop_requested, memory_order_acquire)) {
                pthread_mutex_lock(&vm->yield_lock[vcpu_id]);
                bool skip_sleep = vm->yield_wake_pending[vcpu_id];
                vm->yield_wake_pending[vcpu_id] = false;
                if (!skip_sleep && vcpu_id == 0u && vm->shared &&
                    (__atomic_load_n(&vm->shared->input_pending, __ATOMIC_ACQUIRE) != 0u ||
                     __atomic_load_n(&vm->shared->serial_rx_pending, __ATOMIC_ACQUIRE) != 0u ||
                     __atomic_load_n(&vm->shared->net_rx_pending, __ATOMIC_ACQUIRE) != 0u)) {
                    skip_sleep = true;
                }
                if (!skip_sleep &&
                    !atomic_load_explicit(&vm->stop_requested, memory_order_acquire)) {
                    struct timespec rel;
                    rel.tv_sec  = (time_t)(a1 / 1000000ULL);
                    rel.tv_nsec = (long)((a1 % 1000000ULL) * 1000ULL);
                    pthread_cond_timedwait_relative_np(&vm->yield_cv[vcpu_id],
                                                       &vm->yield_lock[vcpu_id], &rel);
                    vm->yield_wake_pending[vcpu_id] = false;
                }
                pthread_mutex_unlock(&vm->yield_lock[vcpu_id]);
            }
            break;

        case BRICK_HVC_VCPU_WAKE:
            if (a1 < BRICK_MAX_VCPUS) {
                brick_vm_wake_vcpu(vm, (uint32_t)a1);
            }
            break;

        default:
            pthread_mutex_lock(&vm->io_lock);
            fprintf(stderr, "[brick] unknown HVC op=0x%llx on vCPU%u\n",
                    (unsigned long long)op, vcpu_id);
            pthread_mutex_unlock(&vm->io_lock);
            ret0 = (uint64_t)-1LL;
            break;
    }

    hv_vcpu_set_reg(vcpu, HV_REG_X0, ret0);
    hv_vcpu_set_reg(vcpu, HV_REG_X1, ret1);
    return true;
}

brick_vm_t *brick_vm_create(const brick_config_t *cfg, char *err_buf, size_t err_cap) {
    if (!cfg) {
        set_err(err_buf, err_cap, "NULL config");
        return NULL;
    }

    brick_vm_t *vm = (brick_vm_t *)calloc(1u, sizeof(*vm));
    if (!vm) {
        set_err(err_buf, err_cap, "out of memory");
        return NULL;
    }
    vm->cfg         = *cfg;
    vm->disks[0].fd = -1;
    vm->disks[1].fd = -1;
    pthread_mutex_init(&vm->io_lock, NULL);
    for (uint32_t v = 0u; v < BRICK_MAX_VCPUS; v++) {
        pthread_mutex_init(&vm->yield_lock[v], NULL);
        pthread_cond_init(&vm->yield_cv[v], NULL);
    }
    brick_input_init(&vm->input);

    if (cfg->fb_ppm_path && cfg->fb_ppm_path[0] != '\0') {
        snprintf(vm->fb_ppm_path, sizeof(vm->fb_ppm_path), "%s", cfg->fb_ppm_path);
    }

    uint64_t ram_mb = cfg->ram_mb;
    if (ram_mb < 64ULL) {
        ram_mb = 64ULL;
    }
    vm->ram_size = ((ram_mb << 20) + (BRICK_ALIGN_2M - 1ULL)) & ~(BRICK_ALIGN_2M - 1ULL);

    uint32_t req_cpus = cfg->num_vcpus;
    if (req_cpus < 1u) req_cpus = 1u;
    if (req_cpus > BRICK_MAX_VCPUS) req_cpus = BRICK_MAX_VCPUS;
    uint32_t host_max_vcpus = BRICK_MAX_VCPUS;
    if (hv_vm_get_max_vcpu_count(&host_max_vcpus) == HV_SUCCESS && req_cpus > host_max_vcpus) {
        req_cpus = host_max_vcpus;
    }

    /* Open backing disk images */
    if (!brick_disk_open(&vm->disks[0], cfg->cdrom_path, false, err_buf, err_cap) ||
        !brick_disk_open(&vm->disks[1], cfg->hdd_path, true, err_buf, err_cap)) {
        brick_vm_destroy(vm);
        return NULL;
    }

    /* Optional host Audio & Networking backends */
    if (cfg->enable_audio && !cfg->callbacks.on_audio_pcm) {
        vm->audio = brick_audio_create();
    }
    if (cfg->net_mode != BRICK_NET_NONE) {
        vm->net = brick_net_create(cfg->net_mode, cfg->verbose_log);
    }

    /* Configure Hypervisor.framework VM (macOS 26+, 4 KiB IPA granule default) */
    hv_vm_config_t vm_cfg = hv_vm_config_create();
    if (!vm_cfg) {
        set_err(err_buf, err_cap, "hv_vm_config_create() failed");
        brick_vm_destroy(vm);
        return NULL;
    }

    uint32_t max_ipa_bits = 36u;
    if (hv_vm_config_get_max_ipa_size(&max_ipa_bits) == HV_SUCCESS) {
        uint64_t need_end = BRICK_IPA_RAM_BASE + vm->ram_size;
        uint32_t want_bits = 36u;
        while (want_bits < max_ipa_bits && (1ULL << want_bits) < need_end) {
            want_bits++;
        }
        if ((1ULL << want_bits) < need_end) {
            set_err(err_buf, err_cap,
                    "requested RAM (%llu MiB) exceeds host max IPA size (%u bits)",
                    (unsigned long long)(vm->ram_size >> 20), max_ipa_bits);
            os_release(vm_cfg);
            brick_vm_destroy(vm);
            return NULL;
        }
        hv_vm_config_set_ipa_size(vm_cfg, want_bits);
    }

    if (cfg->use_4kb_ipa) {
        hv_return_t grc = hv_vm_config_set_ipa_granule(vm_cfg, HV_IPA_GRANULE_4KB);
        if (grc != HV_SUCCESS) {
            set_err(err_buf, err_cap, "hv_vm_config_set_ipa_granule(4KB) failed: 0x%x", (unsigned)grc);
            os_release(vm_cfg);
            brick_vm_destroy(vm);
            return NULL;
        }
    }

    hv_return_t rc = hv_vm_create(vm_cfg);
    os_release(vm_cfg);
    if (rc != HV_SUCCESS) {
        if (rc == HV_DENIED) {
            set_err(err_buf, err_cap,
                    "hv_vm_create() returned HV_DENIED (missing com.apple.security.hypervisor entitlement?)");
        } else {
            set_err(err_buf, err_cap, "hv_vm_create() failed: 0x%x", (unsigned)rc);
        }
        brick_vm_destroy(vm);
        return NULL;
    }
    vm->vm_created = true;

    /* Allocate and map all 2 MiB-aligned guest IPA regions (size HWMMU & JIT to active vCPUs) */
    uint64_t hwmmu_map_size = BRICK_IPA_HWMMU_STRIDE * (uint64_t)req_cpus;
    uint64_t jit_map_size   = BRICK_IPA_JIT_BSP_SIZE + BRICK_IPA_JIT_AP_SIZE * (uint64_t)(req_cpus - 1u);
    void *shared_hva = NULL;
    void *guest_hva  = NULL;
    if (!brick_mem_add_region(vm, BRICK_IPA_GUEST_BASE,   BRICK_IPA_GUEST_SIZE,   &guest_hva,  err_buf, err_cap) ||
        !brick_mem_add_region(vm, BRICK_IPA_SHARED_BASE,  BRICK_IPA_SHARED_SIZE,  &shared_hva, err_buf, err_cap) ||
        !brick_mem_add_region(vm, BRICK_IPA_VRAM_BASE,    BRICK_IPA_VRAM_SIZE,    NULL,        err_buf, err_cap) ||
        !brick_mem_add_region(vm, BRICK_IPA_SCRATCH_BASE, BRICK_IPA_SCRATCH_SIZE, NULL,        err_buf, err_cap) ||
        !brick_mem_add_region(vm, BRICK_IPA_HWMMU_BASE,   hwmmu_map_size,         NULL,        err_buf, err_cap) ||
        !brick_mem_add_region(vm, BRICK_IPA_JIT_BASE,     jit_map_size,           NULL,        err_buf, err_cap) ||
        !brick_mem_add_region(vm, BRICK_IPA_RAM_BASE,     vm->ram_size,           NULL,        err_buf, err_cap)) {
        brick_vm_destroy(vm);
        return NULL;
    }
    vm->guest_img_hva = (uint8_t *)guest_hva;
    vm->shared        = (brick_shared_t *)shared_hva;

    if (!load_guest_binary(vm, cfg->guest_bin_path, err_buf, err_cap)) {
        brick_vm_destroy(vm);
        return NULL;
    }

    uint64_t ttbr0_root_pa = 0ULL;
    if (!brick_mem_build_ttbr0(vm, &ttbr0_root_pa, err_buf, err_cap)) {
        brick_vm_destroy(vm);
        return NULL;
    }

    /*
     * Disable legacy PIIX3 IDE in UEFI mode (or auto-booting a GPT HDD) so
     * modern OSes like Windows 11 see a single ICH9 AHCI 1.3 controller rather
     * than duplicate disks via both storahci.sys and pciide.sys.
     */
    bool hdd_is_gpt = false;
    if (brick_disk_size(&vm->disks[1]) >= 1024ULL) {
        uint8_t gpt_sig[8] = {0};
        if (brick_disk_read(&vm->disks[1], 512ULL, sizeof(gpt_sig), gpt_sig) &&
            memcmp(gpt_sig, "EFI PART", 8) == 0) {
            hdd_is_gpt = true;
        }
    }
    bool uefi_selected = (cfg->boot_mode == BRICK_VM_BOOT_UEFI_X64 ||
                          cfg->boot_mode == BRICK_VM_BOOT_UEFI_IA32 ||
                          (cfg->boot_mode == BRICK_VM_BOOT_AUTO && hdd_is_gpt &&
                           (cfg->cdrom_path == NULL || cfg->boot_order == BRICK_BOOT_ORDER_HDD)));
    bool disable_ide = (!cfg->enable_legacy_ide) && uefi_selected;

    brick_shared_t *sh = vm->shared;
    memset(sh, 0, sizeof(*sh));
    sh->magic             = BRICK_ABI_MAGIC;
    sh->version           = BRICK_ABI_VERSION;
    sh->ttbr0_root_pa     = ttbr0_root_pa;
    sh->mair_el1          = 0x00000000000000FFULL;
    sh->ram_ipa           = BRICK_IPA_RAM_BASE;
    sh->ram_size          = vm->ram_size;
    sh->vram_ipa          = BRICK_IPA_VRAM_BASE;
    sh->scratch_ipa       = BRICK_IPA_SCRATCH_BASE;
    sh->scratch_size      = BRICK_IPA_SCRATCH_SIZE;
    sh->hwmmu_base_ipa    = BRICK_IPA_HWMMU_BASE;
    sh->hwmmu_stride      = BRICK_IPA_HWMMU_STRIDE;
    sh->jit_base_ipa      = BRICK_IPA_JIT_BASE;
    sh->jit_bsp_size      = BRICK_IPA_JIT_BSP_SIZE;
    sh->jit_ap_size       = BRICK_IPA_JIT_AP_SIZE;
    sh->max_steps         = cfg->max_steps;
    sh->num_vcpus         = req_cpus;
    sh->boot_mode         = (uint32_t)cfg->boot_mode;
    sh->boot_device_order = (uint32_t)cfg->boot_order;
    sh->enable_jit        = cfg->enable_jit ? 1u : 0u;
    sh->enable_hwmmu      = cfg->enable_hwmmu ? 1u : 0u;
    sh->disable_audio     = cfg->enable_audio ? 0u : 1u;
    sh->disable_nic       = (cfg->net_mode == BRICK_NET_NONE) ? 1u : 0u;
    sh->disable_pxe       = (cfg->net_mode == BRICK_NET_NONE) ? 1u : 0u;
    sh->disable_usb       = 0u;
    sh->disable_ide       = disable_ide ? 1u : 0u;
    sh->disk_size[0]      = brick_disk_size(&vm->disks[0]);
    sh->disk_size[1]      = brick_disk_size(&vm->disks[1]);
    sh->net_link_up       = brick_net_link_up(vm->net) ? 1u : 0u;
    brick_net_get_mac(vm->net, sh->net_mac);
    brick_input_bind_shared(&vm->input, &sh->input_pending, &sh->serial_rx_pending);
    if (vm->net) {
        brick_net_bind_vm(vm->net, vm, &sh->net_rx_pending);
    }

    vm->boot_mach_time = mach_absolute_time();
    return vm;
}

brick_exit_reason_t brick_vm_run(brick_vm_t *vm, brick_stats_t *stats_out) {
    if (!vm || !vm->vm_created) {
        return BRICK_VM_EXIT_HOST_ERROR;
    }

    /* Pin BSP vCPU thread onto an Apple Silicon Performance core */
    pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);

    vm->run_start_sec = now_monotonic_sec();
    brick_exit_reason_t exit_reason = BRICK_VM_EXIT_NONE;

    hv_vcpu_t vcpu = 0;
    hv_vcpu_exit_t *vcpu_exit = NULL;
    hv_return_t rc = hv_vcpu_create(&vcpu, &vcpu_exit, NULL);
    if (rc != HV_SUCCESS) {
        fprintf(stderr, "[brick] BSP hv_vcpu_create() failed: 0x%x\n", (unsigned)rc);
        return BRICK_VM_EXIT_HOST_ERROR;
    }
    vm->vcpus[0] = vcpu;
    atomic_store_explicit(&vm->vcpu_active[0], true, memory_order_release);

    vm->tso_active = configure_vcpu_tso(vcpu, vm->cfg.enable_tso, 0u);
    vm->shared->tso_hw_active = vm->tso_active ? 1u : 0u;

    hv_vcpu_set_vtimer_offset(vcpu, vm->boot_mach_time);
    hv_vcpu_set_vtimer_mask(vcpu, true);

    hv_vcpu_set_reg(vcpu, HV_REG_PC, BRICK_IPA_GUEST_BASE);
    hv_vcpu_set_reg(vcpu, HV_REG_X0, 0ULL);
    hv_vcpu_set_reg(vcpu, HV_REG_CPSR, 0x3C5ULL);

    atomic_store_explicit(&vm->stop_requested, false, memory_order_release);
    atomic_store_explicit(&vm->running, true, memory_order_release);

    while (!atomic_load_explicit(&vm->stop_requested, memory_order_acquire)) {
        rc = hv_vcpu_run(vcpu);
        if (rc != HV_SUCCESS) {
            fprintf(stderr, "[brick] BSP hv_vcpu_run() failed: 0x%x\n", (unsigned)rc);
            exit_reason = BRICK_VM_EXIT_HOST_ERROR;
            break;
        }

        switch (vcpu_exit->reason) {
            case HV_EXIT_REASON_EXCEPTION: {
                uint32_t ec = (uint32_t)((vcpu_exit->exception.syndrome >> 26) & 0x3Fu);
                if (ec == 0x16u) {
                    if (!handle_hvc(vm, 0u, vcpu, &exit_reason)) {
                        goto done;
                    }
                } else if (ec == 0x01u) {
                    uint64_t pc = 0;
                    hv_vcpu_get_reg(vcpu, HV_REG_PC, &pc);
                    hv_vcpu_set_reg(vcpu, HV_REG_PC, pc + 4ULL);
                    usleep(500);
                } else {
                    dump_vcpu_crash(vm, 0u, vcpu, vcpu_exit);
                    exit_reason = BRICK_VM_EXIT_HOST_ERROR;
                    goto done;
                }
                break;
            }

            case HV_EXIT_REASON_VTIMER_ACTIVATED:
                hv_vcpu_set_vtimer_mask(vcpu, true);
                break;

            case HV_EXIT_REASON_CANCELED:
                if (atomic_load_explicit(&vm->stop_requested, memory_order_acquire)) {
                    exit_reason = BRICK_VM_EXIT_USER_ESC;
                    goto done;
                }
                break;

            default:
                dump_vcpu_crash(vm, 0u, vcpu, vcpu_exit);
                exit_reason = BRICK_VM_EXIT_HOST_ERROR;
                goto done;
        }
    }

done:
    if (exit_reason == BRICK_VM_EXIT_NONE &&
        atomic_load_explicit(&vm->stop_requested, memory_order_acquire)) {
        exit_reason = BRICK_VM_EXIT_USER_ESC;
    }
    /* Signal and join any active AP threads before tearing down BSP */
    atomic_store_explicit(&vm->stop_requested, true, memory_order_release);
    for (uint32_t v = 0u; v < BRICK_MAX_VCPUS; v++) {
        brick_vm_wake_vcpu(vm, v);
    }
    hv_vcpu_t ap_list[BRICK_MAX_VCPUS];
    uint32_t ap_cnt = 0u;
    for (uint32_t v = 1u; v < BRICK_MAX_VCPUS; v++) {
        if (atomic_load_explicit(&vm->vcpu_active[v], memory_order_acquire)) {
            ap_list[ap_cnt++] = vm->vcpus[v];
        }
    }
    if (ap_cnt > 0u) {
        hv_vcpus_exit(ap_list, ap_cnt);
    }
    for (uint32_t v = 1u; v < BRICK_MAX_VCPUS; v++) {
        if (vm->ap_spawned[v]) {
            pthread_join(vm->ap_threads[v], NULL);
            vm->ap_spawned[v] = false;
        }
    }

    atomic_store_explicit(&vm->running, false, memory_order_release);

    if (vm->fb_ppm_path[0] != '\0' && vm->last_fb != NULL) {
        brick_fb_write_ppm(vm, vm->fb_ppm_path);
    }

    if (stats_out) {
        brick_vm_get_live_stats(vm, stats_out);
        stats_out->exit_reason = exit_reason;
    }

    if (vm->cfg.verbose_log) {
        static const char *const kHvcNames[24] = {
            "0x00", "EXIT", "PANIC", "LOG", "SER_OUT", "SER_IN",
            "CLOCK", "DSK_SZ", "DSK_RD", "DSK_WR", "FB", "INPUT",
            "AUDIO", "NET_TX", "NET_RX", "NET_INF", "VCPU_ST", "VCPU_SP",
            "YIELD", "VCPU_WK", "0x14", "0x15", "0x16", "0x17"
        };
        pthread_mutex_lock(&vm->io_lock);
        fprintf(stderr, "[brick] HVC breakdown:");
        for (uint32_t i = 0u; i < 24u; i++) {
            uint64_t c = atomic_load_explicit(&vm->hvc_op_counts[i], memory_order_relaxed);
            if (c != 0ULL) {
                fprintf(stderr, " %s=%llu", kHvcNames[i], (unsigned long long)c);
            }
        }
        fprintf(stderr, "\n");
        pthread_mutex_unlock(&vm->io_lock);
    }

    atomic_store_explicit(&vm->vcpu_active[0], false, memory_order_release);
    hv_vcpu_destroy(vcpu);
    return exit_reason;
}

void brick_vm_stop(brick_vm_t *vm) {
    if (!vm) {
        return;
    }
    atomic_store_explicit(&vm->stop_requested, true, memory_order_release);
    for (uint32_t v = 0u; v < BRICK_MAX_VCPUS; v++) {
        brick_vm_wake_vcpu(vm, v);
    }
    if (atomic_load_explicit(&vm->running, memory_order_acquire)) {
        hv_vcpu_t list[BRICK_MAX_VCPUS];
        uint32_t cnt = 0u;
        for (uint32_t v = 0u; v < BRICK_MAX_VCPUS; v++) {
            if (atomic_load_explicit(&vm->vcpu_active[v], memory_order_acquire)) {
                list[cnt++] = vm->vcpus[v];
            }
        }
        if (cnt > 0u) {
            hv_vcpus_exit(list, cnt);
        }
    }
}

void brick_vm_destroy(brick_vm_t *vm) {
    if (!vm) {
        return;
    }
    brick_net_bind_vm(vm->net, NULL, NULL);
    brick_audio_destroy(vm->audio);
    vm->audio = NULL;
    brick_net_destroy(vm->net);
    vm->net = NULL;

    brick_mem_free_all(vm);
    if (vm->vm_created) {
        hv_vm_destroy();
        vm->vm_created = false;
    }
    brick_input_bind_shared(&vm->input, NULL, NULL);
    brick_disk_close(&vm->disks[0]);
    brick_disk_close(&vm->disks[1]);
    brick_input_destroy(&vm->input);
    for (uint32_t v = 0u; v < BRICK_MAX_VCPUS; v++) {
        pthread_cond_destroy(&vm->yield_cv[v]);
        pthread_mutex_destroy(&vm->yield_lock[v]);
    }
    pthread_mutex_destroy(&vm->io_lock);
    free(vm->last_fb);
    free(vm);
}
