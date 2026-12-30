/*
 * Brick - macOS vmnet.framework Shared-Mode Ethernet Bridge (for guest e1000).
 *
 * Gracefully degrades to link-down if the process lacks root privileges or
 * com.apple.vm.networking entitlement, so VMs always boot cleanly.
 */

#include "brick_internal.h"

#include <dispatch/dispatch.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/uio.h>
#include <vmnet/vmnet.h>
#include <xpc/xpc.h>

#define NET_RX_SLOTS    64u
#define NET_MAX_FRAME   2048u

typedef struct {
    uint32_t len;
    uint8_t  data[NET_MAX_FRAME];
} net_frame_t;

struct brick_net {
    interface_ref    iface;
    dispatch_queue_t queue;
    bool             link_up;
    uint8_t          mac[6];
    uint32_t         max_pkt_size;

    pthread_mutex_t  rx_lock;
    net_frame_t      rx_ring[NET_RX_SLOTS];
    uint32_t         rx_head;
    uint32_t         rx_tail;
    uint32_t         rx_count;
};

static bool parse_mac_str(const char *s, uint8_t out[6]) {
    unsigned b[6];
    if (!s || sscanf(s, "%x:%x:%x:%x:%x:%x", &b[0], &b[1], &b[2], &b[3], &b[4], &b[5]) != 6) {
        return false;
    }
    for (int i = 0; i < 6; i++) {
        out[i] = (uint8_t)(b[i] & 0xFFu);
    }
    return true;
}

static void net_drain_vmnet_rx(brick_net_t *n) {
    if (!n || !n->iface) {
        return;
    }
    uint8_t buf[NET_MAX_FRAME];
    for (int iter = 0; iter < 32; iter++) {
        struct iovec iov;
        iov.iov_base = buf;
        iov.iov_len  = sizeof(buf);

        struct vmpktdesc pkt;
        pkt.vm_pkt_size   = sizeof(buf);
        pkt.vm_pkt_iov    = &iov;
        pkt.vm_pkt_iovcnt = 1u;
        pkt.vm_flags      = 0u;

        int cnt = 1;
        vmnet_return_t rc = vmnet_read(n->iface, &pkt, &cnt);
        if (rc != VMNET_SUCCESS || cnt <= 0 || pkt.vm_pkt_size == 0u) {
            break;
        }
        uint32_t len = (pkt.vm_pkt_size > NET_MAX_FRAME) ? NET_MAX_FRAME : (uint32_t)pkt.vm_pkt_size;
        pthread_mutex_lock(&n->rx_lock);
        if (n->rx_count < NET_RX_SLOTS) {
            n->rx_ring[n->rx_tail].len = len;
            memcpy(n->rx_ring[n->rx_tail].data, buf, len);
            n->rx_tail = (n->rx_tail + 1u) % NET_RX_SLOTS;
            n->rx_count++;
        }
        pthread_mutex_unlock(&n->rx_lock);
    }
}

brick_net_t *brick_net_create(brick_net_mode_t mode, bool verbose) {
    if (mode != BRICK_NET_VMNET_SHARED) {
        return NULL;
    }

    brick_net_t *n = (brick_net_t *)calloc(1u, sizeof(*n));
    if (!n) {
        return NULL;
    }
    pthread_mutex_init(&n->rx_lock, NULL);
    n->queue = dispatch_queue_create("brick.vmnet", DISPATCH_QUEUE_SERIAL);

    xpc_object_t desc = xpc_dictionary_create(NULL, NULL, 0);
    xpc_dictionary_set_uint64(desc, vmnet_operation_mode_key, VMNET_SHARED_MODE);
    xpc_dictionary_set_bool(desc, vmnet_allocate_mac_address_key, true);

    static const uint8_t def_mac[6] = { 0x52, 0x54, 0x00, 0x42, 0x52, 0x01 };
    memcpy(n->mac, def_mac, 6u);
    n->max_pkt_size = 1514u;

    __block vmnet_return_t start_status = VMNET_FAILURE;
    dispatch_semaphore_t sem = dispatch_semaphore_create(0);

    n->iface = vmnet_start_interface(desc, n->queue, ^(vmnet_return_t status, xpc_object_t params) {
        start_status = status;
        if (status == VMNET_SUCCESS && params) {
            const char *mac_s = xpc_dictionary_get_string(params, vmnet_mac_address_key);
            if (mac_s) {
                parse_mac_str(mac_s, n->mac);
            }
            uint64_t mp = xpc_dictionary_get_uint64(params, vmnet_max_packet_size_key);
            if (mp > 0u && mp <= NET_MAX_FRAME) {
                n->max_pkt_size = (uint32_t)mp;
            }
        }
        dispatch_semaphore_signal(sem);
    });
    xpc_release(desc);

    if (!n->iface) {
        dispatch_release(sem);
        dispatch_release(n->queue);
        pthread_mutex_destroy(&n->rx_lock);
        free(n);
        return NULL;
    }

    dispatch_semaphore_wait(sem, DISPATCH_TIME_FOREVER);
    dispatch_release(sem);

    if (start_status != VMNET_SUCCESS) {
        if (verbose) {
            fprintf(stderr,
                    "[brick] vmnet_start_interface failed (status=%u; vmnet requires root or com.apple.vm.networking) — NIC link down\n",
                    (unsigned)start_status);
        }
        n->iface = NULL;
        dispatch_release(n->queue);
        pthread_mutex_destroy(&n->rx_lock);
        free(n);
        return NULL;
    }

    n->link_up = true;

    vmnet_interface_set_event_callback(n->iface, VMNET_INTERFACE_PACKETS_AVAILABLE, n->queue,
                                       ^(interface_event_t ev_mask, xpc_object_t event) {
        (void)event;
        if ((ev_mask & VMNET_INTERFACE_PACKETS_AVAILABLE) != 0u) {
            net_drain_vmnet_rx(n);
        }
    });

    if (verbose) {
        fprintf(stderr, "[brick] vmnet shared interface active: MAC=%02x:%02x:%02x:%02x:%02x:%02x MTU=%u\n",
                n->mac[0], n->mac[1], n->mac[2], n->mac[3], n->mac[4], n->mac[5], n->max_pkt_size);
    }
    return n;
}

void brick_net_destroy(brick_net_t *n) {
    if (!n) {
        return;
    }
    if (n->iface) {
        vmnet_interface_set_event_callback(n->iface, 0, NULL, NULL);
        dispatch_semaphore_t sem = dispatch_semaphore_create(0);
        vmnet_stop_interface(n->iface, n->queue, ^(vmnet_return_t status) {
            (void)status;
            dispatch_semaphore_signal(sem);
        });
        dispatch_semaphore_wait(sem, DISPATCH_TIME_FOREVER);
        dispatch_release(sem);
        n->iface = NULL;
    }
    if (n->queue) {
        dispatch_release(n->queue);
    }
    pthread_mutex_destroy(&n->rx_lock);
    free(n);
}

bool brick_net_link_up(const brick_net_t *n) {
    return (n && n->link_up);
}

void brick_net_get_mac(const brick_net_t *n, uint8_t mac[6]) {
    if (!mac) {
        return;
    }
    if (n && n->link_up) {
        memcpy(mac, n->mac, 6u);
    } else {
        static const uint8_t def_mac[6] = { 0x52, 0x54, 0x00, 0x42, 0x52, 0x01 };
        memcpy(mac, def_mac, 6u);
    }
}

bool brick_net_tx(brick_net_t *n, const uint8_t *frame, uint32_t len) {
    if (!n || !n->iface || !n->link_up || !frame || len == 0u || len > NET_MAX_FRAME) {
        return false;
    }
    struct iovec iov;
    iov.iov_base = (void *)frame;
    iov.iov_len  = len;

    struct vmpktdesc pkt;
    pkt.vm_pkt_size   = len;
    pkt.vm_pkt_iov    = &iov;
    pkt.vm_pkt_iovcnt = 1u;
    pkt.vm_flags      = 0u;

    int cnt = 1;
    return (vmnet_write(n->iface, &pkt, &cnt) == VMNET_SUCCESS && cnt == 1);
}

uint32_t brick_net_rx(brick_net_t *n, uint8_t *out_frame, uint32_t max_len) {
    if (!n || !n->link_up || !out_frame || max_len == 0u) {
        return 0u;
    }
    pthread_mutex_lock(&n->rx_lock);
    if (n->rx_count == 0u) {
        pthread_mutex_unlock(&n->rx_lock);
        return 0u;
    }
    uint32_t len = n->rx_ring[n->rx_head].len;
    if (len > max_len) {
        len = max_len;
    }
    memcpy(out_frame, n->rx_ring[n->rx_head].data, len);
    n->rx_head = (n->rx_head + 1u) % NET_RX_SLOTS;
    n->rx_count--;
    pthread_mutex_unlock(&n->rx_lock);
    return len;
}
