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

#define BRICK_MAX_MEM_REGIONS   8u
#define BRICK_ALIGN_2M          (2ULL << 20)
#define BRICK_INPUT_RING_CAP    256u
#define BRICK_SERIAL_RING_CAP   256u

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

typedef struct {
    pthread_mutex_t     lock;
    brick_input_event_t ring[BRICK_INPUT_RING_CAP];
    uint32_t            head;
    uint32_t            tail;
    uint32_t            count;

    uint8_t             serial_ring[BRICK_SERIAL_RING_CAP];
    uint32_t            serial_head;
    uint32_t            serial_tail;
    uint32_t            serial_count;

    /* Optional pointers into guest-visible brick_shared_t for zero-HVC empty checks */
    uint32_t           *shared_input_pending;
    uint32_t           *shared_serial_pending;
} brick_input_t;

typedef struct brick_audio brick_audio_t;
typedef struct brick_net   brick_net_t;

struct brick_vm {
    brick_config_t     cfg;
    bool               vm_created;
    hv_vcpu_t          vcpus[BRICK_MAX_VCPUS];
    _Atomic bool       vcpu_active[BRICK_MAX_VCPUS];
    pthread_t          ap_threads[BRICK_MAX_VCPUS];
    bool               ap_spawned[BRICK_MAX_VCPUS];
    pthread_mutex_t    io_lock;
    pthread_mutex_t    yield_lock[BRICK_MAX_VCPUS];
    pthread_cond_t     yield_cv[BRICK_MAX_VCPUS];
    bool               yield_wake_pending[BRICK_MAX_VCPUS];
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

    /* Input, Audio, and Networking backends */
    brick_input_t      input;
    brick_audio_t     *audio;
    brick_net_t       *net;

    /* Latest framebuffer copy for PPM snapshot */
    uint32_t          *last_fb;
    size_t             last_fb_cap;
    uint32_t           last_fb_w;
    uint32_t           last_fb_h;
    char               fb_ppm_path[1024];

    /* Runtime stats */
    bool               tso_active;
    _Atomic uint64_t   hvc_count;
    _Atomic uint64_t   hvc_op_counts[24];
    double             run_start_sec;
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

/* input.c */
void     brick_input_init(brick_input_t *in);
void     brick_input_destroy(brick_input_t *in);
void     brick_input_bind_shared(brick_input_t *in, uint32_t *input_pending, uint32_t *serial_pending);
void     brick_input_push(brick_input_t *in, const brick_input_event_t *ev);
uint32_t brick_input_pop(brick_input_t *in, brick_input_event_t *out, uint32_t max_events);
void     brick_input_push_serial(brick_input_t *in, uint8_t byte);
bool     brick_input_pop_serial(brick_input_t *in, uint8_t *out_byte);

/* vm_hv.c */
void     brick_vm_wake_vcpu(brick_vm_t *vm, uint32_t vcpu_id);
void     brick_vm_wake_yield(brick_vm_t *vm);

/* audio_ca.c */
brick_audio_t *brick_audio_create(void);
void           brick_audio_destroy(brick_audio_t *a);
void           brick_audio_write_pcm(brick_audio_t *a, const int16_t *samples,
                                     uint32_t frame_count, uint32_t sample_rate_hz,
                                     uint32_t channels);

/* net_vmnet.c */
brick_net_t *brick_net_create(brick_net_mode_t mode, bool verbose);
void         brick_net_bind_vm(brick_net_t *n, brick_vm_t *vm, uint32_t *rx_pending);
void         brick_net_destroy(brick_net_t *n);
bool         brick_net_link_up(const brick_net_t *n);
void         brick_net_get_mac(const brick_net_t *n, uint8_t mac[6]);
bool         brick_net_tx(brick_net_t *n, const uint8_t *frame, uint32_t len);
uint32_t     brick_net_rx(brick_net_t *n, uint8_t *out_frame, uint32_t max_len);

#endif /* BRICK_INTERNAL_H_ */
