/*
 * Brick - Host Ethernet Backend for Guest Intel 82540EM (e1000).
 *
 * Supports two seamless NAT backends:
 *   1. macOS vmnet.framework (VMNET_SHARED_MODE) when running privileged or
 *      signed with com.apple.vm.networking.
 *   2. Unprivileged libslirp user-mode NAT (10.0.2.0/24, gw 10.0.2.2,
 *      DNS 10.0.2.3, DHCP 10.0.2.15) automatically used when vmnet is
 *      unavailable, requiring zero root privileges or special entitlements.
 */

#include "brick_internal.h"

#include <arpa/inet.h>
#include <dispatch/dispatch.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/uio.h>
#include <time.h>
#include <unistd.h>
#include <vmnet/vmnet.h>
#include <xpc/xpc.h>

#ifdef BRICK_HAVE_SLIRP
#include <libslirp.h>
#endif

#define NET_RX_SLOTS    256u
#define NET_TX_SLOTS    256u
#define NET_MAX_FRAME   2048u

typedef struct {
    uint32_t len;
    uint8_t  data[NET_MAX_FRAME];
} net_frame_t;

#ifdef BRICK_HAVE_SLIRP
typedef struct slirp_timer {
    SlirpTimerCb        cb;
    void               *cb_opaque;
    int64_t             expire_ms;
    bool                armed;
    struct slirp_timer *next;
} slirp_timer_t;
#endif

struct brick_net {
    /* Common state */
    bool             use_slirp;
    bool             link_up;
    bool             verbose;
    uint8_t          mac[6];
    uint32_t         max_pkt_size;

    /* Guest wakeup / zero-HVC pending counter binding */
    brick_vm_t      *vm;
    uint32_t        *shared_rx_pending;

    /* RX ring (host -> guest) */
    pthread_mutex_t  rx_lock;
    net_frame_t      rx_ring[NET_RX_SLOTS];
    uint32_t         rx_head;
    uint32_t         rx_tail;
    uint32_t         rx_count;

    /* vmnet backend state */
    interface_ref    iface;
    dispatch_queue_t queue;

#ifdef BRICK_HAVE_SLIRP
    /* libslirp backend state (all Slirp API calls confined to slirp_thread) */
    Slirp           *slirp;
    pthread_t        slirp_thread;
    bool             slirp_thread_started;
    _Atomic bool     slirp_stop;
    int              wake_pipe[2];
    slirp_timer_t   *timers;
    struct pollfd   *pfds;
    size_t           pfd_count;
    size_t           pfd_cap;

    /* TX ring (guest -> slirp thread) */
    pthread_mutex_t  tx_lock;
    net_frame_t      tx_ring[NET_TX_SLOTS];
    uint32_t         tx_head;
    uint32_t         tx_tail;
    uint32_t         tx_count;
#endif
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

static void net_push_rx(brick_net_t *n, const uint8_t *buf, uint32_t len) {
    if (!n || !buf || len == 0u) {
        return;
    }
    if (len > NET_MAX_FRAME) {
        len = NET_MAX_FRAME;
    }

    brick_vm_t *wake_vm = NULL;
    pthread_mutex_lock(&n->rx_lock);
    if (n->rx_count < NET_RX_SLOTS) {
        n->rx_ring[n->rx_tail].len = len;
        memcpy(n->rx_ring[n->rx_tail].data, buf, len);
        n->rx_tail = (n->rx_tail + 1u) % NET_RX_SLOTS;
        n->rx_count++;
        if (n->shared_rx_pending) {
            __atomic_store_n(n->shared_rx_pending, n->rx_count, __ATOMIC_RELEASE);
        }
        wake_vm = n->vm;
    }
    pthread_mutex_unlock(&n->rx_lock);

    if (wake_vm) {
        brick_vm_wake_yield(wake_vm);
    }
}

/* -------------------------------------------------------------------------
 * Backend 1: macOS vmnet.framework (Shared Mode)
 * ------------------------------------------------------------------------- */

static void net_drain_vmnet_rx(brick_net_t *n) {
    if (!n || !n->iface) {
        return;
    }
    uint8_t buf[NET_MAX_FRAME];
    for (int iter = 0; iter < 64; iter++) {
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
        net_push_rx(n, buf, (uint32_t)pkt.vm_pkt_size);
    }
}

static bool net_try_init_vmnet(brick_net_t *n) {
    n->queue = dispatch_queue_create("brick.vmnet", DISPATCH_QUEUE_SERIAL);
    if (!n->queue) {
        return false;
    }

    xpc_object_t desc = xpc_dictionary_create(NULL, NULL, 0);
    xpc_dictionary_set_uint64(desc, vmnet_operation_mode_key, VMNET_SHARED_MODE);
    xpc_dictionary_set_bool(desc, vmnet_allocate_mac_address_key, true);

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
        n->queue = NULL;
        return false;
    }

    dispatch_semaphore_wait(sem, DISPATCH_TIME_FOREVER);
    dispatch_release(sem);

    if (start_status != VMNET_SUCCESS) {
        n->iface = NULL;
        dispatch_release(n->queue);
        n->queue = NULL;
        return false;
    }

    n->link_up   = true;
    n->use_slirp = false;

    vmnet_interface_set_event_callback(n->iface, VMNET_INTERFACE_PACKETS_AVAILABLE, n->queue,
                                       ^(interface_event_t ev_mask, xpc_object_t event) {
        (void)event;
        if ((ev_mask & VMNET_INTERFACE_PACKETS_AVAILABLE) != 0u) {
            net_drain_vmnet_rx(n);
        }
    });

    if (n->verbose) {
        fprintf(stderr, "[brick] vmnet shared interface active: MAC=%02x:%02x:%02x:%02x:%02x:%02x MTU=%u\n",
                n->mac[0], n->mac[1], n->mac[2], n->mac[3], n->mac[4], n->mac[5], n->max_pkt_size);
    }
    return true;
}

/* -------------------------------------------------------------------------
 * Backend 2: Unprivileged libslirp User-Mode NAT (10.0.2.0/24)
 * ------------------------------------------------------------------------- */
#ifdef BRICK_HAVE_SLIRP

static void slirp_wake(brick_net_t *n) {
    if (n && n->wake_pipe[1] >= 0) {
        uint8_t b = 1u;
        ssize_t r = write(n->wake_pipe[1], &b, 1u);
        (void)r;
    }
}

static int64_t slirp_cb_clock_ns(void *opaque) {
    (void)opaque;
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000000000LL + (int64_t)ts.tv_nsec;
}

static slirp_ssize_t slirp_cb_send_packet(const void *buf, size_t len, void *opaque) {
    brick_net_t *n = (brick_net_t *)opaque;
    if (!n || !buf || len == 0u) {
        return 0;
    }
    net_push_rx(n, (const uint8_t *)buf, (uint32_t)len);
    return (slirp_ssize_t)len;
}

static void slirp_cb_guest_error(const char *msg, void *opaque) {
    brick_net_t *n = (brick_net_t *)opaque;
    if (n && n->verbose && msg) {
        fprintf(stderr, "[brick-slirp] guest error: %s\n", msg);
    }
}

static void *slirp_cb_timer_new(SlirpTimerCb cb, void *cb_opaque, void *opaque) {
    brick_net_t *n = (brick_net_t *)opaque;
    slirp_timer_t *t = (slirp_timer_t *)calloc(1u, sizeof(*t));
    if (!t) {
        return NULL;
    }
    t->cb        = cb;
    t->cb_opaque = cb_opaque;
    t->expire_ms = -1;
    t->armed     = false;
    t->next      = n->timers;
    n->timers    = t;
    return t;
}

static void slirp_cb_timer_free(void *timer, void *opaque) {
    brick_net_t *n = (brick_net_t *)opaque;
    slirp_timer_t *t = (slirp_timer_t *)timer;
    if (!n || !t) {
        return;
    }
    slirp_timer_t **pp = &n->timers;
    while (*pp) {
        if (*pp == t) {
            *pp = t->next;
            break;
        }
        pp = &(*pp)->next;
    }
    free(t);
}

static void slirp_cb_timer_mod(void *timer, int64_t expire_time, void *opaque) {
    (void)opaque;
    slirp_timer_t *t = (slirp_timer_t *)timer;
    if (!t) {
        return;
    }
    t->expire_ms = expire_time;
    t->armed     = (expire_time >= 0);
}

static void slirp_cb_register_poll_socket(slirp_os_socket fd, void *opaque)   { (void)fd; (void)opaque; }
static void slirp_cb_unregister_poll_socket(slirp_os_socket fd, void *opaque) { (void)fd; (void)opaque; }
static void slirp_cb_notify(void *opaque)                                     { slirp_wake((brick_net_t *)opaque); }

static const SlirpCb kSlirpCbs = {
    .send_packet            = slirp_cb_send_packet,
    .guest_error            = slirp_cb_guest_error,
    .clock_get_ns           = slirp_cb_clock_ns,
    .timer_new              = slirp_cb_timer_new,
    .timer_free             = slirp_cb_timer_free,
    .timer_mod              = slirp_cb_timer_mod,
    .notify                 = slirp_cb_notify,
    .register_poll_socket   = slirp_cb_register_poll_socket,
    .unregister_poll_socket = slirp_cb_unregister_poll_socket,
};

static int slirp_add_poll_cb(slirp_os_socket fd, int events, void *opaque) {
    brick_net_t *n = (brick_net_t *)opaque;
    if (n->pfd_count >= n->pfd_cap) {
        size_t ncap = (n->pfd_cap == 0u) ? 64u : (n->pfd_cap * 2u);
        struct pollfd *np = (struct pollfd *)realloc(n->pfds, ncap * sizeof(*np));
        if (!np) {
            return -1;
        }
        n->pfds    = np;
        n->pfd_cap = ncap;
    }
    short pe = 0;
    if (events & SLIRP_POLL_IN)  pe |= POLLIN;
    if (events & SLIRP_POLL_OUT) pe |= POLLOUT;
    if (events & SLIRP_POLL_PRI) pe |= POLLPRI;

    int idx = (int)n->pfd_count++;
    n->pfds[idx].fd      = fd;
    n->pfds[idx].events  = pe;
    n->pfds[idx].revents = 0;
    return idx;
}

static int slirp_get_revents_cb(int idx, void *opaque) {
    brick_net_t *n = (brick_net_t *)opaque;
    if (idx < 0 || (size_t)idx >= n->pfd_count) {
        return 0;
    }
    short re = n->pfds[idx].revents;
    int out = 0;
    if (re & POLLIN)  out |= SLIRP_POLL_IN;
    if (re & POLLOUT) out |= SLIRP_POLL_OUT;
    if (re & POLLPRI) out |= SLIRP_POLL_PRI;
    if (re & POLLERR) out |= SLIRP_POLL_ERR;
    if (re & POLLHUP) out |= SLIRP_POLL_HUP;
    return out;
}

static void slirp_drain_tx(brick_net_t *n) {
    uint8_t frame[NET_MAX_FRAME];
    for (;;) {
        uint32_t len = 0u;
        pthread_mutex_lock(&n->tx_lock);
        if (n->tx_count > 0u) {
            len = n->tx_ring[n->tx_head].len;
            memcpy(frame, n->tx_ring[n->tx_head].data, len);
            n->tx_head = (n->tx_head + 1u) % NET_TX_SLOTS;
            n->tx_count--;
        }
        pthread_mutex_unlock(&n->tx_lock);
        if (len == 0u) {
            break;
        }
        slirp_input(n->slirp, frame, (int)len);
    }
}

static void slirp_fire_timers(brick_net_t *n) {
    for (;;) {
        int64_t now_ms = slirp_cb_clock_ns(n) / 1000000LL;
        slirp_timer_t *due = NULL;
        for (slirp_timer_t *t = n->timers; t != NULL; t = t->next) {
            if (t->armed && now_ms >= t->expire_ms) {
                due = t;
                break;
            }
        }
        if (!due) {
            break;
        }
        due->armed = false;
        if (due->cb) {
            due->cb(due->cb_opaque);
        }
    }
}

static void *slirp_thread_main(void *arg) {
    brick_net_t *n = (brick_net_t *)arg;

    while (!atomic_load_explicit(&n->slirp_stop, memory_order_acquire)) {
        slirp_drain_tx(n);
        slirp_fire_timers(n);

        n->pfd_count = 0u;
        if (n->pfd_cap < 64u) {
            n->pfds = (struct pollfd *)realloc(n->pfds, 64u * sizeof(*n->pfds));
            if (n->pfds) {
                n->pfd_cap = 64u;
            }
        }
        if (!n->pfds) {
            usleep(1000);
            continue;
        }

        /* Slot 0 is always the wake pipe */
        n->pfds[0].fd      = n->wake_pipe[0];
        n->pfds[0].events  = POLLIN;
        n->pfds[0].revents = 0;
        n->pfd_count       = 1u;

        uint32_t timeout_ms = 250u;
        slirp_pollfds_fill_socket(n->slirp, &timeout_ms, slirp_add_poll_cb, n);

        /* Clamp poll timeout to the earliest armed libslirp timer */
        int64_t now_ms = slirp_cb_clock_ns(n) / 1000000LL;
        for (slirp_timer_t *t = n->timers; t != NULL; t = t->next) {
            if (t->armed) {
                int64_t rem = t->expire_ms - now_ms;
                if (rem <= 0) {
                    timeout_ms = 0u;
                    break;
                }
                if ((uint64_t)rem < (uint64_t)timeout_ms) {
                    timeout_ms = (uint32_t)rem;
                }
            }
        }
        if (timeout_ms > 250u) {
            timeout_ms = 250u;
        }

        int prc = poll(n->pfds, (nfds_t)n->pfd_count, (int)timeout_ms);
        if (n->pfds[0].revents & POLLIN) {
            uint8_t drain[64];
            while (read(n->wake_pipe[0], drain, sizeof(drain)) > 0) {}
        }

        slirp_pollfds_poll(n->slirp, (prc < 0 && errno != EINTR) ? 1 : 0,
                           slirp_get_revents_cb, n);
        slirp_drain_tx(n);
        slirp_fire_timers(n);
    }
    return NULL;
}

static bool net_try_init_slirp(brick_net_t *n) {
    n->wake_pipe[0] = -1;
    n->wake_pipe[1] = -1;
    if (pipe(n->wake_pipe) != 0) {
        return false;
    }
    for (int i = 0; i < 2; i++) {
        int fl = fcntl(n->wake_pipe[i], F_GETFL, 0);
        if (fl >= 0) {
            fcntl(n->wake_pipe[i], F_SETFL, fl | O_NONBLOCK);
        }
        fcntl(n->wake_pipe[i], F_SETFD, FD_CLOEXEC);
    }
    pthread_mutex_init(&n->tx_lock, NULL);

    SlirpConfig cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.version      = 6u;
    cfg.restricted   = 0;
    cfg.in_enabled   = true;
    cfg.in6_enabled  = false;
    inet_pton(AF_INET, "10.0.2.0",      &cfg.vnetwork);
    inet_pton(AF_INET, "255.255.255.0", &cfg.vnetmask);
    inet_pton(AF_INET, "10.0.2.2",      &cfg.vhost);
    inet_pton(AF_INET, "10.0.2.15",     &cfg.vdhcp_start);
    inet_pton(AF_INET, "10.0.2.3",      &cfg.vnameserver);
    cfg.vhostname    = "brick-vm";
    cfg.if_mtu       = 1500u;
    cfg.if_mru       = 1500u;

    n->slirp = slirp_new(&cfg, &kSlirpCbs, n);
    if (!n->slirp) {
        pthread_mutex_destroy(&n->tx_lock);
        close(n->wake_pipe[0]);
        close(n->wake_pipe[1]);
        n->wake_pipe[0] = n->wake_pipe[1] = -1;
        return false;
    }

    atomic_store_explicit(&n->slirp_stop, false, memory_order_release);
    if (pthread_create(&n->slirp_thread, NULL, slirp_thread_main, n) != 0) {
        slirp_cleanup(n->slirp);
        n->slirp = NULL;
        pthread_mutex_destroy(&n->tx_lock);
        close(n->wake_pipe[0]);
        close(n->wake_pipe[1]);
        n->wake_pipe[0] = n->wake_pipe[1] = -1;
        return false;
    }

    n->slirp_thread_started = true;
    n->use_slirp            = true;
    n->link_up              = true;

    if (n->verbose) {
        fprintf(stderr,
                "[brick] libslirp user-mode NAT active (unprivileged): MAC=%02x:%02x:%02x:%02x:%02x:%02x guest=10.0.2.15/24 gw=10.0.2.2 dns=10.0.2.3\n",
                n->mac[0], n->mac[1], n->mac[2], n->mac[3], n->mac[4], n->mac[5]);
    }
    return true;
}

#endif /* BRICK_HAVE_SLIRP */

/* -------------------------------------------------------------------------
 * Public Internal API
 * ------------------------------------------------------------------------- */

brick_net_t *brick_net_create(brick_net_mode_t mode, bool verbose) {
    if (mode != BRICK_NET_VMNET_SHARED) {
        return NULL;
    }

    brick_net_t *n = (brick_net_t *)calloc(1u, sizeof(*n));
    if (!n) {
        return NULL;
    }
    n->verbose      = verbose;
    n->max_pkt_size = 1514u;
    static const uint8_t def_mac[6] = { 0x52, 0x54, 0x00, 0x42, 0x52, 0x01 };
    memcpy(n->mac, def_mac, 6u);
    pthread_mutex_init(&n->rx_lock, NULL);

    if (net_try_init_vmnet(n)) {
        return n;
    }

#ifdef BRICK_HAVE_SLIRP
    if (net_try_init_slirp(n)) {
        return n;
    }
#endif

    if (verbose) {
        fprintf(stderr,
                "[brick] networking unavailable (vmnet requires root/com.apple.vm.networking; libslirp fallback failed) — NIC link down\n");
    }
    pthread_mutex_destroy(&n->rx_lock);
    free(n);
    return NULL;
}

void brick_net_bind_vm(brick_net_t *n, brick_vm_t *vm, uint32_t *rx_pending) {
    if (!n) {
        return;
    }
    pthread_mutex_lock(&n->rx_lock);
    n->vm                = vm;
    n->shared_rx_pending = rx_pending;
    if (rx_pending) {
        __atomic_store_n(rx_pending, n->rx_count, __ATOMIC_RELEASE);
    }
    pthread_mutex_unlock(&n->rx_lock);
}

void brick_net_destroy(brick_net_t *n) {
    if (!n) {
        return;
    }
    brick_net_bind_vm(n, NULL, NULL);

#ifdef BRICK_HAVE_SLIRP
    if (n->use_slirp) {
        atomic_store_explicit(&n->slirp_stop, true, memory_order_release);
        slirp_wake(n);
        if (n->slirp_thread_started) {
            pthread_join(n->slirp_thread, NULL);
            n->slirp_thread_started = false;
        }
        if (n->slirp) {
            slirp_cleanup(n->slirp);
            n->slirp = NULL;
        }
        while (n->timers) {
            slirp_timer_t *next = n->timers->next;
            free(n->timers);
            n->timers = next;
        }
        free(n->pfds);
        n->pfds = NULL;
        if (n->wake_pipe[0] >= 0) close(n->wake_pipe[0]);
        if (n->wake_pipe[1] >= 0) close(n->wake_pipe[1]);
        pthread_mutex_destroy(&n->tx_lock);
    }
#endif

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
        n->queue = NULL;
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
    if (!n || !n->link_up || !frame || len == 0u || len > NET_MAX_FRAME) {
        return false;
    }

#ifdef BRICK_HAVE_SLIRP
    if (n->use_slirp) {
        bool queued = false;
        pthread_mutex_lock(&n->tx_lock);
        if (n->tx_count < NET_TX_SLOTS) {
            n->tx_ring[n->tx_tail].len = len;
            memcpy(n->tx_ring[n->tx_tail].data, frame, len);
            n->tx_tail = (n->tx_tail + 1u) % NET_TX_SLOTS;
            n->tx_count++;
            queued = true;
        }
        pthread_mutex_unlock(&n->tx_lock);
        if (queued) {
            slirp_wake(n);
        }
        return queued;
    }
#endif

    if (!n->iface) {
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
        if (n->shared_rx_pending) {
            __atomic_store_n(n->shared_rx_pending, 0u, __ATOMIC_RELEASE);
        }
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
    if (n->shared_rx_pending) {
        __atomic_store_n(n->shared_rx_pending, n->rx_count, __ATOMIC_RELEASE);
    }
    pthread_mutex_unlock(&n->rx_lock);
    return len;
}
