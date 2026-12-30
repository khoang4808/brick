/*
 * Brick - Command-Line Runner for x86/x86_64 Guests on Apple Silicon.
 */

#include <brick/brick.h>

#include <libgen.h>
#include <mach-o/dyld.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static brick_vm_t *g_active_vm = NULL;

static void on_sigint(int sig) {
    (void)sig;
    if (g_active_vm) {
        brick_vm_stop(g_active_vm);
    }
}

static void print_usage(const char *prog) {
    fprintf(stderr,
            "Usage: %s --iso <boot.iso> [options]\n"
            "\n"
            "Options:\n"
            "  --iso <path>          Boot CD-ROM ISO image (El Torito BIOS or UEFI x64/IA32)\n"
            "  --hdd <path>          Optional raw SATA/IDE hard disk image (read/write)\n"
            "  --guest-bin <path>    Path to brick-guest.bin EL1 payload (default: next to binary)\n"
            "  --ram <MiB>           Guest RAM in MiB (default: 4096)\n"
            "  --boot <mode>         auto | bios | uefi | uefi32 (default: auto)\n"
            "  --fb-ppm <path>       Write last framebuffer snapshot as PPM on exit\n"
            "  --max-steps <N>       Stop after N guest x86 instructions (0 = unlimited)\n"
            "  --no-tso              Disable Apple Silicon hardware TSO (ACTLR_EL1.EnTSO)\n"
            "  --no-jit              Disable AArch64 dynamic binary translator\n"
            "  --no-hwmmu            Disable EL1 4 KiB hardware shadow MMU (use SoftTLB)\n"
            "  --ipa-4k              Request macOS 26+ HV_IPA_GRANULE_4KB\n"
            "  -v, --verbose         Print AuroraCsm diagnostic logs to stderr\n"
            "  -h, --help            Show this help\n",
            prog);
}

static bool resolve_default_guest_bin(char *out, size_t cap) {
    char exe_buf[1024];
    uint32_t sz = (uint32_t)sizeof(exe_buf);
    if (_NSGetExecutablePath(exe_buf, &sz) != 0) {
        return false;
    }
    char *dir = dirname(exe_buf);
    int n = snprintf(out, cap, "%s/brick-guest.bin", dir);
    return (n > 0 && (size_t)n < cap);
}

int main(int argc, char **argv) {
    brick_config_t cfg;
    brick_config_init(&cfg);

    char default_guest_bin[1024] = {0};

    for (int i = 1; i < argc; i++) {
        const char *a = argv[i];
        if (strcmp(a, "-h") == 0 || strcmp(a, "--help") == 0) {
            print_usage(argv[0]);
            return 0;
        } else if (strcmp(a, "--iso") == 0 && i + 1 < argc) {
            cfg.cdrom_path = argv[++i];
        } else if (strcmp(a, "--hdd") == 0 && i + 1 < argc) {
            cfg.hdd_path = argv[++i];
        } else if (strcmp(a, "--guest-bin") == 0 && i + 1 < argc) {
            cfg.guest_bin_path = argv[++i];
        } else if (strcmp(a, "--ram") == 0 && i + 1 < argc) {
            cfg.ram_mb = strtoull(argv[++i], NULL, 0);
        } else if (strcmp(a, "--max-steps") == 0 && i + 1 < argc) {
            cfg.max_steps = strtoull(argv[++i], NULL, 0);
        } else if (strcmp(a, "--fb-ppm") == 0 && i + 1 < argc) {
            cfg.fb_ppm_path = argv[++i];
        } else if (strcmp(a, "--boot") == 0 && i + 1 < argc) {
            const char *m = argv[++i];
            if (strcmp(m, "auto") == 0)        cfg.boot_mode = BRICK_VM_BOOT_AUTO;
            else if (strcmp(m, "bios") == 0)   cfg.boot_mode = BRICK_VM_BOOT_LEGACY_BIOS;
            else if (strcmp(m, "uefi") == 0)   cfg.boot_mode = BRICK_VM_BOOT_UEFI_X64;
            else if (strcmp(m, "uefi32") == 0) cfg.boot_mode = BRICK_VM_BOOT_UEFI_IA32;
            else {
                fprintf(stderr, "Unknown boot mode: %s\n", m);
                return 2;
            }
        } else if (strcmp(a, "--no-tso") == 0) {
            cfg.enable_tso = false;
        } else if (strcmp(a, "--no-jit") == 0) {
            cfg.enable_jit = false;
        } else if (strcmp(a, "--no-hwmmu") == 0) {
            cfg.enable_hwmmu = false;
        } else if (strcmp(a, "--ipa-4k") == 0) {
            cfg.use_4kb_ipa = true;
        } else if (strcmp(a, "-v") == 0 || strcmp(a, "--verbose") == 0) {
            cfg.verbose_log = true;
        } else {
            fprintf(stderr, "Unknown argument: %s\n", a);
            print_usage(argv[0]);
            return 2;
        }
    }

    if (!cfg.cdrom_path && !cfg.hdd_path) {
        fprintf(stderr, "Error: specify at least --iso or --hdd.\n\n");
        print_usage(argv[0]);
        return 2;
    }

    if (!cfg.guest_bin_path) {
        if (!resolve_default_guest_bin(default_guest_bin, sizeof(default_guest_bin))) {
            snprintf(default_guest_bin, sizeof(default_guest_bin), "build/brick-guest.bin");
        }
        cfg.guest_bin_path = default_guest_bin;
    }

    char err[512] = {0};
    brick_vm_t *vm = brick_vm_create(&cfg, err, sizeof(err));
    if (!vm) {
        fprintf(stderr, "[brick] create failed: %s\n", err);
        return 1;
    }

    g_active_vm = vm;
    signal(SIGINT, on_sigint);
    signal(SIGTERM, on_sigint);

    brick_stats_t st;
    brick_exit_reason_t reason = brick_vm_run(vm, &st);

    g_active_vm = NULL;
    brick_vm_destroy(vm);

    double mips = (st.elapsed_sec > 0.0) ? ((double)st.total_insns / st.elapsed_sec / 1e6) : 0.0;
    fprintf(stderr,
            "\n[brick] EXIT=%s TSO=%u HWMMU=%u insns=%llu (%.2f MIPS in %.3fs) RIP=0x%llx\n"
            "[brick] HWMMU fills4K=%llu fills2M=%llu bails=%llu cr3=%llu/%llu fb=%llu hvc=%llu\n",
            brick_exit_reason_str(reason),
            st.tso_active ? 1u : 0u,
            st.hwmmu_active ? 1u : 0u,
            (unsigned long long)st.total_insns,
            mips, st.elapsed_sec,
            (unsigned long long)st.last_rip,
            (unsigned long long)st.hwmmu_fills_4k,
            (unsigned long long)st.hwmmu_fills_2m,
            (unsigned long long)st.hwmmu_bails,
            (unsigned long long)(st.hwmmu_cr3_switches & 0xFFFFFFFFULL),
            (unsigned long long)(st.hwmmu_cr3_switches >> 32),
            (unsigned long long)st.fb_present_count,
            (unsigned long long)st.hvc_count);

    return (reason == BRICK_VM_EXIT_SHUTDOWN || reason == BRICK_VM_EXIT_USER_ESC) ? 0 : 1;
}
