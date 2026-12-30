/*
 * Brick - Guest IPA Memory Allocation, Mapping, and Initial TTBR0_EL1 Builder.
 */

#include "brick_internal.h"

#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>

static void set_err(char *err, size_t cap, const char *msg) {
    if (err && cap > 0u) {
        snprintf(err, cap, "%s", msg);
    }
}

bool brick_mem_add_region(brick_vm_t *vm, uint64_t ipa, uint64_t size,
                          void **hva_out, char *err, size_t err_cap) {
    if (!vm || vm->region_count >= BRICK_MAX_MEM_REGIONS) {
        set_err(err, err_cap, "too many memory regions");
        return false;
    }
    if ((ipa & (BRICK_ALIGN_2M - 1ULL)) != 0ULL ||
        (size & (BRICK_ALIGN_2M - 1ULL)) != 0ULL || size == 0ULL) {
        set_err(err, err_cap, "IPA region must be non-empty and 2 MiB aligned");
        return false;
    }

    size_t raw_size = (size_t)size + (size_t)BRICK_ALIGN_2M;
    void *raw = mmap(NULL, raw_size, PROT_READ | PROT_WRITE,
                     MAP_PRIVATE | MAP_ANON, -1, 0);
    if (raw == MAP_FAILED) {
        if (err && err_cap > 0u) {
            snprintf(err, err_cap, "mmap(%llu MiB) failed: %s",
                     (unsigned long long)(size >> 20), strerror(errno));
        }
        return false;
    }

    uintptr_t aligned = ((uintptr_t)raw + (uintptr_t)(BRICK_ALIGN_2M - 1ULL)) &
                        ~(uintptr_t)(BRICK_ALIGN_2M - 1ULL);
    void *hva = (void *)aligned;

    hv_return_t rc = hv_vm_map(hva, (hv_ipa_t)ipa, (size_t)size,
                               HV_MEMORY_READ | HV_MEMORY_WRITE | HV_MEMORY_EXEC);
    if (rc != HV_SUCCESS) {
        munmap(raw, raw_size);
        if (err && err_cap > 0u) {
            snprintf(err, err_cap, "hv_vm_map(ipa=0x%llx, size=0x%llx) failed: 0x%x",
                     (unsigned long long)ipa, (unsigned long long)size, (unsigned)rc);
        }
        return false;
    }

    brick_mem_region_t *r = &vm->regions[vm->region_count++];
    r->ipa       = ipa;
    r->size      = size;
    r->hva       = hva;
    r->raw_alloc = raw;
    r->raw_size  = raw_size;
    r->mapped    = true;

    if (hva_out) {
        *hva_out = hva;
    }
    return true;
}

void brick_mem_free_all(brick_vm_t *vm) {
    if (!vm) {
        return;
    }
    for (uint32_t i = 0u; i < vm->region_count; i++) {
        brick_mem_region_t *r = &vm->regions[i];
        if (r->mapped && vm->vm_created) {
            hv_vm_unmap((hv_ipa_t)r->ipa, (size_t)r->size);
            r->mapped = false;
        }
        if (r->raw_alloc) {
            munmap(r->raw_alloc, r->raw_size);
            r->raw_alloc = NULL;
            r->hva       = NULL;
        }
    }
    vm->region_count = 0u;
}

void *brick_ipa_to_hva(const brick_vm_t *vm, uint64_t ipa, uint64_t len) {
    if (!vm) {
        return NULL;
    }
    if (ipa + len < ipa) {
        return NULL; /* overflow */
    }
    for (uint32_t i = 0u; i < vm->region_count; i++) {
        const brick_mem_region_t *r = &vm->regions[i];
        if (ipa >= r->ipa && (ipa - r->ipa) <= r->size &&
            len <= (r->size - (ipa - r->ipa))) {
            return (uint8_t *)r->hva + (ipa - r->ipa);
        }
    }
    return NULL;
}

/*
 * Build 4-level 4 KiB-granule 48-bit Stage-1 TTBR0_EL1 identity page tables
 * inside [BRICK_IPA_SHARED_BASE + BRICK_SHARED_PT_OFF, +BRICK_SHARED_PT_SIZE).
 *
 * Maps every registered VM IPA region 1:1 (VA == IPA) using 2 MiB L2 blocks
 * with Normal WBWA (MAIR slot 0 = 0xFF), Inner Shareable, AF=1, EL1 RWX.
 */
typedef struct {
    uint8_t *pool_hva;
    uint64_t pool_ipa;
    uint32_t used_pages;
    uint32_t max_pages;
} pt_alloc_t;

static uint64_t *pt_alloc_page(pt_alloc_t *a, uint64_t *pa_out) {
    if (a->used_pages >= a->max_pages) {
        return NULL;
    }
    uint64_t off = (uint64_t)a->used_pages * 4096ULL;
    a->used_pages++;
    uint64_t *pg = (uint64_t *)(a->pool_hva + off);
    memset(pg, 0, 4096u);
    if (pa_out) {
        *pa_out = a->pool_ipa + off;
    }
    return pg;
}

static uint64_t *pt_pa_to_hva(const pt_alloc_t *a, uint64_t pa) {
    return (uint64_t *)(a->pool_hva + (pa - a->pool_ipa));
}

bool brick_mem_build_ttbr0(brick_vm_t *vm, uint64_t *root_pa_out,
                           char *err, size_t err_cap) {
    if (!vm || !vm->shared || !root_pa_out) {
        set_err(err, err_cap, "invalid state for TTBR0 build");
        return false;
    }

    pt_alloc_t alloc;
    alloc.pool_hva   = (uint8_t *)vm->shared + BRICK_SHARED_PT_OFF;
    alloc.pool_ipa   = BRICK_IPA_SHARED_BASE + BRICK_SHARED_PT_OFF;
    alloc.used_pages = 0u;
    alloc.max_pages  = (uint32_t)(BRICK_SHARED_PT_SIZE / 4096ULL);

    uint64_t l0_pa = 0ULL;
    uint64_t *l0 = pt_alloc_page(&alloc, &l0_pa);
    if (!l0) {
        set_err(err, err_cap, "failed to allocate L0 page table");
        return false;
    }

    /* Normal WBWA (AttrIdx=0), EL1 RW (AP=00), Inner Shareable (SH=3), AF=1, PXN=0, UXN=0, Block(0b01) */
    const uint64_t block_attrs = (1ULL << 10) | (3ULL << 8) | (0ULL << 6) | (0ULL << 2) | 0x1ULL;

    for (uint32_t r = 0u; r < vm->region_count; r++) {
        uint64_t base = vm->regions[r].ipa;
        uint64_t end  = base + vm->regions[r].size;

        for (uint64_t addr = base; addr < end; addr += BRICK_ALIGN_2M) {
            uint32_t i0 = (uint32_t)((addr >> 39) & 0x1FFu);
            uint32_t i1 = (uint32_t)((addr >> 30) & 0x1FFu);
            uint32_t i2 = (uint32_t)((addr >> 21) & 0x1FFu);

            uint64_t *l1;
            if ((l0[i0] & 3ULL) == 3ULL) {
                l1 = pt_pa_to_hva(&alloc, l0[i0] & 0x0000FFFFFFFFF000ULL);
            } else {
                uint64_t l1_pa = 0ULL;
                l1 = pt_alloc_page(&alloc, &l1_pa);
                if (!l1) {
                    set_err(err, err_cap, "TTBR0 page table pool exhausted (L1)");
                    return false;
                }
                l0[i0] = (l1_pa & 0x0000FFFFFFFFF000ULL) | 0x3ULL;
            }

            uint64_t *l2;
            if ((l1[i1] & 3ULL) == 3ULL) {
                l2 = pt_pa_to_hva(&alloc, l1[i1] & 0x0000FFFFFFFFF000ULL);
            } else {
                uint64_t l2_pa = 0ULL;
                l2 = pt_alloc_page(&alloc, &l2_pa);
                if (!l2) {
                    set_err(err, err_cap, "TTBR0 page table pool exhausted (L2)");
                    return false;
                }
                l1[i1] = (l2_pa & 0x0000FFFFFFFFF000ULL) | 0x3ULL;
            }

            l2[i2] = (addr & 0x0000FFFFFFE00000ULL) | block_attrs;
        }
    }

    *root_pa_out = l0_pa;
    return true;
}
