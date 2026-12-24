/*
 * Userspace stream-only virtio-vsock with a hybrid-vsock TCP listener.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qapi/error.h"
#include "qemu/iov.h"
#include "qemu/main-loop.h"
#include "qemu/module.h"
#include "qemu/queue.h"
#include "qemu/timer.h"
#include "hw/qdev-properties.h"
#include "hw/virtio/virtio.h"
#include "hw/virtio/virtio-pci.h"
#include "io/net-listener.h"
#include "migration/vmstate.h"
#include "standard-headers/linux/virtio_vsock.h"

#define TYPE_VIRTIO_VSOCK_USER "virtio-vsock-user"
OBJECT_DECLARE_SIMPLE_TYPE(VSockUser, VIRTIO_VSOCK_USER)

#define VSOCK_HOST_CID 2
#define VSOCK_WINDOW (1024 * 1024)
#define VSOCK_CHUNK (64 * 1024)
#define VSOCK_PENDING_MAX (4 * VSOCK_WINDOW)
#define VSOCK_FIRST_PORT (1024 * 1024)
#define VSOCK_TIMEOUT_MS 10000
/*
 * A REQUEST that reaches an iOS socket between its bind() and listen() makes the kernel drop that
 * socket (vsock_put_message in XNU's bsd/kern/vsock_domain.c). listen() still succeeds, and every
 * connection to the port is refused until the program starts again: vphoned out of reach for the
 * whole run. So a REQUEST waits until the port has been seen bound this long ago, which leaves time
 * for the listen(): milliseconds as a rule, but over 100 at some starts. A CREDIT_UPDATE tells:
 * it changes nothing on a bound socket and gets no answer there, and is answered with RST where
 * there is none. A second one, to a port that nobody binds, is always answered, and in order: its
 * RST coming first means a bound port.
 */
#define VSOCK_SETTLE_MS 3000
#define VSOCK_UNBOUND_PORT 0xfffffff0u

G_STATIC_ASSERT(sizeof(struct virtio_vsock_hdr) == 44);

typedef struct VSockPacket {
    struct virtio_vsock_hdr hdr;
    size_t offset;
    QTAILQ_ENTRY(VSockPacket) next;
    uint8_t data[];
} VSockPacket;

typedef enum VSockState {
    VSOCK_COMMAND,
    VSOCK_PROBING,
    VSOCK_SETTLING,
    VSOCK_CONNECTING,
    VSOCK_CONNECTED,
    VSOCK_DRAINING,
} VSockState;

typedef struct VSockConnection {
    VSockUser *dev;
    QIOChannelSocket *sioc;
    guint watch;
    QEMUTimer *timer;
    VSockState state;
    uint32_t host_port;
    uint32_t guest_port;
    uint32_t peer_alloc;
    uint32_t peer_fwd;
    /* tx_cnt includes TCP bytes reserved in the pending RX packet queue. */
    uint32_t tx_cnt;
    /* Only payload actually written to TCP advances fwd_cnt (never the OK). */
    uint32_t fwd_cnt;
    uint32_t last_fwd;
    bool credit_requested;
    char command[64];
    size_t command_len;
    char reply[32];
    size_t reply_len;
    size_t reply_offset;
    GByteArray *output;
    QTAILQ_ENTRY(VSockConnection) next;
} VSockConnection;

struct VSockUser {
    VirtIODevice parent_obj;
    uint64_t guest_cid;
    uint16_t host_port;
    char *host_addr;
    bool debug;
    uint32_t settle_ms;
    uint32_t next_port;
    size_t pending_bytes;
    QIONetListener *listener;
    VirtQueue *rx;
    /* Guest ports seen bound and not unbound since: the time, in ms, when they were first. */
    GHashTable *open_ports;
    QTAILQ_HEAD(, VSockConnection) connections;
    QTAILQ_HEAD(, VSockPacket) packets;
};

static void vsock_watch(VSockConnection *c);
static void vsock_flush_rx(VSockUser *s);

static bool vsock_ready(VSockUser *s)
{
    VirtIODevice *vdev = VIRTIO_DEVICE(s);

    return vdev->vm_running &&
           (vdev->status & VIRTIO_CONFIG_S_DRIVER_OK) &&
           !virtio_device_disabled(vdev) && virtio_queue_ready(s->rx);
}

static void vsock_debug(VSockUser *s, const char *direction,
                        const struct virtio_vsock_hdr *h)
{
    if (s->debug && le16_to_cpu(h->op) != VIRTIO_VSOCK_OP_RW) {
        fprintf(stderr, "vsock %" PRId64 " %s %" PRIu64 ":%u -> %" PRIu64
                ":%u op=%u flags=%u alloc=%u fwd=%u\n",
                qemu_clock_get_ms(QEMU_CLOCK_REALTIME), direction,
                le64_to_cpu(h->src_cid), le32_to_cpu(h->src_port),
                le64_to_cpu(h->dst_cid), le32_to_cpu(h->dst_port),
                le16_to_cpu(h->op), le32_to_cpu(h->flags),
                le32_to_cpu(h->buf_alloc), le32_to_cpu(h->fwd_cnt));
    }
}

/* Packets own their contents: a closing connection can be freed immediately. */
static void vsock_packet(VSockUser *s, uint64_t cid, uint32_t host_port,
                         uint32_t guest_port, uint16_t type, uint16_t op,
                         uint32_t flags, uint32_t fwd, const void *data,
                         size_t len)
{
    VSockPacket *p = g_malloc0(sizeof(*p) + len);

    p->hdr = (struct virtio_vsock_hdr) {
        .src_cid = cpu_to_le64(VSOCK_HOST_CID),
        .dst_cid = cpu_to_le64(cid),
        .src_port = cpu_to_le32(host_port),
        .dst_port = cpu_to_le32(guest_port),
        .len = cpu_to_le32(len),
        .type = cpu_to_le16(type),
        .op = cpu_to_le16(op),
        .flags = cpu_to_le32(flags),
        .buf_alloc = cpu_to_le32(VSOCK_WINDOW),
        .fwd_cnt = cpu_to_le32(fwd),
    };
    if (len) {
        memcpy(p->data, data, len);
    }
    vsock_debug(s, "send", &p->hdr);
    QTAILQ_INSERT_TAIL(&s->packets, p, next);
    s->pending_bytes += len;
    vsock_flush_rx(s);
}

static void vsock_send(VSockConnection *c, uint16_t op, uint32_t flags,
                       const void *data, size_t len)
{
    c->last_fwd = c->fwd_cnt;
    vsock_packet(c->dev, c->dev->guest_cid, c->host_port, c->guest_port,
                 VIRTIO_VSOCK_TYPE_STREAM, op, flags, c->fwd_cnt, data, len);
}

static void vsock_free(VSockConnection *c)
{
    Error *err = NULL;

    if (c->watch) {
        g_source_remove(c->watch);
    }
    timer_free(c->timer);
    qio_channel_shutdown(QIO_CHANNEL(c->sioc), QIO_CHANNEL_SHUTDOWN_BOTH, NULL);
    qio_channel_close(QIO_CHANNEL(c->sioc), &err);
    if (err) {
        if (c->dev->debug) {
            fprintf(stderr, "vsock close: %s\n", error_get_pretty(err));
        }
        error_free(err);
    }
    object_unref(OBJECT(c->sioc));
    g_byte_array_unref(c->output);
    QTAILQ_REMOVE(&c->dev->connections, c, next);
    g_free(c);
}

static void vsock_tcp_close(VSockConnection *c)
{
    if (c->state == VSOCK_CONNECTED || c->state == VSOCK_CONNECTING) {
        vsock_send(c, VIRTIO_VSOCK_OP_SHUTDOWN,
                   VIRTIO_VSOCK_SHUTDOWN_RCV | VIRTIO_VSOCK_SHUTDOWN_SEND,
                   NULL, 0);
        vsock_send(c, VIRTIO_VSOCK_OP_RST, 0, NULL, 0);
    }
    vsock_free(c);
}

static void vsock_request(VSockConnection *c)
{
    c->state = VSOCK_CONNECTING;
    timer_mod(c->timer, qemu_clock_get_ms(QEMU_CLOCK_REALTIME) +
              VSOCK_TIMEOUT_MS);
    vsock_send(c, VIRTIO_VSOCK_OP_REQUEST, 0, NULL, 0);
}

/* The time to wait before a REQUEST to a port seen bound, 0 for none; -1 when it was not seen. */
static int64_t vsock_settling(VSockConnection *c)
{
    gpointer since = g_hash_table_lookup(c->dev->open_ports,
                                         GUINT_TO_POINTER(c->guest_port));

    if (!since) {
        return -1;
    }
    return MAX(0, (int64_t)(intptr_t)since + c->dev->settle_ms -
                  qemu_clock_get_ms(QEMU_CLOCK_REALTIME));
}

static void vsock_probe(VSockConnection *c)
{
    c->state = VSOCK_PROBING;
    timer_mod(c->timer, qemu_clock_get_ms(QEMU_CLOCK_REALTIME) +
              VSOCK_TIMEOUT_MS);
    vsock_send(c, VIRTIO_VSOCK_OP_CREDIT_UPDATE, 0, NULL, 0);
    vsock_packet(c->dev, c->dev->guest_cid, c->host_port, VSOCK_UNBOUND_PORT,
                 VIRTIO_VSOCK_TYPE_STREAM, VIRTIO_VSOCK_OP_CREDIT_UPDATE,
                 0, 0, NULL, 0);
}

static void vsock_timeout(void *opaque)
{
    VSockConnection *c = opaque;
    BQL_LOCK_GUARD();

    if (c->state == VSOCK_SETTLING) {
        vsock_request(c);
        return;
    }
    /* Also bounds idle CONNECT lines. */
    vsock_tcp_close(c);
}

static uint32_t vsock_credit(VSockConnection *c)
{
    uint32_t outstanding = c->tx_cnt - c->peer_fwd;

    /* Unsigned subtraction deliberately handles the 32-bit counter wrap. */
    return outstanding < c->peer_alloc ? c->peer_alloc - outstanding : 0;
}

static void vsock_flush_rx(VSockUser *s)
{
    VirtIODevice *vdev = VIRTIO_DEVICE(s);
    VSockPacket *p;
    bool notify = false;

    if (!vsock_ready(s)) {
        return;
    }
    while ((p = QTAILQ_FIRST(&s->packets))) {
        VirtQueueElement *elem = virtqueue_pop(s->rx, sizeof(*elem));
        struct virtio_vsock_hdr h = p->hdr;
        size_t capacity, len, remaining;

        if (!elem) {
            break;
        }
        capacity = iov_size(elem->in_sg, elem->in_num);
        remaining = le32_to_cpu(h.len) - p->offset;
        if (capacity < sizeof(h) ||
            (remaining && capacity == sizeof(h))) {
            virtqueue_push(s->rx, elem, 0);
            g_free(elem);
            virtio_error(vdev, "virtio-vsock-user: RX buffer too small");
            break;
        }
        len = MIN(remaining, capacity - sizeof(h));
        h.len = cpu_to_le32(len);
        iov_from_buf(elem->in_sg, elem->in_num, 0, &h, sizeof(h));
        iov_from_buf(elem->in_sg, elem->in_num, sizeof(h),
                     p->data + p->offset, len);
        virtqueue_push(s->rx, elem, sizeof(h) + len);
        g_free(elem);
        notify = true;
        p->offset += len;
        s->pending_bytes -= len;
        if (len == remaining) {
            QTAILQ_REMOVE(&s->packets, p, next);
            g_free(p);
        }
    }
    if (notify) {
        virtio_notify(vdev, s->rx);
    }
}

static void vsock_refresh(VSockUser *s)
{
    VSockConnection *c;

    QTAILQ_FOREACH(c, &s->connections, next) {
        vsock_watch(c);
    }
}

static void vsock_rx(VirtIODevice *vdev, VirtQueue *vq)
{
    VSockUser *s = VIRTIO_VSOCK_USER(vdev);

    vsock_flush_rx(s);
    vsock_refresh(s);
}

/* Return false only when the connection was freed. */
static bool vsock_write(VSockConnection *c)
{
    ssize_t n;

    if (c->reply_offset < c->reply_len) {
        n = qio_channel_write(QIO_CHANNEL(c->sioc),
                              c->reply + c->reply_offset,
                              c->reply_len - c->reply_offset, NULL);
        if (n == QIO_CHANNEL_ERR_BLOCK) {
            return true;
        }
        if (n <= 0) {
            vsock_tcp_close(c);
            return false;
        }
        c->reply_offset += n;
        if (c->reply_offset < c->reply_len) {
            return true;
        }
    }
    if (c->output->len) {
        n = qio_channel_write(QIO_CHANNEL(c->sioc),
                              (char *)c->output->data, c->output->len, NULL);
        if (n == QIO_CHANNEL_ERR_BLOCK) {
            return true;
        }
        if (n <= 0) {
            vsock_tcp_close(c);
            return false;
        }
        g_byte_array_remove_range(c->output, 0, n);
        c->fwd_cnt += n;
        if (c->state == VSOCK_CONNECTED &&
            (uint32_t)(c->fwd_cnt - c->last_fwd) >= VSOCK_WINDOW / 2) {
            vsock_send(c, VIRTIO_VSOCK_OP_CREDIT_UPDATE, 0, NULL, 0);
        }
    }
    if (c->state == VSOCK_DRAINING && !c->output->len) {
        vsock_free(c);
        return false;
    }
    return true;
}

static bool vsock_command(VSockConnection *c)
{
    /* Read exactly through newline, leaving pipelined stream bytes in TCP. */
    for (unsigned int i = 0; i < sizeof(c->command); i++) {
        char ch;
        ssize_t n = qio_channel_read(QIO_CHANNEL(c->sioc), &ch, 1, NULL);

        if (n == QIO_CHANNEL_ERR_BLOCK) {
            return true;
        }
        if (n <= 0 || ch == '\0' ||
            c->command_len == sizeof(c->command) - 1) {
            vsock_free(c);
            return false;
        }
        if (ch == '\n') {
            uint64_t port = 0;
            const char *p = c->command + strlen("CONNECT ");

            c->command[c->command_len] = 0;
            if (!g_str_has_prefix(c->command, "CONNECT ") || !*p) {
                vsock_free(c);
                return false;
            }
            for (; *p; p++) {
                if (*p < '0' || *p > '9' ||
                    (port = port * 10 + (*p - '0')) > UINT32_MAX) {
                    vsock_free(c);
                    return false;
                }
            }
            c->guest_port = port;
            if (vsock_settling(c) == 0) {
                vsock_request(c);
            } else {
                vsock_probe(c);
            }
            return true;
        }
        c->command[c->command_len++] = ch;
    }
    return true;
}

static gboolean vsock_io(QIOChannel *ioc, GIOCondition condition,
                          gpointer opaque)
{
    VSockConnection *c = opaque;
    BQL_LOCK_GUARD();

    /* Re-arm once after this dispatch, including any credit state changes. */
    g_source_remove(c->watch);
    c->watch = 0;
    if ((condition & G_IO_OUT) && !vsock_write(c)) {
        return G_SOURCE_REMOVE;
    }
    if ((condition & G_IO_IN) && c->state == VSOCK_COMMAND) {
        if (!vsock_command(c)) {
            return G_SOURCE_REMOVE;
        }
    } else if ((condition & G_IO_IN) && c->state == VSOCK_CONNECTED) {
        char buf[VSOCK_CHUNK];
        size_t len = MIN(sizeof(buf), vsock_credit(c));

        len = MIN(len, VSOCK_PENDING_MAX - c->dev->pending_bytes);
        if (len && vsock_ready(c->dev)) {
            ssize_t n = qio_channel_read(ioc, buf, len, NULL);

            if (n != QIO_CHANNEL_ERR_BLOCK) {
                if (n <= 0) {
                    vsock_tcp_close(c);
                    return G_SOURCE_REMOVE;
                }
                c->tx_cnt += n;
                vsock_send(c, VIRTIO_VSOCK_OP_RW, 0, buf, n);
            }
        }
    }
    /* Drain readable bytes before acting on HUP. IN will report EOF later. */
    if ((condition & G_IO_ERR) ||
        ((condition & G_IO_HUP) && !(condition & G_IO_IN))) {
        vsock_tcp_close(c);
        return G_SOURCE_REMOVE;
    }
    vsock_watch(c);
    return G_SOURCE_REMOVE;
}

static void vsock_watch(VSockConnection *c)
{
    GIOCondition condition = 0;

    if (c->watch) {
        g_source_remove(c->watch);
        c->watch = 0;
    }
    if (c->state == VSOCK_COMMAND) {
        condition |= G_IO_IN;
    } else if (c->state == VSOCK_CONNECTED && vsock_ready(c->dev)) {
        if (vsock_credit(c)) {
            if (c->dev->pending_bytes < VSOCK_PENDING_MAX) {
                condition |= G_IO_IN;
            }
        } else if (!c->credit_requested) {
            c->credit_requested = true;
            vsock_send(c, VIRTIO_VSOCK_OP_CREDIT_REQUEST, 0, NULL, 0);
        }
    }
    if (c->output->len || c->reply_offset < c->reply_len) {
        condition |= G_IO_OUT;
    }
    /* No read watch at zero credit, even on platforms reporting HUP as IN. */
    if (condition) {
        c->watch = qio_channel_add_watch(QIO_CHANNEL(c->sioc),
                                         condition | G_IO_HUP | G_IO_ERR,
                                         vsock_io, c, NULL);
    }
}

static VSockConnection *vsock_find(VSockUser *s, uint32_t host_port)
{
    VSockConnection *c;

    QTAILQ_FOREACH(c, &s->connections, next) {
        if (c->host_port == host_port) {
            return c;
        }
    }
    return NULL;
}

static void vsock_accept(QIONetListener *listener, QIOChannelSocket *sioc,
                         gpointer opaque)
{
    VSockUser *s = opaque;
    VSockConnection *c;
    BQL_LOCK_GUARD();

    if (!qio_channel_set_blocking(QIO_CHANNEL(sioc), false, NULL)) {
        return;
    }
    c = g_new0(VSockConnection, 1);
    c->dev = s;
    c->sioc = sioc;
    object_ref(OBJECT(sioc));
    c->state = VSOCK_COMMAND;
    do {
        c->host_port = s->next_port++;
        if (s->next_port < VSOCK_FIRST_PORT) {
            s->next_port = VSOCK_FIRST_PORT;
        }
    } while (vsock_find(s, c->host_port));
    c->output = g_byte_array_new();
    c->timer = timer_new_ms(QEMU_CLOCK_REALTIME, vsock_timeout, c);
    timer_mod(c->timer, qemu_clock_get_ms(QEMU_CLOCK_REALTIME) +
              VSOCK_TIMEOUT_MS);
    QTAILQ_INSERT_TAIL(&s->connections, c, next);
    vsock_watch(c);
}

static void vsock_reset_reply(VSockUser *s, const struct virtio_vsock_hdr *h)
{
    /* Never reply to RST, including RST for an already destroyed stream. */
    if (le16_to_cpu(h->op) != VIRTIO_VSOCK_OP_RST) {
        vsock_packet(s, le64_to_cpu(h->src_cid), le32_to_cpu(h->dst_port),
                     le32_to_cpu(h->src_port), le16_to_cpu(h->type),
                     VIRTIO_VSOCK_OP_RST, 0, 0, NULL, 0);
    }
}

static void vsock_receive(VSockUser *s, VirtQueueElement *elem)
{
    struct virtio_vsock_hdr h;
    VSockConnection *c;
    uint32_t len;
    uint16_t op;

    if (iov_to_buf(elem->out_sg, elem->out_num, 0, &h, sizeof(h)) !=
        sizeof(h)) {
        virtio_error(VIRTIO_DEVICE(s), "virtio-vsock-user: short TX header");
        return;
    }
    vsock_debug(s, "recv", &h);
    len = le32_to_cpu(h.len);
    op = le16_to_cpu(h.op);
    if (le64_to_cpu(h.src_cid) != s->guest_cid ||
        le64_to_cpu(h.dst_cid) != VSOCK_HOST_CID) {
        return;
    }
    c = vsock_find(s, le32_to_cpu(h.dst_port));
    if (c && op == VIRTIO_VSOCK_OP_RST && c->state == VSOCK_PROBING &&
        le32_to_cpu(h.src_port) == VSOCK_UNBOUND_PORT) {
        int64_t now = qemu_clock_get_ms(QEMU_CLOCK_REALTIME);

        if (vsock_settling(c) < 0) {
            g_hash_table_insert(s->open_ports, GUINT_TO_POINTER(c->guest_port),
                                (gpointer)(intptr_t)now);
        }
        c->state = VSOCK_SETTLING;
        timer_mod(c->timer, now + vsock_settling(c));
        return;
    }
    if (!c || c->guest_port != le32_to_cpu(h.src_port) ||
        c->state == VSOCK_COMMAND || c->state == VSOCK_DRAINING ||
        le16_to_cpu(h.type) != VIRTIO_VSOCK_TYPE_STREAM) {
        vsock_reset_reply(s, &h);
        return;
    }
    if (len > iov_size(elem->out_sg, elem->out_num) - sizeof(h) ||
        (op != VIRTIO_VSOCK_OP_RW && len)) {
        vsock_send(c, VIRTIO_VSOCK_OP_RST, 0, NULL, 0);
        vsock_free(c);
        return;
    }
    c->peer_alloc = le32_to_cpu(h.buf_alloc);
    c->peer_fwd = le32_to_cpu(h.fwd_cnt);
    if (vsock_credit(c)) {
        c->credit_requested = false;
    }
    switch (op) {
    case VIRTIO_VSOCK_OP_RESPONSE:
        if (c->state != VSOCK_CONNECTING) {
            goto invalid;
        }
        c->state = VSOCK_CONNECTED;
        timer_del(c->timer);
        c->reply_len = snprintf(c->reply, sizeof(c->reply), "OK %u\n",
                                c->host_port);
        break;
    case VIRTIO_VSOCK_OP_RW:
        if (c->state != VSOCK_CONNECTED ||
            len > VSOCK_WINDOW - c->output->len) {
            goto invalid;
        }
        if (len) {
            size_t offset = c->output->len;

            g_byte_array_set_size(c->output, offset + len);
            iov_to_buf(elem->out_sg, elem->out_num, sizeof(h),
                       c->output->data + offset, len);
        }
        break;
    case VIRTIO_VSOCK_OP_CREDIT_REQUEST:
        vsock_send(c, VIRTIO_VSOCK_OP_CREDIT_UPDATE, 0, NULL, 0);
        break;
    case VIRTIO_VSOCK_OP_CREDIT_UPDATE:
        break;
    case VIRTIO_VSOCK_OP_SHUTDOWN:
        vsock_send(c, VIRTIO_VSOCK_OP_RST, 0, NULL, 0);
        /* fall through */
    case VIRTIO_VSOCK_OP_RST:
        if (c->state != VSOCK_CONNECTED) {
            g_hash_table_remove(s->open_ports,
                                GUINT_TO_POINTER(c->guest_port));
        }
        c->state = VSOCK_DRAINING;
        timer_del(c->timer);
        break;
    default:
        goto invalid;
    }
    if (vsock_write(c)) {
        vsock_watch(c);
    }
    return;

invalid:
    vsock_send(c, VIRTIO_VSOCK_OP_RST, 0, NULL, 0);
    vsock_free(c);
}

static void vsock_tx(VirtIODevice *vdev, VirtQueue *vq)
{
    VSockUser *s = VIRTIO_VSOCK_USER(vdev);
    VirtQueueElement *elem;

    if (!vsock_ready(s)) {
        return;
    }
    while ((elem = virtqueue_pop(vq, sizeof(*elem)))) {
        vsock_receive(s, elem);
        virtqueue_push(vq, elem, 0);
        g_free(elem);
        if (virtio_device_disabled(vdev)) {
            break;
        }
    }
    virtio_notify(vdev, vq);
}

static void vsock_event(VirtIODevice *vdev, VirtQueue *vq)
{
    /* No transport reset events: migration is unsupported. */
}

static void vsock_reset(VirtIODevice *vdev)
{
    VSockUser *s = VIRTIO_VSOCK_USER(vdev);
    VSockConnection *c;
    VSockPacket *p;

    while ((c = QTAILQ_FIRST(&s->connections))) {
        vsock_free(c);
    }
    while ((p = QTAILQ_FIRST(&s->packets))) {
        QTAILQ_REMOVE(&s->packets, p, next);
        g_free(p);
    }
    s->pending_bytes = 0;
    g_hash_table_remove_all(s->open_ports);
}

static void vsock_get_config(VirtIODevice *vdev, uint8_t *config)
{
    VSockUser *s = VIRTIO_VSOCK_USER(vdev);

    stq_le_p(config, s->guest_cid);
}

static uint64_t vsock_features(VirtIODevice *vdev, uint64_t features,
                               Error **errp)
{
    return BIT_ULL(VIRTIO_F_VERSION_1);
}

static int vsock_status(VirtIODevice *vdev, uint8_t status)
{
    VSockUser *s = VIRTIO_VSOCK_USER(vdev);

    vdev->status = status;
    vsock_flush_rx(s);
    vsock_refresh(s);
    return 0;
}

static void vsock_realize(DeviceState *dev, Error **errp)
{
    VSockUser *s = VIRTIO_VSOCK_USER(dev);
    VirtIODevice *vdev = VIRTIO_DEVICE(dev);

    if (s->guest_cid <= VSOCK_HOST_CID || s->guest_cid >= UINT32_MAX) {
        error_setg(errp, "guest-cid must be between 3 and 4294967294");
        return;
    }
    if (s->host_port) {
        g_autofree char *port = g_strdup_printf("%u", s->host_port);
        SocketAddress addr = {
            .type = SOCKET_ADDRESS_TYPE_INET,
            .u.inet = { .host = s->host_addr, .port = port },
        };

        s->listener = qio_net_listener_new();
        if (qio_net_listener_open_sync(s->listener, &addr, 16, errp) < 0) {
            object_unref(OBJECT(s->listener));
            s->listener = NULL;
            return;
        }
        for (size_t i = 0; i < s->listener->nsioc; i++) {
            if (!qio_channel_set_blocking(
                    QIO_CHANNEL(s->listener->sioc[i]), false, errp)) {
                qio_net_listener_disconnect(s->listener);
                object_unref(OBJECT(s->listener));
                s->listener = NULL;
                return;
            }
        }
        qio_net_listener_set_client_func(s->listener, vsock_accept, s, NULL);
    }
    s->open_ports = g_hash_table_new(NULL, NULL);
    s->settle_ms = g_getenv("VPHONE_VSOCK_SETTLE_MS") ?
                   atoi(g_getenv("VPHONE_VSOCK_SETTLE_MS")) : VSOCK_SETTLE_MS;
    s->debug = g_strcmp0(g_getenv("VPHONE_VSOCK_DEBUG"), "1") == 0;
    virtio_init(vdev, VIRTIO_ID_VSOCK, sizeof(struct virtio_vsock_config));
    s->rx = virtio_add_queue(vdev, 256, vsock_rx);
    virtio_add_queue(vdev, 256, vsock_tx);
    virtio_add_queue(vdev, 256, vsock_event);
}

static void vsock_unrealize(DeviceState *dev)
{
    VSockUser *s = VIRTIO_VSOCK_USER(dev);
    VirtIODevice *vdev = VIRTIO_DEVICE(dev);

    if (s->listener) {
        qio_net_listener_disconnect(s->listener);
        object_unref(OBJECT(s->listener));
        s->listener = NULL;
    }
    vsock_reset(vdev);
    g_clear_pointer(&s->open_ports, g_hash_table_unref);
    for (unsigned int i = 0; i < 3; i++) {
        virtio_del_queue(vdev, i);
    }
    virtio_cleanup(vdev);
}

static void vsock_init(Object *obj)
{
    VSockUser *s = VIRTIO_VSOCK_USER(obj);

    QTAILQ_INIT(&s->connections);
    QTAILQ_INIT(&s->packets);
    s->next_port = VSOCK_FIRST_PORT;
    s->host_addr = g_strdup("127.0.0.1");
}

static const Property vsock_properties[] = {
    DEFINE_PROP_UINT64("guest-cid", VSockUser, guest_cid, 3),
    DEFINE_PROP_UINT16("host-port", VSockUser, host_port, 0),
    DEFINE_PROP_STRING("host-addr", VSockUser, host_addr),
};

static const VMStateDescription vsock_vmstate = {
    .name = TYPE_VIRTIO_VSOCK_USER,
    .unmigratable = 1,
};

static void vsock_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    VirtioDeviceClass *vdc = VIRTIO_DEVICE_CLASS(klass);

    device_class_set_props(dc, vsock_properties);
    dc->vmsd = &vsock_vmstate;
    set_bit(DEVICE_CATEGORY_MISC, dc->categories);
    vdc->realize = vsock_realize;
    vdc->unrealize = vsock_unrealize;
    vdc->get_features = vsock_features;
    vdc->get_config = vsock_get_config;
    vdc->set_status = vsock_status;
    vdc->reset = vsock_reset;
}

static const TypeInfo vsock_info = {
    .name = TYPE_VIRTIO_VSOCK_USER,
    .parent = TYPE_VIRTIO_DEVICE,
    .instance_size = sizeof(VSockUser),
    .instance_init = vsock_init,
    .class_init = vsock_class_init,
};

/* PCI transport, deliberately modern-only. */
#define TYPE_VIRTIO_VSOCK_USER_PCI "virtio-vsock-user-pci-base"
typedef struct VSockUserPCI {
    VirtIOPCIProxy parent_obj;
    VSockUser vdev;
} VSockUserPCI;

DECLARE_INSTANCE_CHECKER(VSockUserPCI, VIRTIO_VSOCK_USER_PCI,
                         TYPE_VIRTIO_VSOCK_USER_PCI)

static void vsock_pci_realize(VirtIOPCIProxy *proxy, Error **errp)
{
    VSockUserPCI *s = VIRTIO_VSOCK_USER_PCI(proxy);

    virtio_pci_force_virtio_1(proxy);
    qdev_realize(DEVICE(&s->vdev), BUS(&proxy->bus), errp);
}

static void vsock_pci_init(Object *obj)
{
    VSockUserPCI *s = VIRTIO_VSOCK_USER_PCI(obj);

    virtio_instance_init_common(obj, &s->vdev, sizeof(s->vdev),
                                TYPE_VIRTIO_VSOCK_USER);
}

static const Property vsock_pci_properties[] = {
    DEFINE_PROP_UINT32("vectors", VirtIOPCIProxy, nvectors, 3),
};

static void vsock_pci_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    VirtioPCIClass *vpc = VIRTIO_PCI_CLASS(klass);
    PCIDeviceClass *pc = PCI_DEVICE_CLASS(klass);

    vpc->realize = vsock_pci_realize;
    device_class_set_props(dc, vsock_pci_properties);
    set_bit(DEVICE_CATEGORY_MISC, dc->categories);
    pc->vendor_id = PCI_VENDOR_ID_REDHAT_QUMRANET;
    pc->device_id = PCI_DEVICE_ID_VIRTIO_VSOCK;
    pc->revision = 0;
    pc->class_id = PCI_CLASS_COMMUNICATION_OTHER;
}

static const VirtioPCIDeviceTypeInfo vsock_pci_info = {
    .base_name = TYPE_VIRTIO_VSOCK_USER_PCI,
    .generic_name = "virtio-vsock-user-pci",
    .instance_size = sizeof(VSockUserPCI),
    .instance_init = vsock_pci_init,
    .class_init = vsock_pci_class_init,
};

static void vsock_register_types(void)
{
    type_register_static(&vsock_info);
    virtio_pci_types_register(&vsock_pci_info);
}

type_init(vsock_register_types)
