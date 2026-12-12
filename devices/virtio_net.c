#include "virtio_net.h"

#include <stdlib.h>
#include <string.h>

#define F_CSUM (1ull << 0)
#define F_GUEST_CSUM (1ull << 1)
#define F_MAC (1ull << 5)
#define F_STATUS (1ull << 16)
#define RXQ 0
#define TXQ 1
#define HDR_LEN 12 /* virtio_net_hdr with num_buffers (VERSION_1) */
#define HDR_F_NEEDS_CSUM 1
#define HDR_F_DATA_VALID 2
#define MAX_FRAME 65550

/* Complete a guest-offloaded partial TCP/UDP checksum (VIRTIO_NET_HDR_F_NEEDS_CSUM)
   in native host code so the emulated guest CPU doesn't have to checksum every frame. */
static void complete_tx_csum(uint8_t *frame, uint32_t len, uint16_t start, uint16_t off) {
    if ((uint32_t)start >= len || (uint32_t)start + (uint32_t)off + 2 > len) return;
    const uint8_t *p = frame + start;
    uint32_t n = len - start;
    uint32_t s = 0, i = 0;
    for (; i + 1 < n; i += 2) s += ((uint32_t)p[i] << 8) | p[i + 1];
    if (i < n) s += (uint32_t)p[i] << 8;
    while (s >> 16) s = (s & 0xffffu) + (s >> 16);
    uint16_t csum = (uint16_t)~s;
    if (csum == 0) csum = 0xffffu; /* required for UDP (RFC 768) and equivalent to 0 in TCP */
    frame[start + off] = (uint8_t)(csum >> 8);
    frame[start + off + 1] = (uint8_t)csum;
}

static int rx_is_ipv4_l4(const uint8_t *frame, uint32_t len) {
    if (len < 14 + 20 || frame[12] != 0x08 || frame[13] != 0x00) return 0;
    const uint8_t *ip = frame + 14;
    uint32_t ihl = (uint32_t)(ip[0] & 0x0f) * 4;
    if ((ip[0] >> 4) != 4 || ihl < 20 || len < 14 + ihl) return 0;
    uint16_t frag = (uint16_t)((uint32_t)ip[6] << 8 | ip[7]);
    if (frag & 0x3fffu) return 0;
    return ip[9] == 6 || ip[9] == 17;
}

static void notify(HvVirtio *v, int q) {
    HvVirtioNet *n = v->dev;
    if (q == RXQ) {
        if (n->rx_ready) n->rx_ready(n->opaque);
        return;
    }
    if (q != TXQ) return;
    HvVirtqElem e;
    static uint8_t raw[HDR_LEN + MAX_FRAME];
    int any = 0;
    while (hv_virtq_pop(v, q, &e) > 0) {
        uint32_t total = hv_virtq_read(v, &e, 0, raw, sizeof raw);
        if (total > HDR_LEN) {
            uint8_t *frame = raw + HDR_LEN;
            uint32_t len = total - HDR_LEN;
            if (raw[0] & HDR_F_NEEDS_CSUM) {
                uint16_t csum_start = (uint16_t)(raw[6] | ((uint16_t)raw[7] << 8));
                uint16_t csum_offset = (uint16_t)(raw[8] | ((uint16_t)raw[9] << 8));
                complete_tx_csum(frame, len, csum_start, csum_offset);
            }
            if (n->transmit) n->transmit(n->opaque, frame, len);
        }
        n->tx_frames++;
        hv_virtq_push(v, q, &e, 0);
        any = 1;
    }
    if (any) {
        if (n->tx_done) n->tx_done(n->opaque);
        hv_virtio_interrupt(v);
    }
}

static int receive_one(HvVirtioNet *n, const uint8_t *frame, uint32_t len, int raise_irq) {
    HvVirtio *v = &n->vio;
    HvVirtqElem e;
    if (!(v->status & 4) || !v->q[RXQ].enabled || hv_virtq_pop(v, RXQ, &e) <= 0) return 0;
    if (hv_virtq_writable(&e) < HDR_LEN + len) { /* too small for it: drop the frame, return the buffer */
        hv_virtq_push(v, RXQ, &e, 0);
        if (raise_irq) hv_virtio_interrupt(v);
        n->rx_dropped++;
        return 1;
    }
    uint8_t hdr[HDR_LEN] = {0};
    if ((v->driver_features & F_GUEST_CSUM) && rx_is_ipv4_l4(frame, len)) hdr[0] = HDR_F_DATA_VALID;
    hdr[10] = 1; /* num_buffers */
    hv_virtq_write(v, &e, 0, hdr, HDR_LEN);
    hv_virtq_write(v, &e, HDR_LEN, frame, len);
    hv_virtq_push(v, RXQ, &e, HDR_LEN + len);
    if (raise_irq) hv_virtio_interrupt(v);
    n->rx_frames++;
    return 1;
}

int hv_virtio_net_receive(HvVirtioNet *n, const uint8_t *frame, uint32_t len) {
    return receive_one(n, frame, len, 1);
}

int hv_virtio_net_receive_noirq(HvVirtioNet *n, const uint8_t *frame, uint32_t len) {
    return receive_one(n, frame, len, 0);
}

void hv_virtio_net_irq(HvVirtioNet *n) {
    if (n) hv_virtio_interrupt(&n->vio);
}

HvVirtioNet *hv_virtio_net_create(HvMachine *m, HvPcie *bus, const uint8_t mac[6]) {
    HvVirtioNet *n = calloc(1, sizeof *n);
    HvVirtio *v = &n->vio;
    uint64_t features = F_MAC | F_STATUS;
    if (!getenv("HV_NET_NO_CSUM")) features |= F_CSUM | F_GUEST_CSUM;
    hv_virtio_init(v, m, 1, 0x020000, 2, features);
    v->dev = n;
    v->notify = notify;
    memcpy(v->config, mac, 6);
    uint16_t status = 1, pairs = 1; /* link up */
    memcpy(v->config + 6, &status, 2);
    memcpy(v->config + 8, &pairs, 2);
    v->config_len = 12;
    hv_pcie_attach(bus, &v->pci);
    return n;
}

/* The cable out (up = 0) or back in: the guest is told its configuration changed. Device lock held. */
void hv_virtio_net_set_link(HvVirtioNet *n, int up) {
    if (!n) return;
    uint16_t status = up ? 1 : 0;
    memcpy(n->vio.config + 6, &status, 2);
    hv_virtio_config_changed(&n->vio);
}
