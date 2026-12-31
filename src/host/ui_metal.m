/*
 * Brick - Native macOS AppKit + Metal Display Window & HID Input Frontend.
 *
 * Renders guest XRGB8888 frames directly onto a BGRA8Unorm Metal texture with
 * aspect-fit scaling and zero CPU pixel swizzling, captures keyboard/mouse
 * into libbrick's PS/2 + xHCI HID queue, and shows live MIPS / TSO / HWMMU
 * telemetry in the window titlebar.
 */

#import <AppKit/AppKit.h>
#import <Carbon/Carbon.h>
#import <Metal/Metal.h>
#import <QuartzCore/CAMetalLayer.h>

#include <brick/ui.h>

#include <math.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static NSString *const kBrickMetalShaderSrc =
    @"#include <metal_stdlib>\n"
     "using namespace metal;\n"
     "struct VOut {\n"
     "    float4 pos [[position]];\n"
     "    float2 uv;\n"
     "};\n"
     "struct Uniforms {\n"
     "    float2 scale;\n"
     "};\n"
     "vertex VOut brick_vs(uint vid [[vertex_id]], constant Uniforms &u [[buffer(0)]]) {\n"
     "    const float2 pos[4] = { float2(-1.0, -1.0), float2(1.0, -1.0),\n"
     "                            float2(-1.0,  1.0), float2(1.0,  1.0) };\n"
     "    const float2 uv[4]  = { float2(0.0, 1.0), float2(1.0, 1.0),\n"
     "                            float2(0.0, 0.0), float2(1.0, 0.0) };\n"
     "    VOut out;\n"
     "    out.pos = float4(pos[vid] * u.scale, 0.0, 1.0);\n"
     "    out.uv  = uv[vid];\n"
     "    return out;\n"
     "}\n"
     "fragment float4 brick_fs(VOut in [[stage_in]],\n"
     "                         texture2d<float> tex [[texture(0)]],\n"
     "                         sampler samp [[sampler(0)]]) {\n"
     "    float4 c = tex.sample(samp, in.uv);\n"
     "    return float4(c.rgb, 1.0);\n"
     "}\n";

/* Complete macOS CGKeyCode -> PS/2 Set-1 scancode map (0x100 = E0 extended) */
static uint16_t mac_keycode_to_ps2(uint16_t kc) {
    switch (kc) {
        case kVK_Escape:              return 0x01;
        case kVK_ANSI_1:              return 0x02;
        case kVK_ANSI_2:              return 0x03;
        case kVK_ANSI_3:              return 0x04;
        case kVK_ANSI_4:              return 0x05;
        case kVK_ANSI_5:              return 0x06;
        case kVK_ANSI_6:              return 0x07;
        case kVK_ANSI_7:              return 0x08;
        case kVK_ANSI_8:              return 0x09;
        case kVK_ANSI_9:              return 0x0A;
        case kVK_ANSI_0:              return 0x0B;
        case kVK_ANSI_Minus:          return 0x0C;
        case kVK_ANSI_Equal:          return 0x0D;
        case kVK_Delete:              return 0x0E; /* Backspace */
        case kVK_Tab:                 return 0x0F;
        case kVK_ANSI_Q:              return 0x10;
        case kVK_ANSI_W:              return 0x11;
        case kVK_ANSI_E:              return 0x12;
        case kVK_ANSI_R:              return 0x13;
        case kVK_ANSI_T:              return 0x14;
        case kVK_ANSI_Y:              return 0x15;
        case kVK_ANSI_U:              return 0x16;
        case kVK_ANSI_I:              return 0x17;
        case kVK_ANSI_O:              return 0x18;
        case kVK_ANSI_P:              return 0x19;
        case kVK_ANSI_LeftBracket:    return 0x1A;
        case kVK_ANSI_RightBracket:   return 0x1B;
        case kVK_Return:              return 0x1C;
        case kVK_Control:             return 0x1D;
        case kVK_ANSI_A:              return 0x1E;
        case kVK_ANSI_S:              return 0x1F;
        case kVK_ANSI_D:              return 0x20;
        case kVK_ANSI_F:              return 0x21;
        case kVK_ANSI_G:              return 0x22;
        case kVK_ANSI_H:              return 0x23;
        case kVK_ANSI_J:              return 0x24;
        case kVK_ANSI_K:              return 0x25;
        case kVK_ANSI_L:              return 0x26;
        case kVK_ANSI_Semicolon:      return 0x27;
        case kVK_ANSI_Quote:          return 0x28;
        case kVK_ANSI_Grave:          return 0x29;
        case kVK_Shift:               return 0x2A;
        case kVK_ANSI_Backslash:      return 0x2B;
        case kVK_ANSI_Z:              return 0x2C;
        case kVK_ANSI_X:              return 0x2D;
        case kVK_ANSI_C:              return 0x2E;
        case kVK_ANSI_V:              return 0x2F;
        case kVK_ANSI_B:              return 0x30;
        case kVK_ANSI_N:              return 0x31;
        case kVK_ANSI_M:              return 0x32;
        case kVK_ANSI_Comma:          return 0x33;
        case kVK_ANSI_Period:         return 0x34;
        case kVK_ANSI_Slash:          return 0x35;
        case kVK_RightShift:          return 0x36;
        case kVK_ANSI_KeypadMultiply: return 0x37;
        case kVK_Option:              return 0x38;
        case kVK_Space:               return 0x39;
        case kVK_CapsLock:            return 0x3A;
        case kVK_F1:                  return 0x3B;
        case kVK_F2:                  return 0x3C;
        case kVK_F3:                  return 0x3D;
        case kVK_F4:                  return 0x3E;
        case kVK_F5:                  return 0x3F;
        case kVK_F6:                  return 0x40;
        case kVK_F7:                  return 0x41;
        case kVK_F8:                  return 0x42;
        case kVK_F9:                  return 0x43;
        case kVK_F10:                 return 0x44;
        case kVK_ANSI_KeypadClear:    return 0x45; /* NumLock */
        case kVK_ANSI_Keypad7:        return 0x47;
        case kVK_ANSI_Keypad8:        return 0x48;
        case kVK_ANSI_Keypad9:        return 0x49;
        case kVK_ANSI_KeypadMinus:    return 0x4A;
        case kVK_ANSI_Keypad4:        return 0x4B;
        case kVK_ANSI_Keypad5:        return 0x4C;
        case kVK_ANSI_Keypad6:        return 0x4D;
        case kVK_ANSI_KeypadPlus:     return 0x4E;
        case kVK_ANSI_Keypad1:        return 0x4F;
        case kVK_ANSI_Keypad2:        return 0x50;
        case kVK_ANSI_Keypad3:        return 0x51;
        case kVK_ANSI_Keypad0:        return 0x52;
        case kVK_ANSI_KeypadDecimal:  return 0x53;
        case kVK_F11:                 return 0x57;
        case kVK_F12:                 return 0x58;
        /* Extended E0 scancodes */
        case kVK_ANSI_KeypadEnter:    return 0x11C;
        case kVK_RightControl:        return 0x11D;
        case kVK_ANSI_KeypadDivide:   return 0x135;
        case kVK_RightOption:         return 0x138;
        case kVK_Home:                return 0x147;
        case kVK_UpArrow:             return 0x148;
        case kVK_PageUp:              return 0x149;
        case kVK_LeftArrow:           return 0x14B;
        case kVK_RightArrow:          return 0x14D;
        case kVK_End:                 return 0x14F;
        case kVK_DownArrow:           return 0x150;
        case kVK_PageDown:            return 0x151;
        case kVK_Help:                return 0x152; /* Insert */
        case kVK_ForwardDelete:       return 0x153;
        case kVK_Command:             return 0x15B; /* Left Windows */
        case kVK_RightCommand:        return 0x15C; /* Right Windows */
        default:                      return 0x00;
    }
}

static uint8_t event_ascii(NSEvent *ev) {
    NSString *chars = [ev characters];
    if (!chars || [chars length] == 0) {
        return 0u;
    }
    unichar ch = [chars characterAtIndex:0];
    if (ch == '\r' || ch == '\n') return '\r';
    if (ch == 0x7F) return '\b';
    if (ch < 0x80) return (uint8_t)ch;
    return 0u;
}

#define BRICK_TEX_RING 3u

typedef struct {
    brick_vm_t          *vm;
    brick_ui_config_t    ui_cfg;
    brick_stats_t        final_stats;
    brick_exit_reason_t  exit_reason;
    _Atomic bool         vm_finished;

    /* VM-thread-private shadow copy for zero-lock identical-frame skip */
    uint32_t            *shadow_pixels;
    size_t               shadow_cap;
    uint32_t             shadow_w;
    uint32_t             shadow_h;

    /* Shared staging buffer between VM thread and Metal main thread */
    pthread_mutex_t      fb_lock;
    uint32_t            *fb_pixels;
    size_t               fb_cap;
    uint32_t             fb_w;
    uint32_t             fb_h;
    bool                 fb_dirty;
} brick_ui_state_t;

static void ui_on_present_fb(void *user_data, const uint32_t *pixels,
                             uint32_t width, uint32_t height, uint32_t pitch_pixels) {
    brick_ui_state_t *st = (brick_ui_state_t *)user_data;
    if (!st || !pixels || width == 0u || height == 0u || width > 4096u || height > 4096u) {
        return;
    }

    size_t count     = (size_t)width * (size_t)height;
    size_t row_bytes = (size_t)width * sizeof(uint32_t);

    if (count > st->shadow_cap) {
        uint32_t *ns = (uint32_t *)realloc(st->shadow_pixels, count * sizeof(uint32_t));
        if (!ns) {
            return;
        }
        st->shadow_pixels = ns;
        st->shadow_cap    = count;
        st->shadow_w      = 0u;
        st->shadow_h      = 0u;
    }

    bool size_changed = (width != st->shadow_w || height != st->shadow_h);
    uint32_t min_y = height;
    uint32_t max_y = 0u;

    if (size_changed) {
        for (uint32_t y = 0u; y < height; y++) {
            memcpy(st->shadow_pixels + (size_t)y * width,
                   pixels + (size_t)y * pitch_pixels,
                   row_bytes);
        }
        st->shadow_w = width;
        st->shadow_h = height;
        min_y = 0u;
        max_y = height - 1u;
    } else {
        for (uint32_t y = 0u; y < height; y++) {
            const uint32_t *src_row = pixels + (size_t)y * pitch_pixels;
            uint32_t *shd_row       = st->shadow_pixels + (size_t)y * width;
            if (memcmp(shd_row, src_row, row_bytes) != 0) {
                memcpy(shd_row, src_row, row_bytes);
                if (y < min_y) {
                    min_y = y;
                }
                max_y = y;
            }
        }
        if (min_y > max_y) {
            /* Frame is bit-identical to previous present: skip lock, upload, and GPU draw */
            return;
        }
    }

    pthread_mutex_lock(&st->fb_lock);
    if (count > st->fb_cap) {
        uint32_t *nb = (uint32_t *)realloc(st->fb_pixels, count * sizeof(uint32_t));
        if (!nb) {
            pthread_mutex_unlock(&st->fb_lock);
            return;
        }
        st->fb_pixels = nb;
        st->fb_cap    = count;
        st->fb_w      = 0u;
        st->fb_h      = 0u;
    }
    if (st->fb_w != width || st->fb_h != height) {
        memcpy(st->fb_pixels, st->shadow_pixels, count * sizeof(uint32_t));
        st->fb_w = width;
        st->fb_h = height;
    } else {
        size_t span_rows = (size_t)(max_y - min_y + 1u);
        memcpy(st->fb_pixels + (size_t)min_y * width,
               st->shadow_pixels + (size_t)min_y * width,
               span_rows * row_bytes);
    }
    st->fb_dirty = true;
    pthread_mutex_unlock(&st->fb_lock);
}

static void *ui_vm_thread_main(void *arg) {
    brick_ui_state_t *st = (brick_ui_state_t *)arg;
    st->exit_reason = brick_vm_run(st->vm, &st->final_stats);
    atomic_store_explicit(&st->vm_finished, true, memory_order_release);

    dispatch_async(dispatch_get_main_queue(), ^{
        [NSApp stop:nil];
        NSEvent *wake = [NSEvent otherEventWithType:NSEventTypeApplicationDefined
                                           location:NSZeroPoint
                                      modifierFlags:0
                                          timestamp:0
                                       windowNumber:0
                                            context:nil
                                            subtype:0
                                              data1:0
                                              data2:0];
        [NSApp postEvent:wake atStart:YES];
    });
    return NULL;
}

@interface BrickMetalView : NSView {
    brick_ui_state_t *_state;
    id<MTLDevice> _device;
    id<MTLCommandQueue> _queue;
    id<MTLRenderPipelineState> _pipeline;
    id<MTLSamplerState> _samplerLinear;
    id<MTLSamplerState> _samplerNearest;

    /* Triple-buffered linear shared textures prevent GPU/CPU races and AGX compression stalls */
    id<MTLBuffer> _texBuffers[BRICK_TEX_RING];
    id<MTLTexture> _textures[BRICK_TEX_RING];
    NSUInteger _texRowBytes[BRICK_TEX_RING];
    uint32_t _texW;
    uint32_t _texH;
    uint32_t _writeSlot;
    int32_t _lastValidSlot;
    dispatch_semaphore_t _inFlightSem;

    CAMetalLayer *_metalLayer;

    BOOL _captured;
    BOOL _nearestFilter;
    uint8_t _mouseButtons;
    NSEventModifierFlags _prevModFlags;
    uint64_t _heldKeyBits[8];
}
- (instancetype)initWithFrame:(NSRect)frame state:(brick_ui_state_t *)state;
- (void)renderIfNeeded:(BOOL)force;
- (void)setCaptured:(BOOL)capture;
- (BOOL)isCaptured;
- (void)toggleFilter;
@end

@implementation BrickMetalView

- (BOOL)isOpaque {
    return YES;
}

- (CALayer *)makeBackingLayer {
    CAMetalLayer *layer = [CAMetalLayer layer];
    layer.pixelFormat          = MTLPixelFormatBGRA8Unorm;
    layer.framebufferOnly      = YES;
    layer.opaque               = YES;
    layer.displaySyncEnabled   = YES;
    layer.maximumDrawableCount = BRICK_TEX_RING;
    return layer;
}

- (instancetype)initWithFrame:(NSRect)frame state:(brick_ui_state_t *)state {
    self = [super initWithFrame:frame];
    if (!self) {
        return nil;
    }
    _state         = state;
    _nearestFilter = state->ui_cfg.nearest_filter ? YES : NO;
    _captured      = NO;
    _mouseButtons  = 0u;
    _prevModFlags  = 0;
    memset(_heldKeyBits, 0, sizeof(_heldKeyBits));
    _texW          = 0u;
    _texH          = 0u;
    _writeSlot     = 0u;
    _lastValidSlot = -1;
    _inFlightSem   = dispatch_semaphore_create((long)BRICK_TEX_RING);

    self.layerContentsRedrawPolicy = NSViewLayerContentsRedrawDuringViewResize;
    [self setWantsLayer:YES];
    _metalLayer = (CAMetalLayer *)[self layer];
    _device = MTLCreateSystemDefaultDevice();
    _metalLayer.device               = _device;
    _metalLayer.pixelFormat          = MTLPixelFormatBGRA8Unorm;
    _metalLayer.opaque               = YES;
    _metalLayer.displaySyncEnabled   = YES;
    _metalLayer.maximumDrawableCount = BRICK_TEX_RING;
    [self updateDrawableSize];

    _queue = [_device newCommandQueue];

    NSError *err = nil;
    id<MTLLibrary> lib = [_device newLibraryWithSource:kBrickMetalShaderSrc options:nil error:&err];
    if (!lib) {
        fprintf(stderr, "[brick-ui] Metal shader compile failed: %s\n",
                err ? [[err localizedDescription] UTF8String] : "unknown");
        return self;
    }

    id<MTLFunction> vs = [lib newFunctionWithName:@"brick_vs"];
    id<MTLFunction> fs = [lib newFunctionWithName:@"brick_fs"];
    MTLRenderPipelineDescriptor *pdesc = [[MTLRenderPipelineDescriptor alloc] init];
    pdesc.vertexFunction   = vs;
    pdesc.fragmentFunction = fs;
    pdesc.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
    _pipeline = [_device newRenderPipelineStateWithDescriptor:pdesc error:&err];
    [pdesc release];
    [vs release];
    [fs release];
    [lib release];

    MTLSamplerDescriptor *sd = [[MTLSamplerDescriptor alloc] init];
    sd.minFilter = MTLSamplerMinMagFilterLinear;
    sd.magFilter = MTLSamplerMinMagFilterLinear;
    _samplerLinear = [_device newSamplerStateWithDescriptor:sd];
    sd.minFilter = MTLSamplerMinMagFilterNearest;
    sd.magFilter = MTLSamplerMinMagFilterNearest;
    _samplerNearest = [_device newSamplerStateWithDescriptor:sd];
    [sd release];

    return self;
}

- (void)releaseTextureRing {
    for (uint32_t i = 0u; i < BRICK_TEX_RING; i++) {
        [_textures[i] release];
        _textures[i] = nil;
        [_texBuffers[i] release];
        _texBuffers[i] = nil;
        _texRowBytes[i] = 0u;
    }
    _texW          = 0u;
    _texH          = 0u;
    _writeSlot     = 0u;
    _lastValidSlot = -1;
}

- (BOOL)ensureTexturesWidth:(uint32_t)w height:(uint32_t)h {
    if (_texW == w && _texH == h && _textures[0] != nil) {
        return YES;
    }
    [self releaseTextureRing];

    NSUInteger align = [_device minimumLinearTextureAlignmentForPixelFormat:MTLPixelFormatBGRA8Unorm];
    if (align < 16u) {
        align = 16u;
    }
    NSUInteger minRow     = (NSUInteger)w * 4u;
    NSUInteger rowBytes   = (minRow + align - 1u) & ~(align - 1u);
    NSUInteger totalBytes = rowBytes * (NSUInteger)h;

    MTLTextureDescriptor *td =
        [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                           width:w
                                                          height:h
                                                       mipmapped:NO];
    td.storageMode = MTLStorageModeShared;
    td.usage       = MTLTextureUsageShaderRead;

    for (uint32_t i = 0u; i < BRICK_TEX_RING; i++) {
        id<MTLBuffer> buf  = [_device newBufferWithLength:totalBytes
                                                  options:MTLResourceStorageModeShared];
        id<MTLTexture> tex = buf
            ? [buf newTextureWithDescriptor:td offset:0 bytesPerRow:rowBytes]
            : nil;
        NSUInteger stride = rowBytes;
        if (!tex) {
            [buf release];
            buf    = nil;
            stride = minRow;
            tex    = [_device newTextureWithDescriptor:td];
        }
        if (!tex) {
            [self releaseTextureRing];
            return NO;
        }
        _texBuffers[i]  = buf;
        _textures[i]    = tex;
        _texRowBytes[i] = stride;
    }

    _texW          = w;
    _texH          = h;
    _writeSlot     = 0u;
    _lastValidSlot = -1;
    if (self.window && w >= 320u && h >= 200u) {
        [self.window setContentAspectRatio:NSMakeSize((CGFloat)w, (CGFloat)h)];
    }
    return YES;
}

- (void)dealloc {
    [self setCaptured:NO];
    [self releaseTextureRing];
    if (_inFlightSem) {
        dispatch_release(_inFlightSem);
        _inFlightSem = NULL;
    }
    [_samplerLinear release];
    [_samplerNearest release];
    [_pipeline release];
    [_queue release];
    [_device release];
    [super dealloc];
}

- (BOOL)acceptsFirstResponder {
    return YES;
}

- (BOOL)performKeyEquivalent:(NSEvent *)event {
    /* When mouse/keyboard is captured, forward Cmd+<key> to guest as Win+<key> */
    if (_captured) {
        [self keyDown:event];
        return YES;
    }
    return [super performKeyEquivalent:event];
}

- (BOOL)isCaptured {
    return _captured;
}

- (void)toggleFilter {
    _nearestFilter = !_nearestFilter;
    [self renderIfNeeded:YES];
}

- (void)setCaptured:(BOOL)capture {
    if (_captured == capture) {
        return;
    }
    _captured = capture;
    if (_captured) {
        _prevModFlags = [NSEvent modifierFlags];
        CGAssociateMouseAndMouseCursorPosition(false);
        [NSCursor hide];
    } else {
        CGAssociateMouseAndMouseCursorPosition(true);
        [NSCursor unhide];
        if (_mouseButtons != 0u) {
            _mouseButtons = 0u;
            brick_vm_push_mouse(_state->vm, 0, 0, 0u, 0);
        }
        /* Release any keys currently held in the guest so nothing sticks on uncapture */
        for (uint32_t w = 0u; w < 8u; w++) {
            uint64_t bits = _heldKeyBits[w];
            while (bits != 0ULL) {
                uint32_t b = (uint32_t)__builtin_ctzll(bits);
                bits &= bits - 1ULL;
                uint16_t sc = (uint16_t)((w << 6) | b);
                brick_vm_push_key(_state->vm, sc, 0u, false);
            }
            _heldKeyBits[w] = 0ULL;
        }
        /* Also ensure modifier keys are released so Ctrl+Option chord never sticks */
        static const uint16_t mod_scs[] = { 0x1D, 0x11D, 0x38, 0x138, 0x2A, 0x36, 0x15B, 0x15C };
        for (size_t i = 0; i < sizeof(mod_scs) / sizeof(mod_scs[0]); i++) {
            brick_vm_push_key(_state->vm, mod_scs[i], 0u, false);
        }
    }
}

- (void)viewDidMoveToWindow {
    [super viewDidMoveToWindow];
    if ([self updateDrawableSize]) {
        [self renderIfNeeded:YES];
    }
}

- (void)viewDidChangeBackingProperties {
    [super viewDidChangeBackingProperties];
    if ([self updateDrawableSize]) {
        [self renderIfNeeded:YES];
    }
}

- (void)setFrameSize:(NSSize)newSize {
    [super setFrameSize:newSize];
    if ([self updateDrawableSize]) {
        [self renderIfNeeded:YES];
    }
}

- (BOOL)updateDrawableSize {
    if (!_metalLayer) {
        return NO;
    }
    CGFloat scale = self.window ? self.window.backingScaleFactor : 2.0;
    if (scale < 1.0) {
        scale = 1.0;
    }
    NSSize sz = self.bounds.size;
    if (sz.width < 1.0) sz.width = 1.0;
    if (sz.height < 1.0) sz.height = 1.0;
    CGSize want = CGSizeMake(round(sz.width * scale), round(sz.height * scale));
    BOOL changed = NO;
    if (fabs(_metalLayer.contentsScale - scale) > 1e-4) {
        _metalLayer.contentsScale = scale;
        changed = YES;
    }
    if (!CGSizeEqualToSize(_metalLayer.drawableSize, want)) {
        _metalLayer.drawableSize = want;
        changed = YES;
    }
    return changed;
}

- (void)renderIfNeeded:(BOOL)force {
    if (!_pipeline || !_queue || !_metalLayer || !_inFlightSem) {
        return;
    }

    BOOL dirty = NO;
    pthread_mutex_lock(&_state->fb_lock);
    dirty = _state->fb_dirty ? YES : NO;
    pthread_mutex_unlock(&_state->fb_lock);

    if (!dirty && (!force || _lastValidSlot < 0)) {
        return;
    }

    /* Wait for an available texture/GPU slot without ever blocking the VM thread */
    if (dispatch_semaphore_wait(_inFlightSem,
                                dispatch_time(DISPATCH_TIME_NOW, 50 * NSEC_PER_MSEC)) != 0) {
        return;
    }

    if (dirty) {
        pthread_mutex_lock(&_state->fb_lock);
        if (_state->fb_dirty && _state->fb_pixels && _state->fb_w > 0u && _state->fb_h > 0u) {
            uint32_t fw = _state->fb_w;
            uint32_t fh = _state->fb_h;
            if ([self ensureTexturesWidth:fw height:fh]) {
                uint32_t slot = _writeSlot;
                id<MTLBuffer> buf = _texBuffers[slot];
                if (buf) {
                    uint8_t *dst       = (uint8_t *)[buf contents];
                    NSUInteger dstPitch = _texRowBytes[slot];
                    size_t srcPitch     = (size_t)fw * 4u;
                    if (dstPitch == srcPitch) {
                        memcpy(dst, _state->fb_pixels, srcPitch * (size_t)fh);
                    } else {
                        for (uint32_t y = 0u; y < fh; y++) {
                            memcpy(dst + (size_t)y * dstPitch,
                                   (const uint8_t *)_state->fb_pixels + (size_t)y * srcPitch,
                                   srcPitch);
                        }
                    }
                } else if (_textures[slot]) {
                    MTLRegion reg = MTLRegionMake2D(0, 0, fw, fh);
                    [_textures[slot] replaceRegion:reg
                                       mipmapLevel:0
                                         withBytes:_state->fb_pixels
                                       bytesPerRow:(NSUInteger)fw * 4u];
                }
                _state->fb_dirty = false;
                _lastValidSlot   = (int32_t)slot;
                _writeSlot       = (slot + 1u) % BRICK_TEX_RING;
            }
        }
        pthread_mutex_unlock(&_state->fb_lock);
    }

    if (_lastValidSlot < 0 || !_textures[_lastValidSlot] || _texW == 0u || _texH == 0u) {
        dispatch_semaphore_signal(_inFlightSem);
        return;
    }

    id<MTLTexture> tex = _textures[_lastValidSlot];
    uint32_t w = _texW;
    uint32_t h = _texH;

    @autoreleasepool {
        id<CAMetalDrawable> drawable = [_metalLayer nextDrawable];
        if (!drawable) {
            dispatch_semaphore_signal(_inFlightSem);
            return;
        }

        id<MTLCommandBuffer> cmd = [_queue commandBuffer];
        if (!cmd) {
            dispatch_semaphore_signal(_inFlightSem);
            return;
        }

        MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
        rpd.colorAttachments[0].texture     = drawable.texture;
        rpd.colorAttachments[0].loadAction  = MTLLoadActionClear;
        rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
        rpd.colorAttachments[0].clearColor  = MTLClearColorMake(0.0, 0.0, 0.0, 1.0);

        id<MTLRenderCommandEncoder> enc = [cmd renderCommandEncoderWithDescriptor:rpd];

        float viewW      = (float)drawable.texture.width;
        float viewH      = (float)drawable.texture.height;
        float viewAspect = (viewH > 0.0f) ? (viewW / viewH) : 1.0f;
        float texAspect  = (float)w / (float)h;
        float scale[2]   = { 1.0f, 1.0f };
        if (fabsf(viewAspect - texAspect) >= 0.01f) {
            if (viewAspect > texAspect) {
                scale[0] = texAspect / viewAspect;
            } else {
                scale[1] = viewAspect / texAspect;
            }
        }

        [enc setRenderPipelineState:_pipeline];
        [enc setVertexBytes:scale length:sizeof(scale) atIndex:0];
        [enc setFragmentTexture:tex atIndex:0];
        [enc setFragmentSamplerState:(_nearestFilter ? _samplerNearest : _samplerLinear) atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];
        [enc endEncoding];

        dispatch_semaphore_t sem = _inFlightSem;
        dispatch_retain(sem);
        [cmd addCompletedHandler:^(id<MTLCommandBuffer> cb) {
            (void)cb;
            dispatch_semaphore_signal(sem);
            dispatch_release(sem);
        }];
        [cmd presentDrawable:drawable];
        [cmd commit];
    }
}

/* Keyboard events -> PS/2 Set-1 scancode + ASCII (only while input is captured) */
- (void)keyDown:(NSEvent *)event {
    if (!_captured) {
        return;
    }
    uint16_t sc = mac_keycode_to_ps2(event.keyCode);
    if (sc != 0u && sc < 512u) {
        _heldKeyBits[sc >> 6] |= (1ULL << (sc & 63u));
        brick_vm_push_key(_state->vm, sc, event_ascii(event), true);
    }
}

- (void)keyUp:(NSEvent *)event {
    if (!_captured) {
        return;
    }
    uint16_t sc = mac_keycode_to_ps2(event.keyCode);
    if (sc != 0u && sc < 512u) {
        _heldKeyBits[sc >> 6] &= ~(1ULL << (sc & 63u));
        brick_vm_push_key(_state->vm, sc, 0u, false);
    }
}

- (void)flagsChanged:(NSEvent *)event {
    NSEventModifierFlags cur = event.modifierFlags;

    /* Ctrl + Option releases pointer + keyboard capture cleanly */
    if (_captured &&
        (cur & (NSEventModifierFlagControl | NSEventModifierFlagOption)) ==
        (NSEventModifierFlagControl | NSEventModifierFlagOption)) {
        _prevModFlags = cur;
        [self setCaptured:NO];
        return;
    }

    if (!_captured) {
        _prevModFlags = cur;
        return;
    }

    uint16_t kc = event.keyCode;
    uint16_t sc = mac_keycode_to_ps2(kc);
    if (sc != 0u && sc < 512u) {
        BOOL down = NO;
        switch (kc) {
            case kVK_Shift:
            case kVK_RightShift:
                down = (cur & NSEventModifierFlagShift) != 0;
                break;
            case kVK_Control:
            case kVK_RightControl:
                down = (cur & NSEventModifierFlagControl) != 0;
                break;
            case kVK_Option:
            case kVK_RightOption:
                down = (cur & NSEventModifierFlagOption) != 0;
                break;
            case kVK_Command:
            case kVK_RightCommand:
                down = (cur & NSEventModifierFlagCommand) != 0;
                break;
            case kVK_CapsLock:
                down = (cur & NSEventModifierFlagCapsLock) != 0;
                break;
            default:
                down = (cur > _prevModFlags);
                break;
        }
        if (down) {
            _heldKeyBits[sc >> 6] |= (1ULL << (sc & 63u));
        } else {
            _heldKeyBits[sc >> 6] &= ~(1ULL << (sc & 63u));
        }
        brick_vm_push_key(_state->vm, sc, 0u, down);
    }
    _prevModFlags = cur;
}

/* Mouse events -> PS/2 + xHCI HID */
- (void)handleMouseMotion:(NSEvent *)event {
    if (!_captured) {
        return;
    }
    int32_t dx = (int32_t)lround(event.deltaX);
    int32_t dy = (int32_t)lround(event.deltaY);
    if (dx != 0 || dy != 0) {
        brick_vm_push_mouse(_state->vm, dx, dy, _mouseButtons, 0);
    }
}

- (void)mouseMoved:(NSEvent *)event          { [self handleMouseMotion:event]; }
- (void)mouseDragged:(NSEvent *)event        { [self handleMouseMotion:event]; }
- (void)rightMouseDragged:(NSEvent *)event   { [self handleMouseMotion:event]; }
- (void)otherMouseDragged:(NSEvent *)event   { [self handleMouseMotion:event]; }

- (void)mouseDown:(NSEvent *)event {
    (void)event;
    if (!_captured) {
        [self setCaptured:YES];
        return;
    }
    _mouseButtons |= 0x01u;
    brick_vm_push_mouse(_state->vm, 0, 0, _mouseButtons, 0);
}

- (void)mouseUp:(NSEvent *)event {
    (void)event;
    if (!_captured) return;
    _mouseButtons &= (uint8_t)~0x01u;
    brick_vm_push_mouse(_state->vm, 0, 0, _mouseButtons, 0);
}

- (void)rightMouseDown:(NSEvent *)event {
    (void)event;
    if (!_captured) return;
    _mouseButtons |= 0x02u;
    brick_vm_push_mouse(_state->vm, 0, 0, _mouseButtons, 0);
}

- (void)rightMouseUp:(NSEvent *)event {
    (void)event;
    if (!_captured) return;
    _mouseButtons &= (uint8_t)~0x02u;
    brick_vm_push_mouse(_state->vm, 0, 0, _mouseButtons, 0);
}

- (void)otherMouseDown:(NSEvent *)event {
    (void)event;
    if (!_captured) return;
    _mouseButtons |= 0x04u;
    brick_vm_push_mouse(_state->vm, 0, 0, _mouseButtons, 0);
}

- (void)otherMouseUp:(NSEvent *)event {
    (void)event;
    if (!_captured) return;
    _mouseButtons &= (uint8_t)~0x04u;
    brick_vm_push_mouse(_state->vm, 0, 0, _mouseButtons, 0);
}

- (void)scrollWheel:(NSEvent *)event {
    if (!_captured) return;
    int32_t wheel = (int32_t)lround(event.scrollingDeltaY);
    if (wheel > 0) wheel = 1;
    else if (wheel < 0) wheel = -1;
    if (wheel != 0) {
        brick_vm_push_mouse(_state->vm, 0, 0, _mouseButtons, wheel);
    }
}

@end

@interface BrickWindowDelegate : NSObject <NSWindowDelegate> {
    brick_ui_state_t *_state;
    BrickMetalView *_view;
    NSWindow *_window;
    uint64_t _lastInsns;
    double _lastTime;
}
- (instancetype)initWithState:(brick_ui_state_t *)state view:(BrickMetalView *)view window:(NSWindow *)win;
- (void)onFrameTick:(NSTimer *)timer;
- (void)onHudTick:(NSTimer *)timer;
- (void)onToggleFilter:(id)sender;
- (void)onQuit:(id)sender;
@end

@implementation BrickWindowDelegate

- (instancetype)initWithState:(brick_ui_state_t *)state view:(BrickMetalView *)view window:(NSWindow *)win {
    self = [super init];
    if (self) {
        _state     = state;
        _view      = view;
        _window    = win;
        _lastInsns = 0ULL;
        _lastTime  = 0.0;
    }
    return self;
}

- (void)onFrameTick:(NSTimer *)timer {
    (void)timer;
    [_view renderIfNeeded:NO];
    if (atomic_load_explicit(&_state->vm_finished, memory_order_acquire)) {
        [NSApp stop:nil];
    }
}

- (void)onHudTick:(NSTimer *)timer {
    (void)timer;
    brick_stats_t s;
    brick_vm_get_live_stats(_state->vm, &s);

    double dt = s.elapsed_sec - _lastTime;
    double mips = 0.0;
    if (dt > 0.05 && s.total_insns >= _lastInsns) {
        mips = (double)(s.total_insns - _lastInsns) / dt / 1e6;
    }
    _lastInsns = s.total_insns;
    _lastTime  = s.elapsed_sec;

    const char *prefix = (_state->ui_cfg.title && _state->ui_cfg.title[0])
                           ? _state->ui_cfg.title : "Brick";
    const char *cap_str = [_view isCaptured]
                            ? "Captured (Ctrl+Option to release)"
                            : "Click to capture";
    NSString *title = [NSString stringWithFormat:@"%s — %ux%u | %uC %s%s | %.1f MIPS | %s",
                       prefix,
                       s.fb_width, s.fb_height,
                       s.num_vcpus ? s.num_vcpus : 1u,
                       s.tso_active ? "TSO " : "",
                       s.hwmmu_active ? "HWMMU" : "SoftTLB",
                       mips, cap_str];
    [_window setTitle:title];
}

- (void)onToggleFilter:(id)sender {
    (void)sender;
    [_view toggleFilter];
}

- (void)onQuit:(id)sender {
    (void)sender;
    [_view setCaptured:NO];
    brick_vm_stop(_state->vm);
    [NSApp stop:nil];
}

- (void)windowDidResignKey:(NSNotification *)notification {
    (void)notification;
    [_view setCaptured:NO];
}

- (void)windowWillClose:(NSNotification *)notification {
    (void)notification;
    [_view setCaptured:NO];
    brick_vm_stop(_state->vm);
    [NSApp stop:nil];
}

@end

void brick_ui_config_init(brick_ui_config_t *cfg) {
    if (!cfg) {
        return;
    }
    memset(cfg, 0, sizeof(*cfg));
    cfg->title          = "Brick";
    cfg->init_width     = 1280u;
    cfg->init_height    = 720u;
    cfg->nearest_filter = false;
}

brick_exit_reason_t brick_ui_run(brick_vm_t *vm, const brick_ui_config_t *ui_cfg,
                                 brick_stats_t *stats_out) {
    if (!vm) {
        return BRICK_VM_EXIT_HOST_ERROR;
    }

    brick_ui_state_t st;
    memset(&st, 0, sizeof(st));
    st.vm = vm;
    if (ui_cfg) {
        st.ui_cfg = *ui_cfg;
    } else {
        brick_ui_config_init(&st.ui_cfg);
    }
    if (st.ui_cfg.init_width < 320u)  st.ui_cfg.init_width  = 1280u;
    if (st.ui_cfg.init_height < 200u) st.ui_cfg.init_height = 720u;
    pthread_mutex_init(&st.fb_lock, NULL);

    brick_callbacks_t cbs;
    memset(&cbs, 0, sizeof(cbs));
    cbs.user_data     = &st;
    cbs.on_present_fb = ui_on_present_fb;
    brick_vm_set_callbacks(vm, &cbs);

    @autoreleasepool {
        [NSApplication sharedApplication];
        [NSApp setActivationPolicy:NSApplicationActivationPolicyRegular];

        CGFloat winW = (CGFloat)st.ui_cfg.init_width;
        CGFloat winH = (CGFloat)st.ui_cfg.init_height;
        NSScreen *scr = [NSScreen mainScreen];
        if (scr) {
            NSRect vis = [scr visibleFrame];
            CGFloat maxW = vis.size.width;
            CGFloat maxH = (vis.size.height > 40.0) ? (vis.size.height - 40.0) : vis.size.height;
            if (maxW > 320.0 && maxH > 200.0 && (winW > maxW || winH > maxH)) {
                CGFloat s = fmin(maxW / winW, maxH / winH);
                winW = floor(winW * s);
                winH = floor(winH * s);
            }
        }
        NSRect rect = NSMakeRect(100, 100, winW, winH);
        NSWindowStyleMask style = NSWindowStyleMaskTitled |
                                  NSWindowStyleMaskClosable |
                                  NSWindowStyleMaskMiniaturizable |
                                  NSWindowStyleMaskResizable;
        NSWindow *window = [[NSWindow alloc] initWithContentRect:rect
                                                       styleMask:style
                                                         backing:NSBackingStoreBuffered
                                                           defer:NO];
        [window setReleasedWhenClosed:NO];
        [window setTitle:[NSString stringWithUTF8String:(st.ui_cfg.title ? st.ui_cfg.title : "Brick")]];
        [window setContentAspectRatio:NSMakeSize((CGFloat)st.ui_cfg.init_width, (CGFloat)st.ui_cfg.init_height)];
        [window setAcceptsMouseMovedEvents:YES];
        [window center];

        BrickMetalView *view = [[BrickMetalView alloc] initWithFrame:rect state:&st];
        BrickWindowDelegate *del = [[BrickWindowDelegate alloc] initWithState:&st view:view window:window];
        [window setContentView:view];
        [window setDelegate:del];
        [window makeFirstResponder:view];

        /* Minimal menu bar for Cmd+Q and Cmd+F */
        NSMenu *menubar = [[NSMenu alloc] init];
        NSMenuItem *appItem = [[NSMenuItem alloc] init];
        NSMenu *appMenu = [[NSMenu alloc] initWithTitle:@"Brick"];
        NSMenuItem *filterItem = [[NSMenuItem alloc] initWithTitle:@"Toggle Pixel Scaling"
                                                            action:@selector(onToggleFilter:)
                                                     keyEquivalent:@"f"];
        [filterItem setTarget:del];
        [appMenu addItem:filterItem];
        [appMenu addItem:[NSMenuItem separatorItem]];
        NSMenuItem *quitItem = [[NSMenuItem alloc] initWithTitle:@"Quit Brick"
                                                          action:@selector(onQuit:)
                                                   keyEquivalent:@"q"];
        [quitItem setTarget:del];
        [appMenu addItem:quitItem];
        [appItem setSubmenu:appMenu];
        [menubar addItem:appItem];
        [NSApp setMainMenu:menubar];

        [window makeKeyAndOrderFront:nil];
        [NSApp activateIgnoringOtherApps:YES];

        NSTimer *frameTimer = [NSTimer scheduledTimerWithTimeInterval:(1.0 / 60.0)
                                                               target:del
                                                             selector:@selector(onFrameTick:)
                                                             userInfo:nil
                                                              repeats:YES];
        NSTimer *hudTimer = [NSTimer scheduledTimerWithTimeInterval:0.5
                                                             target:del
                                                           selector:@selector(onHudTick:)
                                                           userInfo:nil
                                                            repeats:YES];

        pthread_t vm_thr;
        if (pthread_create(&vm_thr, NULL, ui_vm_thread_main, &st) == 0) {
            [NSApp run];
            brick_vm_stop(vm);
            pthread_join(vm_thr, NULL);
        } else {
            st.exit_reason = BRICK_VM_EXIT_HOST_ERROR;
        }

        [frameTimer invalidate];
        [hudTimer invalidate];
        [view setCaptured:NO];
        [window setDelegate:nil];
        [window close];

        [quitItem release];
        [filterItem release];
        [appMenu release];
        [appItem release];
        [menubar release];
        [del release];
        [view release];
        [window release];
    }

    pthread_mutex_destroy(&st.fb_lock);
    free(st.fb_pixels);
    free(st.shadow_pixels);

    if (stats_out) {
        *stats_out = st.final_stats;
    }
    return st.exit_reason;
}
