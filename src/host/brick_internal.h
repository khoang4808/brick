/*
 * Brick - Internal Host VMM Definitions (libbrick).
 */

#ifndef BRICK_INTERNAL_H_
#define BRICK_INTERNAL_H_

#include <brick/abi.h>
#include <brick/brick.h>

#include <Hypervisor/Hypervisor.h>
#include <pthread.h>
#include <stdatomic.h>

#define BRICK_MAX_MEM_REGIONS 8u
#define BRICK_ALIGN_2M        (2ULL << 20)

typedef struct {
    uint64_t ipa;
    uint64_t size;
    void    *hva;       /* 2 MiB-aligned host pointer mapped into VM */
    void    *raw_alloc; /* Original mmap base for munmap */
    size_t   raw_size;
    bool     mapped;
} brick_mem_region_t;

typedef struct {
    int      fd;
    uint64_t size;
    bool     writable;
} brick_disk_t;

struct brick_vm {
    brick_config_t     cfg;
    bool               vm_created;
    bool               vcpu_created;
    hv_vcpu_t          vcpu;
    hv_vcpu_exit_t    *vcpu_exit;
    _Atomic bool       stop_requested;
    _Atomic bool       running;

    /* Mapped IPA regions */
    brick_mem_region_t regions[BRICK_MAX_MEM_REGIONS];
    uint32_t           region_count;
    brick_shared_t    *shared;
    uint8_t           *guest_img_hva;
    uint64_t           ram_size;

    /* Backing block devices (0 = CD-ROM ISO, 1 = HDD) */
    brick_disk_t       disks[2];

    /* Latest framebuffer copy for Phase 1 PPM snapshot */
    uint32_t          *last_fb;
    size_t             last_fb_cap;
    uint32_t           last_fb_w;
    uint32_t           last_fb_h;
    char               fb_ppm_path[1024];

    /* Runtime stats */
    bool               tso_active;
    uint64_t           hvc_count;
    uint64_t           boot_mach_time;
    uint64_t           guest_panic_code;
};

/* mem.c */
bool  brick_mem_add_region(brick_vm_t *vm, uint64_t ipa, uint64_t size,
                           void **hva_out, char *err, size_t err_cap);
void  brick_mem_free_all(brick_vm_t *vm);
void *brick_ipa_to_hva(const brick_vm_t *vm, uint64_t ipa, uint64_t len);
bool  brick_mem_build_ttbr0(brick_vm_t *vm, uint64_t *root_pa_out,
                            char *err, size_t err_cap);

/* disk.c */
bool     brick_disk_open(brick_disk_t *d, const char *path, bool writable,
                         char *err, size_t err_cap);
void     brick_disk_close(brick_disk_t *d);
uint64_t brick_disk_size(const brick_disk_t *d);
bool     brick_disk_read(const brick_disk_t *d, uint64_t off, uint32_t len, void *dst);
bool     brick_disk_write(const brick_disk_t *d, uint64_t off, uint32_t len, const void *src);

/* fb_ppm.c */
void brick_fb_capture(brick_vm_t *vm, const uint32_t *pixels,
                      uint32_t w, uint32_t h, uint32_t pitch_pixels);
bool brick_fb_write_ppm(const brick_vm_t *vm, const char *path);

#endif /* BRICK_INTERNAL_H_ */
