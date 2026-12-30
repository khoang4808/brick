/*
 * Brick - Thread-Safe Host -> Guest Input & Serial RX Ring Buffers.
 */

#include "brick_internal.h"

#include <string.h>

void brick_input_init(brick_input_t *in) {
    memset(in, 0, sizeof(*in));
    pthread_mutex_init(&in->lock, NULL);
}

void brick_input_destroy(brick_input_t *in) {
    if (!in) {
        return;
    }
    pthread_mutex_destroy(&in->lock);
}

void brick_input_bind_shared(brick_input_t *in, uint32_t *input_pending, uint32_t *serial_pending) {
    if (!in) {
        return;
    }
    pthread_mutex_lock(&in->lock);
    in->shared_input_pending  = input_pending;
    in->shared_serial_pending = serial_pending;
    if (input_pending) {
        __atomic_store_n(input_pending, in->count, __ATOMIC_RELEASE);
    }
    if (serial_pending) {
        __atomic_store_n(serial_pending, in->serial_count, __ATOMIC_RELEASE);
    }
    pthread_mutex_unlock(&in->lock);
}

void brick_input_push(brick_input_t *in, const brick_input_event_t *ev) {
    if (!in || !ev) {
        return;
    }
    pthread_mutex_lock(&in->lock);

    /* Coalesce consecutive relative mouse moves with identical buttons & zero wheel */
    if (ev->kind == BRICK_INPUT_MOUSE_MOVE && ev->param4 == 0 && in->count > 0u) {
        uint32_t last_idx = (in->tail + BRICK_INPUT_RING_CAP - 1u) % BRICK_INPUT_RING_CAP;
        brick_input_event_t *prev = &in->ring[last_idx];
        if (prev->kind == BRICK_INPUT_MOUSE_MOVE &&
            prev->param3 == ev->param3 && prev->param4 == 0) {
            prev->param1 += ev->param1;
            prev->param2 += ev->param2;
            pthread_mutex_unlock(&in->lock);
            return;
        }
    }

    if (in->count == BRICK_INPUT_RING_CAP) {
        /* Drop oldest event on overflow so latest user input is never lost */
        in->head = (in->head + 1u) % BRICK_INPUT_RING_CAP;
        in->count--;
    }
    in->ring[in->tail] = *ev;
    in->tail = (in->tail + 1u) % BRICK_INPUT_RING_CAP;
    in->count++;
    if (in->shared_input_pending) {
        __atomic_store_n(in->shared_input_pending, in->count, __ATOMIC_RELEASE);
    }

    pthread_mutex_unlock(&in->lock);
}

uint32_t brick_input_pop(brick_input_t *in, brick_input_event_t *out, uint32_t max_events) {
    if (!in || !out || max_events == 0u) {
        return 0u;
    }
    pthread_mutex_lock(&in->lock);
    uint32_t n = 0u;
    while (n < max_events && in->count > 0u) {
        out[n++] = in->ring[in->head];
        in->head = (in->head + 1u) % BRICK_INPUT_RING_CAP;
        in->count--;
    }
    if (in->shared_input_pending) {
        __atomic_store_n(in->shared_input_pending, in->count, __ATOMIC_RELEASE);
    }
    pthread_mutex_unlock(&in->lock);
    return n;
}

void brick_input_push_serial(brick_input_t *in, uint8_t byte) {
    if (!in) {
        return;
    }
    pthread_mutex_lock(&in->lock);
    if (in->serial_count < BRICK_SERIAL_RING_CAP) {
        in->serial_ring[in->serial_tail] = byte;
        in->serial_tail = (in->serial_tail + 1u) % BRICK_SERIAL_RING_CAP;
        in->serial_count++;
        if (in->shared_serial_pending) {
            __atomic_store_n(in->shared_serial_pending, in->serial_count, __ATOMIC_RELEASE);
        }
    }
    pthread_mutex_unlock(&in->lock);
}

bool brick_input_pop_serial(brick_input_t *in, uint8_t *out_byte) {
    if (!in || !out_byte) {
        return false;
    }
    pthread_mutex_lock(&in->lock);
    if (in->serial_count == 0u) {
        if (in->shared_serial_pending) {
            __atomic_store_n(in->shared_serial_pending, 0u, __ATOMIC_RELEASE);
        }
        pthread_mutex_unlock(&in->lock);
        return false;
    }
    *out_byte = in->serial_ring[in->serial_head];
    in->serial_head = (in->serial_head + 1u) % BRICK_SERIAL_RING_CAP;
    in->serial_count--;
    if (in->shared_serial_pending) {
        __atomic_store_n(in->shared_serial_pending, in->serial_count, __ATOMIC_RELEASE);
    }
    pthread_mutex_unlock(&in->lock);
    return true;
}

/* Public libbrick input wrappers */
void brick_vm_push_key(brick_vm_t *vm, uint16_t scancode, uint8_t ascii, bool down) {
    if (!vm) {
        return;
    }
    brick_input_event_t ev;
    ev.kind   = down ? BRICK_INPUT_KEY_DOWN : BRICK_INPUT_KEY_UP;
    ev.param1 = (int32_t)scancode;
    ev.param2 = (int32_t)ascii;
    ev.param3 = 0;
    ev.param4 = 0;
    brick_input_push(&vm->input, &ev);
    brick_vm_wake_yield(vm);
}

void brick_vm_push_mouse(brick_vm_t *vm, int32_t dx, int32_t dy, uint8_t buttons, int32_t wheel) {
    if (!vm) {
        return;
    }
    brick_input_event_t ev;
    ev.kind   = BRICK_INPUT_MOUSE_MOVE;
    ev.param1 = dx;
    ev.param2 = dy;
    ev.param3 = (int32_t)(buttons & 0x07u);
    ev.param4 = wheel;
    brick_input_push(&vm->input, &ev);
    brick_vm_wake_yield(vm);
}

void brick_vm_push_serial_in(brick_vm_t *vm, uint8_t byte) {
    if (!vm) {
        return;
    }
    brick_input_push_serial(&vm->input, byte);
    brick_vm_wake_yield(vm);
}

void brick_vm_push_exit_request(brick_vm_t *vm) {
    if (!vm) {
        return;
    }
    brick_input_event_t ev = { BRICK_INPUT_EXIT_REQUEST, 0, 0, 0, 0 };
    brick_input_push(&vm->input, &ev);
    brick_vm_wake_yield(vm);
}
