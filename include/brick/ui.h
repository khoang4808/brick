/*
 * Brick - Native macOS Metal + AppKit Display & Input Window.
 *
 * Kept separate from libbrick core so CLI uses this lightweight C/Obj-C window
 * while a future SwiftUI app can bind directly to include/brick/brick.h.
 */

#ifndef BRICK_UI_H_
#define BRICK_UI_H_

#include <brick/brick.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    const char *title;          /* Window title prefix (default: "Brick") */
    uint32_t    init_width;     /* Initial window width in points (default: 1280) */
    uint32_t    init_height;    /* Initial window height in points (default: 720) */
    bool        nearest_filter; /* true = crisp pixels, false = bilinear aspect-fit */
} brick_ui_config_t;

void brick_ui_config_init(brick_ui_config_t *cfg);

/*
 * Run the macOS AppKit/Metal event loop on the calling (main) thread while
 * executing `vm` on a dedicated background Hypervisor.framework worker thread.
 * Returns when the guest exits or the user closes the window / presses Cmd+Q.
 */
brick_exit_reason_t brick_ui_run(brick_vm_t *vm, const brick_ui_config_t *ui_cfg,
                                 brick_stats_t *stats_out);

#ifdef __cplusplus
}
#endif

#endif /* BRICK_UI_H_ */
