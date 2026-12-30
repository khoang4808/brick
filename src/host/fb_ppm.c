/*
 * Brick - Framebuffer Snapshot & PPM Export (Phase 1 Headless Verification).
 */

#include "brick_internal.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

void brick_fb_capture(brick_vm_t *vm, const uint32_t *pixels,
                      uint32_t w, uint32_t h, uint32_t pitch_pixels) {
    if (!vm || !pixels || w == 0u || h == 0u || w > 4096u || h > 4096u) {
        return;
    }
    size_t count = (size_t)w * (size_t)h;
    if (count > vm->last_fb_cap) {
        uint32_t *nb = (uint32_t *)realloc(vm->last_fb, count * sizeof(uint32_t));
        if (!nb) {
            return;
        }
        vm->last_fb     = nb;
        vm->last_fb_cap = count;
    }
    for (uint32_t y = 0u; y < h; y++) {
        memcpy(vm->last_fb + (size_t)y * w,
               pixels + (size_t)y * pitch_pixels,
               (size_t)w * sizeof(uint32_t));
    }
    vm->last_fb_w = w;
    vm->last_fb_h = h;
}

bool brick_fb_write_ppm(const brick_vm_t *vm, const char *path) {
    if (!vm || !vm->last_fb || vm->last_fb_w == 0u || vm->last_fb_h == 0u ||
        !path || path[0] == '\0') {
        return false;
    }

    FILE *f = fopen(path, "wb");
    if (!f) {
        return false;
    }
    fprintf(f, "P6\n%u %u\n255\n", vm->last_fb_w, vm->last_fb_h);

    size_t row_bytes = (size_t)vm->last_fb_w * 3u;
    uint8_t *row = (uint8_t *)malloc(row_bytes);
    if (!row) {
        fclose(f);
        return false;
    }

    for (uint32_t y = 0u; y < vm->last_fb_h; y++) {
        const uint32_t *src = vm->last_fb + (size_t)y * vm->last_fb_w;
        for (uint32_t x = 0u; x < vm->last_fb_w; x++) {
            uint32_t px = src[x]; /* XRGB8888 */
            row[x * 3u + 0u] = (uint8_t)((px >> 16) & 0xFFu);
            row[x * 3u + 1u] = (uint8_t)((px >> 8) & 0xFFu);
            row[x * 3u + 2u] = (uint8_t)(px & 0xFFu);
        }
        fwrite(row, 1u, row_bytes, f);
    }

    free(row);
    fclose(f);
    return true;
}
