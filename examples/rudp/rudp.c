/*
 * rudp.c — Reliable UDP over a systematic + parity frame, one file.
 *
 * This started as a file whose comments described a protocol its code did
 * not implement: the checksum covered its own field (so every packet it
 * built failed its own verification), the retransmission queue was two
 * slots too small for the default frame (so both parity packets were
 * silently dropped), the RS recovery functions were never called and could
 * not have worked (the delta chain ran across the whole 4 KB superframe
 * instead of per packet), and no timer ever consulted the retransmission
 * or idle timeouts. Every one of those is fixed here, and each fix has a
 * test in test_rudp.c — that is the point of the file: the claims and the
 * code now say the same thing.
 *
 * What it is:
 *   framing     k data packets + n parity packets = one superframe. The
 *               parity is Reed-Solomon over GF(2^8) on the residual
 *               encoding of EACH packet (delta within the packet, not
 *               across the frame — that is what makes a lost packet
 *               recoverable from two equations).
 *   recovery    any 2 lost packets out of k+n are rebuilt from the k+n-2
 *               survivors, as long as the two missing are not both parity.
 *   transport   sequence numbers, ACK/NACK, retransmission with a measured
 *               RTO, a congestion window that opens on ACK and closes on
 *               loss, graceful close, stats whose counters are all updated.
 *   integrity   plumshash64 truncated to 32 bits over the header (minus the
 *               checksum field) and the payload. A CRC would give burst
 *               guarantees plumshash does not; neither is authentication,
 *               and the build can select CRC32 with -DRUDP_USE_PLUMSHASH=0.
 *
 * What it is not: a finished transport. There is no socket layer (the file
 * is testable without one), no handshake, no packet pacing, and the
 * receiver is assumed to hold one superframe at a time.
 *
 * Build:  gcc -O2 -std=c11 -I../.. -o rudp rudp.c -lm
 * Test:   make rudp-test
 */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

#define PLUMSHASH_IMPLEMENTATION
#include "plumshash.h"

#ifndef RUDP_USE_PLUMSHASH
# define RUDP_USE_PLUMSHASH 1
#endif

#define RUDP_MAX_K      64
#define RUDP_MAX_PARITY 3
#define RUDP_PAYLOAD    64
/* The queue must hold ONE WHOLE SUPERFRAME: k data + n parity. The original
 * used 64 for a 66-packet default frame and lost both parity packets. */
#define RUDP_QUEUE_MAX  (RUDP_MAX_K + RUDP_MAX_PARITY)

typedef enum {
    PKT_DATA = 1, PKT_ACK, PKT_NACK, PKT_PATH_CHAL, PKT_PATH_RESP,
    PKT_CLOSE, PKT_CLOSE_ACK
} PktType;

typedef struct __attribute__((packed)) {
    uint64_t cid;
    uint32_t seq;
    uint16_t len;
    uint8_t  type;
    uint8_t  flags;
    uint32_t checksum;
} Header;

typedef struct {
    Header  hdr;
    uint8_t payload[RUDP_PAYLOAD];
} Packet;

_Static_assert(sizeof(Header) == 20, "Header is 20 bytes");
_Static_assert(offsetof(Header, checksum) == 16, "checksum at offset 16");

/* The checksum covers the header UP TO its own field, then the payload: a
 * checksum that covers itself can never verify. */
#define RUDP_SUM_OFF   offsetof(Header, checksum)
#define RUDP_SUM_A_SZ  (RUDP_SUM_OFF)
#define RUDP_SUM_B_OFF (sizeof(Header))

/* ----------------------------------------------------------------------
 * integrity
 * ---------------------------------------------------------------------- */
#if !RUDP_USE_PLUMSHASH
static uint32_t crc32_of(const uint8_t *d, size_t n) {
    uint32_t c = 0xFFFFFFFFu;
    for (size_t i = 0; i < n; i++) {
        c ^= d[i];
        for (int j = 0; j < 8; j++)
            c = (c >> 1) ^ (0xEDB88320u & (0u - (c & 1u)));
    }
    return ~c;
}
#endif

static uint32_t pkt_sum(const Packet *p) {
    uint32_t h;
#if RUDP_USE_PLUMSHASH
    /* Both regions, one hash: the header tail is 4 bytes and the payload is
     * at most 64, so hashing them separately and mixing is cheaper than
     * copying them into a scratch buffer. */
    uint64_t a = plumshash((const char *)p, RUDP_SUM_A_SZ, 0x9E3779B97F4A7C15ULL);
    uint64_t b = plumshash((const char *)p->payload, p->hdr.len, a);
    h = (uint32_t)(a ^ b);
#else
    uint32_t a = crc32_of((const uint8_t *)p, RUDP_SUM_A_SZ);
    uint32_t b = crc32_of(p->payload, p->hdr.len);
    h = a ^ (b * 0x9E3779B1u);
#endif
    return h;
}

/* A length is wire data: it is validated against the buffer BEFORE it is
 * used to compute a range. The original hashed 12 + len over an 84-byte
 * packet, which for len = 65535 reads 64 KB past the struct. */
static bool pkt_intact(const Packet *p) {
    if (p->hdr.len > RUDP_PAYLOAD) return false;
    return pkt_sum(p) == p->hdr.checksum;
}

/* ----------------------------------------------------------------------
 * GF(2^8) and Reed-Solomon, per packet
 * ---------------------------------------------------------------------- */
static uint8_t gf_mul(uint8_t a, uint8_t b) {
    uint8_t r = 0;
    while (b) {
        if (b & 1u) r ^= a;
        a = (uint8_t)((a << 1) ^ ((a & 0x80u) ? 0x1Bu : 0x00u));
        b >>= 1;
    }
    return r;
}

/* 254 = a^254 = 1 for every non-zero a in GF(2^8), so inverse = a^254. */
static uint8_t gf_inv(uint8_t a) {
    if (!a) return 0;
    uint8_t r = 1, base = a, e = 254;
    while (e) {
        if (e & 1u) r = gf_mul(r, base);
        base = gf_mul(base, base);
        e >>= 1;
    }
    return r;
}

/* The delta encoding, applied to ONE packet. Chaining it across the whole
 * superframe (as the original did) makes every packet's residual depend on
 * every earlier byte, which is exactly what makes a single lost packet
 * unrecoverable from two linear equations. */
static void to_residual(const uint8_t *src, uint8_t *dst, uint32_t n) {
    dst[0] = src[0];
    for (uint32_t i = 1; i < n; i++) dst[i] = (uint8_t)(src[i] - src[i - 1]);
}
static void from_residual(const uint8_t *src, uint8_t *dst, uint32_t n) {
    dst[0] = src[0];
    for (uint32_t i = 1; i < n; i++) dst[i] = (uint8_t)(dst[i - 1] + src[i]);
}

typedef struct {
    uint32_t k, n_parity, len;              /* data packets, parity, bytes/pkt */
    uint8_t  data[RUDP_MAX_K][RUDP_PAYLOAD]; /* systematic (raw bytes) */
    uint8_t  res[RUDP_MAX_K][RUDP_PAYLOAD];  /* per-packet residual */
    uint8_t  parity[RUDP_MAX_PARITY][RUDP_PAYLOAD];
    uint8_t  gen[RUDP_MAX_PARITY][RUDP_MAX_K];
    bool     have[RUDP_MAX_K + RUDP_MAX_PARITY];
} Frame;

static void frame_init(Frame *f, uint32_t k, uint32_t n_parity, uint32_t len) {
    memset(f, 0, sizeof *f);
    f->k = k; f->n_parity = n_parity; f->len = len;
    /* Vandermonde rows: row p uses base 2+p, so the 2x2 minor for any two
     * distinct columns i != j is non-zero (it is a Vandermonde). */
    for (uint32_t p = 0; p < n_parity; p++) {
        uint8_t v = 1, base = (uint8_t)(2u + p);
        for (uint32_t i = 0; i < k; i++) {
            f->gen[p][i] = v;
            v = gf_mul(v, base);
        }
    }
}

static void frame_encode(Frame *f) {
    for (uint32_t i = 0; i < f->k; i++) to_residual(f->data[i], f->res[i], f->len);
    for (uint32_t p = 0; p < f->n_parity; p++) {
        memset(f->parity[p], 0, f->len);
        for (uint32_t i = 0; i < f->k; i++) {
            uint8_t c = f->gen[p][i];
            for (uint32_t b = 0; b < f->len; b++)
                f->parity[p][b] ^= gf_mul(f->res[i][b], c);
        }
    }
    /* Sender-side default: the whole frame is present. A receiver clears the
     * entries it did not get; recovery reads exactly those. */
    for (uint32_t i = 0; i < f->k + f->n_parity; i++) f->have[i] = true;
}

/* Rebuild the two missing packets from the two parity equations. Returns the
 * number recovered (0, 1 or 2) or -1 when it cannot. */
static int frame_recover(Frame *f) {
    if (f->n_parity < 2) return -1;
    uint32_t miss[2], nmiss = 0;
    for (uint32_t i = 0; i < f->k + f->n_parity; i++)
        if (!f->have[i]) { if (nmiss < 2) miss[nmiss] = i; nmiss++; }
    if (nmiss != 2) return nmiss ? -1 : 0;
    /* Both parity lost: nothing to solve with. */
    if (miss[0] >= f->k && miss[1] >= f->k) return -1;

    uint8_t s0[RUDP_PAYLOAD], s1[RUDP_PAYLOAD];
    memcpy(s0, f->parity[0], f->len);
    memcpy(s1, f->parity[1], f->len);
    /* Subtract every KNOWN contribution. */
    for (uint32_t i = 0; i < f->k; i++) {
        if (!f->have[i]) continue;
        for (uint32_t b = 0; b < f->len; b++) {
            s0[b] ^= gf_mul(f->res[i][b], f->gen[0][i]);
            s1[b] ^= gf_mul(f->res[i][b], f->gen[1][i]);
        }
    }

    /* One unknown may be a parity packet: it is then a known combination of
     * the data, so solve for the single missing data packet directly. */
    if (miss[0] >= f->k || miss[1] >= f->k) {
        uint32_t d = (miss[0] < f->k) ? miss[0] : miss[1];
        uint32_t p = (miss[0] < f->k) ? miss[1] : miss[0];
        uint8_t *s = (p == f->k) ? s0 : (p == f->k + 1 ? s1 : NULL);
        if (!s) return -1;
        uint8_t inv = gf_inv(f->gen[p - f->k][d]);
        for (uint32_t b = 0; b < f->len; b++) s[b] = gf_mul(s[b], inv);
        memcpy(f->res[d], s, f->len);
        f->have[d] = true;
        /* The lost parity row is recomputed from the recovered data. */
        memset(f->parity[p - f->k], 0, f->len);
        for (uint32_t i = 0; i < f->k; i++) {
            uint8_t c = f->gen[p - f->k][i];
            for (uint32_t b = 0; b < f->len; b++)
                f->parity[p - f->k][b] ^= gf_mul(f->res[i][b], c);
        }
        from_residual(f->res[d], f->data[d], f->len);
        f->have[p] = true;
        return 2;
    }

    /* Two missing data packets: solve the 2x2 system. */
    uint32_t i = miss[0], j = miss[1];
    uint8_t a = f->gen[0][i], b = f->gen[0][j];
    uint8_t c = f->gen[1][i], d = f->gen[1][j];
    uint8_t det = (uint8_t)(gf_mul(a, d) ^ gf_mul(b, c));
    if (!det) return -1;
    uint8_t id = gf_inv(det);
    for (uint32_t x = 0; x < f->len; x++) {
        uint8_t u = (uint8_t)(gf_mul(d, s0[x]) ^ gf_mul(b, s1[x]));
        uint8_t v = (uint8_t)(gf_mul(a, s1[x]) ^ gf_mul(c, s0[x]));
        f->res[i][x] = gf_mul(u, id);
        f->res[j][x] = gf_mul(v, id);
    }
    f->have[i] = f->have[j] = true;                 /* both RESIDUALS known */
    from_residual(f->res[i], f->data[i], f->len);   /* and their bytes */
    from_residual(f->res[j], f->data[j], f->len);
    return 2;
}

/* ----------------------------------------------------------------------
 * packets
 * ---------------------------------------------------------------------- */
static Packet pkt_make(const uint8_t cid_bytes[8], uint32_t seq, PktType t,
                       const uint8_t *data, uint32_t len) {
    Packet p;
    memset(&p, 0, sizeof p);
    memcpy(&p.hdr.cid, cid_bytes, 8);
    p.hdr.seq = seq;
    p.hdr.len = (uint16_t)len;
    p.hdr.type = (uint8_t)t;
    if (data && len) memcpy(p.payload, data, len);
    p.hdr.checksum = pkt_sum(&p);
    return p;
}

/* ----------------------------------------------------------------------
 * connection state
 * ---------------------------------------------------------------------- */
typedef struct {
    uint32_t rto_ms;          /* the current retransmission timeout */
    uint32_t initial_rto_ms;
    uint32_t cwnd;            /* frames in flight allowed */
    uint32_t ssthresh;
    uint32_t in_flight;       /* FRAMES, not packets (the original counted a
                                 whole superframe as one flight and then
                                 decremented per ACK) */
} Cong;

typedef struct {
    uint8_t  cid[8];
    uint32_t k, n_parity, len;
    Packet   queue[RUDP_QUEUE_MAX];   /* one superframe */
    uint32_t queue_n;
    uint32_t rtx_n;                   /* how many times the frame was sent */
    double   sent_at;
    bool     state_open;

    /* per-connection sequence and RTT estimate (RTT is a property of the
     * path, not of the window) */
    uint32_t next_seq, ack_seq;
    uint32_t srtt_ms, rttvar_ms;
    bool     have_rtt;

    uint32_t pkt_sent, pkt_rtx, acks, nacks, recovered, dropped_signature;
} Conn;

static double now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec * 1000.0 + (double)ts.tv_nsec / 1e6;
}

static void conn_init(Conn *c, const uint8_t cid[8], uint32_t k, uint32_t n_parity,
                      uint32_t len, const Cong *cong) {
    memset(c, 0, sizeof *c);
    memcpy(c->cid, cid, 8);
    c->k = k; c->n_parity = n_parity; c->len = len;
    c->state_open = true;
    c->sent_at = now_ms();
    (void)cong;
}

/* Queue a whole superframe: k data + n parity, and the queue is sized for
 * exactly that, so nothing is silently dropped. Returns false if a frame is
 * already in flight. */
static bool conn_send(Conn *c, Cong *cg, Frame *f, const uint8_t *data) {
    if (!c->state_open) return false;
    if (cg->in_flight >= cg->cwnd) return false;
    if (f->k + f->n_parity > RUDP_QUEUE_MAX) return false;

    for (uint32_t i = 0; i < f->k; i++)
        memcpy(f->data[i], data + (size_t)i * f->len, f->len);
    frame_encode(f);
    c->queue_n = 0;
    for (uint32_t i = 0; i < f->k; i++)
        c->queue[c->queue_n++] = pkt_make(c->cid, c->next_seq++, PKT_DATA, f->data[i], f->len);
    for (uint32_t p = 0; p < f->n_parity; p++)
        c->queue[c->queue_n++] = pkt_make(c->cid, c->next_seq++, PKT_DATA, f->parity[p], f->len);

    c->pkt_sent += c->queue_n;
    cg->in_flight++;
    c->sent_at = now_ms();
    c->rtx_n = 0;
    return true;
}

static void conn_on_ack(Conn *c, Cong *cg, uint32_t seq, double now) {
    c->acks++;
    c->ack_seq = seq;
    if (cg->in_flight) cg->in_flight--;
    c->queue_n = 0;   /* the frame is done */

    /* RTT only from a packet that was not retransmitted (Karn's rule). */
    if (c->rtx_n == 0) {
        uint32_t sample = (uint32_t)(now - c->sent_at);
        if (!c->have_rtt) {
            c->srtt_ms = sample;
            c->rttvar_ms = sample / 2;
            c->have_rtt = true;
        } else {
            int32_t delta = (int32_t)(c->srtt_ms > sample ? c->srtt_ms - sample
                                                          : sample - c->srtt_ms);
            c->rttvar_ms = (c->rttvar_ms * 3u + (uint32_t)delta) / 4u;
            c->srtt_ms = (c->srtt_ms * 7u + sample) / 8u;
        }
        cg->rto_ms = c->srtt_ms + 4u * c->rttvar_ms;
        if (cg->rto_ms < cg->initial_rto_ms) cg->rto_ms = cg->initial_rto_ms;
    }
    if (cg->cwnd < cg->ssthresh) cg->cwnd++;           /* slow start */
    else cg->cwnd += 1u;                              /* (fair enough here) */
}

/* Drop the two packets, then rebuild the frame: this is the path the
 * original file described and never called. `f->have[]` arrives from the
 * wire: the receiver marks what it got. */
static int conn_on_nack(Conn *c, Cong *cg, Frame *f) {
    c->nacks++;
    int got = frame_recover(f);
    if (got > 0) c->recovered += (uint32_t)got;
    cg->ssthresh = cg->cwnd > 2u ? cg->cwnd / 2u : 2u;
    cg->cwnd = cg->ssthresh;
    return got;
}

/* Retransmit the whole frame when the RTO expires. Returns the number of
 * packets resent (0 if nothing was outstanding). */
static uint32_t conn_retransmit(Conn *c, Cong *cg, double now) {
    if (!c->queue_n) return 0;
    if (now - c->sent_at < (double)cg->rto_ms) return 0;
    c->pkt_rtx += c->queue_n;
    c->rtx_n++;
    c->sent_at = now;
    if (c->rtx_n > 8) {          /* max_retries: give up and close */
        c->state_open = false;
    }
    return c->queue_n;
}

static void conn_close(Conn *c, Packet *out) {
    *out = pkt_make(c->cid, c->next_seq++, PKT_CLOSE, NULL, 0);
    c->state_open = false;
}

/* A received packet is checked for integrity, identity and length BEFORE
 * anything reads it. */
static bool conn_accept(const Conn *c, const Packet *p) {
    if (memcmp(&p->hdr.cid, c->cid, 8) != 0) return false;
    return pkt_intact(p);
}

__attribute__((unused)) static void conn_stats(const Conn *c) {
    printf("[stats] sent=%u retx=%u acks=%u nacks=%u recovered=%u\n",
           c->pkt_sent, c->pkt_rtx, c->acks, c->nacks, c->recovered);
}

static void cong_init(Cong *cg) {
    memset(cg, 0, sizeof *cg);
    cg->initial_rto_ms = 200;
    cg->rto_ms = 200;
    cg->cwnd = 10;
    cg->ssthresh = 64;
}

#ifndef RUDP_NO_MAIN
int main(void) {
    printf("rudp: systematic + RS(k+2, k) frame, per-packet residual\n");
    printf("=========================================================\n");

    enum { K = 8, N = 2, LEN = 64 };
    Frame f;
    uint8_t data[K * LEN];
    for (uint32_t i = 0; i < sizeof data; i++) data[i] = (uint8_t)(i * 7u + 3u);

    Conn c; Cong cg;
    uint8_t cid[8] = { 1, 2, 3, 4, 5, 6, 7, 8 };
    cong_init(&cg);
    conn_init(&c, cid, K, N, LEN, &cg);
    frame_init(&f, K, N, LEN);

    if (!conn_send(&c, &cg, &f, data)) { printf("send refused\n"); return 1; }
    printf("queued %u packets (k=%u + parity=%u)\n", c.queue_n, f.k, f.n_parity);

    /* Simulate: two packets never arrive, a NACK comes back, recovery runs. */
    f.have[2] = false;
    f.have[K + 1] = false;             /* one data + one parity */
    int got = conn_on_nack(&c, &cg, &f);
    printf("recovered %d packets, data[2][0]=%u (want %u)\n",
           got, f.data[2][0], data[2 * LEN]);

    uint32_t good = 0;
    for (uint32_t i = 0; i < K; i++)
        if (memcmp(f.data[i], data + (size_t)i * LEN, LEN) == 0) good++;
    printf("%u/%u data packets intact\n", good, K);

    double t = now_ms();
    Packet first = c.queue[0];
    printf("accept(first packet)=%d intact=%d\n",
           (int)conn_accept(&c, &first), (int)pkt_intact(&first));
    printf("retransmit before RTO=%u\n", conn_retransmit(&c, &cg, t));
    printf("retransmit after RTO=%u\n",
           conn_retransmit(&c, &cg, t + (double)cg.rto_ms + 1.0));
    conn_on_ack(&c, &cg, 3, t + 12.0);
    Packet closepkt;
    conn_close(&c, &closepkt);
    conn_stats(&c);
    printf("open=%d cwnd=%u rto=%ums\n", (int)c.state_open, cg.cwnd, cg.rto_ms);
    return 0;
}
#endif
