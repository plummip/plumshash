/* plumudp.h — one datagram in, one datagram out: encode and decode.
 *
 * The shape of the problem: a reliable-UDP protocol puts fields in front of
 * a payload — a magic number, a type, a sequence, an ack, a window, a length
 * — and the receiver has to believe none of them until it has checked them.
 * Every classic wire bug lives at that boundary: a length read out of a
 * 20-byte datagram, a `uint8_t` length that truncates a 300-byte payload, a
 * `memcpy` of a packed struct that is only right because both ends were
 * built by the same compiler.
 *
 *   uint8_t buf[PLUMUDP_MTU];
 *   plumudp_pkt p = { .type = PLUMUDP_DATA, .seq = 7, .payload = msg };
 *   p.plen = (uint16_t)len;
 *   int n = plumudp_encode(buf, sizeof buf, &p);
 *   sendto(fd, buf, (size_t)n, 0, ...);
 *
 *   plumudp_pkt q;
 *   if (plumudp_decode(&q, buf, (size_t)n) == PLUMUDP_OK) use(q.payload, q.plen);
 *
 * The wire, 28 bytes of overhead, little-endian, no packed structs:
 *
 *   off  size  field
 *   0    4     magic   'PLUD'
 *   4    1     version 1
 *   5    1     type    DATA / ACK / NACK / PARITY
 *   6    2     flags   caller-defined
 *   8    4     seq
 *   12   4     ack
 *   16   2     wnd
 *   18   2     plen    payload bytes
 *   20   plen  payload
 *   20+plen 8 tag     plumshash over bytes [0, 20+plen)
 *
 * The tag is last, not in the middle, so the bytes it covers are ONE
 * contiguous range: one hash call, no chaining, no scratch buffer. Put it
 * in the header (as the protocol this was measured against does, with a
 * crc32 over the prefix and a siphash over prefix+payload) and either the
 * payload has to be copied or the hash has to be streamed — and plumshash
 * has no streaming entry point, by design.
 *
 * What the tag is and is not. It detects accidental corruption with
 * probability 1 - 2**-64 per datagram and costs one pass over the bytes at
 * hash speed, which is well under the syscall. It is not a CRC: crc32
 * detects every burst error of 32 bits or less *with certainty*, which a
 * 64-bit home-grown hash cannot promise. It is not a MAC either: the seed
 * is public and plumshash is not a cryptographic construction, so a peer
 * that wants to forge a datagram can compute the tag. If the peer is
 * hostile, this belongs inside a transport that authenticates (the project
 * this came from runs siphash-2-4 over the same bytes, behind a crc32 that
 * filters the cheap case first — keep that shape if you need it).
 *
 * Decode refuses rather than repairs. Length is wire data: it is compared
 * with the buffer before it is used to compute any address. A datagram is
 * exactly one frame, so trailing bytes are an error too — a receiver that
 * accepts 1200 bytes for a 40-byte payload will happily frame the next two
 * packets into one.
 */
#ifndef PLUMUDP_H
#define PLUMUDP_H

#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include "plumshash.h"

#define PLUMUDP_MAGIC   0x44554C50u   /* 'P','L','U','D' little-endian */
#define PLUMUDP_VERSION 1u

#define PLUMUDP_DATA   1u
#define PLUMUDP_ACK    2u
#define PLUMUDP_NACK   3u
#define PLUMUDP_PARITY 4u

#define PLUMUDP_HDR 20u               /* bytes before the payload */
#define PLUMUDP_TAG 8u                /* trailing tag */
#define PLUMUDP_OVERHEAD (PLUMUDP_HDR + PLUMUDP_TAG)

/* A 1500-byte MTU minus 20 IP and 8 UDP: the largest payload that fits in
 * one datagram without fragmentation. Override for a different path MTU. */
#ifndef PLUMUDP_MTU
#define PLUMUDP_MTU 1472u
#endif
#define PLUMUDP_MAX_PAYLOAD (PLUMUDP_MTU - PLUMUDP_OVERHEAD)

/* Public seed. Make it secret and this becomes a weak MAC, not a strong one;
 * see the note above. */
#ifndef PLUMUDP_SEED
#define PLUMUDP_SEED 0u
#endif

enum {
    PLUMUDP_OK = 0,
    PLUMUDP_ERR_ARG = -1,      /* NULL buffer or packet */
    PLUMUDP_ERR_TYPE = -2,     /* unknown packet type */
    PLUMUDP_ERR_CAP = -3,      /* destination buffer too small */
    PLUMUDP_ERR_PAYLOAD = -4,  /* payload longer than the MTU allows */
    PLUMUDP_ERR_SHORT = -5,    /* fewer bytes than a header and a tag */
    PLUMUDP_ERR_MAGIC = -6,    /* not a plumudp datagram */
    PLUMUDP_ERR_VERSION = -7,  /* version this build does not decode */
    PLUMUDP_ERR_LEN = -8,      /* length field disagrees with the datagram */
    PLUMUDP_ERR_TAG = -9       /* the tag does not cover these bytes */
};

typedef struct {
    uint8_t type;         /* PLUMUDP_DATA / ACK / NACK / PARITY */
    uint16_t flags;
    uint32_t seq;
    uint32_t ack;
    uint16_t wnd;
    uint16_t plen;        /* payload length, set by decode / read by encode */
    const uint8_t *payload;
} plumudp_pkt;

/* Little-endian accessors. Not memcpy into a uint32_t: that reads in host
 * order and is the reason a protocol works on one machine and not the other.
 * These are byte-at-a-time on purpose; the compiler turns them into one
 * load where the target allows it. */
static inline void pu_put16(uint8_t *p, uint16_t v) {
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
}
static inline void pu_put32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
    p[2] = (uint8_t)((v >> 16) & 0xFFu);
    p[3] = (uint8_t)((v >> 24) & 0xFFu);
}
static inline void pu_put64(uint8_t *p, uint64_t v) {
    for (unsigned i = 0; i < 8; i++) p[i] = (uint8_t)((v >> (8 * i)) & 0xFFu);
}
static inline uint16_t pu_get16(const uint8_t *p) {
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}
static inline uint32_t pu_get32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}
static inline uint64_t pu_get64(const uint8_t *p) {
    uint64_t v = 0;
    for (unsigned i = 0; i < 8; i++) v |= (uint64_t)p[i] << (8 * i);
    return v;
}

static inline int pu_type_ok(uint8_t t) {
    return t == PLUMUDP_DATA || t == PLUMUDP_ACK || t == PLUMUDP_NACK ||
           t == PLUMUDP_PARITY;
}

/* Bytes on the wire for a payload of this size (header + payload + tag). */
static inline size_t plumudp_size(size_t plen) {
    return PLUMUDP_OVERHEAD + plen;
}

/* Serialise p into buf. Returns the datagram length written, or a negative
 * PLUMUDP_ERR_*. p->payload may be NULL when p->plen is 0. */
static inline int plumudp_encode(uint8_t *buf, size_t cap, const plumudp_pkt *p) {
    if (!buf || !p) return PLUMUDP_ERR_ARG;
    if (!pu_type_ok(p->type)) return PLUMUDP_ERR_TYPE;
    if (p->plen > PLUMUDP_MAX_PAYLOAD) return PLUMUDP_ERR_PAYLOAD;
    if (p->plen && !p->payload) return PLUMUDP_ERR_ARG;
    const size_t need = plumudp_size(p->plen);
    if (cap < need) return PLUMUDP_ERR_CAP;

    pu_put32(buf + 0, PLUMUDP_MAGIC);
    buf[4] = (uint8_t)PLUMUDP_VERSION;
    buf[5] = p->type;
    pu_put16(buf + 6, p->flags);
    pu_put32(buf + 8, p->seq);
    pu_put32(buf + 12, p->ack);
    pu_put16(buf + 16, p->wnd);
    pu_put16(buf + 18, p->plen);
    if (p->plen) memcpy(buf + PLUMUDP_HDR, p->payload, p->plen);
    pu_put64(buf + PLUMUDP_HDR + p->plen,
             plumshash(buf, PLUMUDP_HDR + (size_t)p->plen, PLUMUDP_SEED));
    return (int)need;
}

/* Parse and verify one datagram. On PLUMUDP_OK, out->payload points into buf
 * (no copy) and out->plen is the verified payload length. buf is not
 * modified. Every field is checked before it is used. */
static inline int plumudp_decode(plumudp_pkt *out, const uint8_t *buf, size_t n) {
    if (!out || !buf) return PLUMUDP_ERR_ARG;
    if (n < PLUMUDP_OVERHEAD) return PLUMUDP_ERR_SHORT;
    if (pu_get32(buf + 0) != PLUMUDP_MAGIC) return PLUMUDP_ERR_MAGIC;
    if (buf[4] != PLUMUDP_VERSION) return PLUMUDP_ERR_VERSION;
    const uint8_t type = buf[5];
    if (!pu_type_ok(type)) return PLUMUDP_ERR_TYPE;

    const uint16_t plen = pu_get16(buf + 18);
    if (plen > PLUMUDP_MAX_PAYLOAD) return PLUMUDP_ERR_LEN;
    /* Exactly one frame per datagram: shorter is truncation, longer is a
     * second packet hidden in this one. Both are refused here, before the
     * length is used to address anything. */
    if (plumudp_size(plen) != n) return PLUMUDP_ERR_LEN;

    const uint64_t want = pu_get64(buf + PLUMUDP_HDR + plen);
    const uint64_t got = plumshash(buf, PLUMUDP_HDR + (size_t)plen, PLUMUDP_SEED);
    if (want != got) return PLUMUDP_ERR_TAG;

    out->type = type;
    out->flags = pu_get16(buf + 6);
    out->seq = pu_get32(buf + 8);
    out->ack = pu_get32(buf + 12);
    out->wnd = pu_get16(buf + 16);
    out->plen = plen;
    out->payload = buf + PLUMUDP_HDR;
    return PLUMUDP_OK;
}

static inline const char *plumudp_strerror(int rc) {
    switch (rc) {
    case PLUMUDP_OK: return "ok";
    case PLUMUDP_ERR_ARG: return "null argument";
    case PLUMUDP_ERR_TYPE: return "unknown packet type";
    case PLUMUDP_ERR_CAP: return "destination buffer too small";
    case PLUMUDP_ERR_PAYLOAD: return "payload larger than the MTU";
    case PLUMUDP_ERR_SHORT: return "shorter than a header and a tag";
    case PLUMUDP_ERR_MAGIC: return "not a plumudp datagram";
    case PLUMUDP_ERR_VERSION: return "unsupported version";
    case PLUMUDP_ERR_LEN: return "length field disagrees with the datagram";
    case PLUMUDP_ERR_TAG: return "tag does not cover these bytes";
    default: return "unknown error";
    }
}

#endif /* PLUMUDP_H */
