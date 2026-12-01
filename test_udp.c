/* test_udp.c — plumudp.h: the wire boundary is where a protocol is believed
 * before it is checked.
 *
 * What this has to catch, in the order the checks run:
 *
 *   - a datagram shorter than the header+tag, where a length field would be
 *     read out of another packet's bytes;
 *   - a length field that disagrees with the datagram in either direction:
 *     shorter is truncation, longer is a second packet hidden inside this
 *     one (a receiver that accepts 1200 bytes for a 40-byte payload will
 *     happily frame the next two packets into this one);
 *   - a payload the encoder should have refused (larger than the MTU, or a
 *     buffer one byte too small, which is the classic off-by-one);
 *   - a field that is wrong but whose length is right: magic, version, type;
 *   - a bit flip anywhere, including inside the tag itself;
 *   - and the property an implementation is most likely to get wrong: a
 *     refused decode must not have modified the caller's datagram, and an
 *     accepted decode must hand back a payload that is exactly plen bytes
 *     long — no more.
 *
 * Every check below is an assertion about a refusal, because the successful
 * path is the one the roundtrip test already covers.
 */
#define PLUMSHASH_IMPLEMENTATION
#include "plumudp.h"

#include <stdio.h>
#include <string.h>
#include <time.h>

static int pass, fail;

static void ok(int cond, const char *what) {
    if (cond) {
        pass++;
    } else {
        fail++;
        printf("  FAIL  %s\n", what);
    }
}

static void ok_code(int rc, int want, const char *what) {
    if (rc != want) {
        fail++;
        printf("  FAIL  %s (got %d '%s', want %d)\n", what, rc,
               plumudp_strerror(rc), want);
        return;
    }
    pass++;
}

static double ns_now(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec * 1e9 + (double)ts.tv_nsec;
}

static void fill(uint8_t *p, size_t n, uint32_t salt) {
    uint32_t x = salt * 2654435761u + 1u;
    for (size_t i = 0; i < n; i++) {
        x ^= x << 13;
        x ^= x >> 17;
        x ^= x << 5;
        p[i] = (uint8_t)x;
    }
}

int main(void) {
    uint8_t payload[PLUMUDP_MAX_PAYLOAD];
    uint8_t buf[PLUMUDP_MTU + 16];
    fill(payload, sizeof payload, 1);

    printf("\xe2\x94\x80\xe2\x94\x80 1. roundtrip, every size and type \xe2\x94\x80\xe2\x94\x80\n");
    {
        static const size_t sizes[] = {0, 1, 2, 3, 7, 8, 9, 15, 16, 17,
                                       63, 64, 255, 256, 1024,
                                       PLUMUDP_MAX_PAYLOAD};
        static const uint8_t types[] = {PLUMUDP_DATA, PLUMUDP_ACK,
                                        PLUMUDP_NACK, PLUMUDP_PARITY};
        for (size_t t = 0; t < sizeof types; t++) {
            for (size_t s = 0; s < sizeof sizes / sizeof sizes[0]; s++) {
                const size_t plen = sizes[s];
                plumudp_pkt p = {.type = types[t],
                                 .flags = 0xA5A5u,
                                 .seq = 0x12345678u,
                                 .ack = 0x9ABCDEF0u,
                                 .wnd = 0xFFFFu,
                                 .plen = (uint16_t)plen,
                                 .payload = payload};
                int n = plumudp_encode(buf, sizeof buf, &p);
                if (n != (int)plumudp_size(plen)) {
                    ok_code(n, (int)plumudp_size(plen), "encode size");
                    continue;
                }
                plumudp_pkt q;
                ok_code(plumudp_decode(&q, buf, (size_t)n), PLUMUDP_OK, "decode");
                ok(q.type == p.type && q.flags == p.flags && q.seq == p.seq &&
                       q.ack == p.ack && q.wnd == p.wnd && q.plen == plen,
                   "fields survive the wire");
                ok(q.payload == buf + PLUMUDP_HDR, "payload points into the datagram");
                ok(plen == 0 || memcmp(q.payload, payload, plen) == 0,
                   "payload bytes survive the wire");
            }
        }
    }

    printf("\xe2\x94\x80\xe2\x94\x80 2. encoder refusals \xe2\x94\x80\xe2\x94\x80\n");
    {
        plumudp_pkt p = {.type = PLUMUDP_DATA, .plen = 8, .payload = payload};
        int n = plumudp_encode(buf, sizeof buf, &p);
        ok(n == (int)plumudp_size(8), "8-byte payload encodes");
        ok_code(plumudp_encode(buf, (size_t)n - 1, &p), PLUMUDP_ERR_CAP,
                "one byte short of the buffer");
        ok_code(plumudp_encode(buf, (size_t)n, &p), (int)plumudp_size(8),
                "exactly enough buffer");
        p.plen = (uint16_t)(PLUMUDP_MAX_PAYLOAD + 1);
        ok_code(plumudp_encode(buf, sizeof buf, &p), PLUMUDP_ERR_PAYLOAD,
                "payload past the MTU");
        p.plen = 8;
        p.type = 0;
        ok_code(plumudp_encode(buf, sizeof buf, &p), PLUMUDP_ERR_TYPE, "type 0");
        p.type = 5;
        ok_code(plumudp_encode(buf, sizeof buf, &p), PLUMUDP_ERR_TYPE, "type 5");
        p.type = PLUMUDP_DATA;
        ok_code(plumudp_encode(NULL, sizeof buf, &p), PLUMUDP_ERR_ARG, "null buf");
        ok_code(plumudp_encode(buf, sizeof buf, NULL), PLUMUDP_ERR_ARG, "null pkt");
        p.payload = NULL;
        ok_code(plumudp_encode(buf, sizeof buf, &p), PLUMUDP_ERR_ARG,
                "null payload with plen set");
        p.payload = payload;
        p.plen = 0;
        ok(plumudp_encode(buf, sizeof buf, &p) == (int)PLUMUDP_OVERHEAD,
           "empty payload with NULL-capable pointer is legal");
    }

    printf("\xe2\x94\x80\xe2\x94\x80 3. decoder refusals: one field at a time \xe2\x94\x80\xe2\x94\x80\n");
    {
        plumudp_pkt p = {.type = PLUMUDP_DATA, .seq = 1, .plen = 40,
                         .payload = payload};
        int n = plumudp_encode(buf, sizeof buf, &p);
        ok(n > 0, "reference datagram encodes");
        const size_t N = (size_t)n;
        uint8_t copy[PLUMUDP_MTU];
        plumudp_pkt q;

        ok_code(plumudp_decode(&q, buf, 0), PLUMUDP_ERR_SHORT, "empty datagram");
        ok_code(plumudp_decode(&q, buf, PLUMUDP_OVERHEAD - 1), PLUMUDP_ERR_SHORT,
                "one byte short of the overhead");
        ok_code(plumudp_decode(NULL, buf, N), PLUMUDP_ERR_ARG, "null out");
        ok_code(plumudp_decode(&q, NULL, N), PLUMUDP_ERR_ARG, "null buf");

        memcpy(copy, buf, N);
        copy[0] ^= 0xFF;
        ok_code(plumudp_decode(&q, copy, N), PLUMUDP_ERR_MAGIC, "bad magic");

        memcpy(copy, buf, N);
        copy[4] = 2;
        ok_code(plumudp_decode(&q, copy, N), PLUMUDP_ERR_VERSION, "version 2");

        memcpy(copy, buf, N);
        copy[5] = 9;
        ok_code(plumudp_decode(&q, copy, N), PLUMUDP_ERR_TYPE, "unknown type");

        memcpy(copy, buf, N);
        pu_put16(copy + 18, 0xFFFFu);
        ok_code(plumudp_decode(&q, copy, N), PLUMUDP_ERR_LEN, "length 65535");

        memcpy(copy, buf, N);
        pu_put16(copy + 18, 0);
        ok_code(plumudp_decode(&q, copy, N), PLUMUDP_ERR_LEN,
                "length 0 with 40 payload bytes present");

        memcpy(copy, buf, N);
        pu_put16(copy + 18, (uint16_t)(N - PLUMUDP_OVERHEAD + 1));
        ok_code(plumudp_decode(&q, copy, N), PLUMUDP_ERR_LEN,
                "length one past the datagram");

        ok_code(plumudp_decode(&q, buf, N - 1), PLUMUDP_ERR_LEN,
                "datagram truncated by one byte");
        memcpy(copy, buf, N);
        copy[N] = 0;
        ok_code(plumudp_decode(&q, copy, N + 1), PLUMUDP_ERR_LEN,
                "one trailing byte");

        memcpy(copy, buf, N);
        copy[N - 1] ^= 1;
        ok_code(plumudp_decode(&q, copy, N), PLUMUDP_ERR_TAG, "tag bit flip");
    }

    printf("\xe2\x94\x80\xe2\x94\x80 4. every truncation is refused \xe2\x94\x80\xe2\x94\x80\n");
    {
        plumudp_pkt p = {.type = PLUMUDP_DATA, .plen = 40, .payload = payload};
        int n = plumudp_encode(buf, sizeof buf, &p);
        int bad = 0;
        for (int k = 0; k < n; k++) {
            plumudp_pkt q;
            if (plumudp_decode(&q, buf, (size_t)k) == PLUMUDP_OK) bad++;
        }
        ok(bad == 0, "no prefix of a datagram decodes");
    }

    printf("\xe2\x94\x80\xe2\x94\x80 5. every single-bit flip is refused \xe2\x94\x80\xe2\x94\x80\n");
    {
        plumudp_pkt p = {.type = PLUMUDP_DATA, .plen = 12, .payload = payload};
        int n = plumudp_encode(buf, sizeof buf, &p);
        int slipped = 0;
        for (int byte = 0; byte < n; byte++) {
            for (int bit = 0; bit < 8; bit++) {
                uint8_t copy[PLUMUDP_MTU];
                memcpy(copy, buf, (size_t)n);
                copy[byte] ^= (uint8_t)(1u << bit);
                plumudp_pkt q;
                if (plumudp_decode(&q, copy, (size_t)n) == PLUMUDP_OK) slipped++;
            }
        }
        ok(slipped == 0, "no single-bit flip decodes");
    }

    printf("\xe2\x94\x80\xe2\x94\x80 6. random corruption \xe2\x94\x80\xe2\x94\x80\n");
    {
        plumudp_pkt p = {.type = PLUMUDP_ACK, .plen = 64, .payload = payload};
        int n = plumudp_encode(buf, sizeof buf, &p);
        uint32_t x = 12345;
        int slipped = 0;
        for (int t = 0; t < 200000; t++) {
            uint8_t copy[PLUMUDP_MTU];
            memcpy(copy, buf, (size_t)n);
            x ^= x << 13;
            x ^= x >> 17;
            x ^= x << 5;
            const int at = (int)(x % (uint32_t)n);
            copy[at] ^= (uint8_t)(x >> 24);
            if (copy[at] == buf[at]) continue;  /* no change, not a corruption */
            plumudp_pkt q;
            if (plumudp_decode(&q, copy, (size_t)n) == PLUMUDP_OK) slipped++;
        }
        ok(slipped == 0, "200k random byte corruptions refused");
    }

    printf("\xe2\x94\x80\xe2\x94\x80 7. refusals leave the datagram untouched \xe2\x94\x80\xe2\x94\x80\n");
    {
        plumudp_pkt p = {.type = PLUMUDP_DATA, .plen = 32, .payload = payload};
        int n = plumudp_encode(buf, sizeof buf, &p);
        uint8_t copy[PLUMUDP_MTU];
        memcpy(copy, buf, (size_t)n);
        plumudp_pkt q;
        (void)plumudp_decode(&q, copy, (size_t)n - 9);
        (void)plumudp_decode(&q, copy, (size_t)n);
        ok(memcmp(copy, buf, (size_t)n) == 0, "decode is const over its input");
    }

    printf("\xe2\x94\x80\xe2\x94\x80 8. re-encode is byte-identical \xe2\x94\x80\xe2\x94\x80\n");
    {
        plumudp_pkt p = {.type = PLUMUDP_PARITY, .flags = 7, .seq = 4294967295u,
                         .ack = 0, .wnd = 1, .plen = 100, .payload = payload};
        int n = plumudp_encode(buf, sizeof buf, &p);
        uint8_t again[PLUMUDP_MTU];
        plumudp_pkt q;
        ok_code(plumudp_decode(&q, buf, (size_t)n), PLUMUDP_OK, "decode for re-encode");
        int m = plumudp_encode(again, sizeof again, &q);
        ok(m == n && memcmp(again, buf, (size_t)n) == 0, "same fields, same bytes");
    }

    printf("\xe2\x94\x80\xe2\x94\x80 9. the largest datagram \xe2\x94\x80\xe2\x94\x80\n");
    {
        plumudp_pkt p = {.type = PLUMUDP_DATA, .plen = PLUMUDP_MAX_PAYLOAD,
                         .payload = payload};
        uint8_t big[PLUMUDP_MTU];
        int n = plumudp_encode(big, sizeof big, &p);
        ok(n == (int)PLUMUDP_MTU, "max payload fills the MTU exactly");
        ok_code(plumudp_encode(big, sizeof big - 1, &p), PLUMUDP_ERR_CAP,
                "one byte short of the max datagram");
        plumudp_pkt q;
        ok_code(plumudp_decode(&q, big, (size_t)n), PLUMUDP_OK, "max decodes");
    }

    printf("\xe2\x94\x80\xe2\x94\x80 10. error strings \xe2\x94\x80\xe2\x94\x80\n");
    {
        for (int rc = 0; rc >= -9; rc--)
            ok(plumudp_strerror(rc) != NULL && plumudp_strerror(rc)[0] != '\0',
               "every code has a message");
    }

    printf("\xe2\x94\x80\xe2\x94\x80 11. cost \xe2\x94\x80\xe2\x94\x80\n");
    {
        plumudp_pkt p = {.type = PLUMUDP_DATA, .plen = 1400, .payload = payload};
        int n = plumudp_encode(buf, sizeof buf, &p);
        double t0 = ns_now();
        int acc = 0;
        for (int i = 0; i < 200000; i++) {
            uint8_t local[PLUMUDP_MTU];
            acc += plumudp_encode(local, sizeof local, &p);
        }
        double t1 = ns_now();
        volatile int sink = acc;
        (void)sink;
        printf("  encode 1400 bytes: %.1f ns/datagram\n", (t1 - t0) / 200000.0);
        plumudp_pkt q;
        t0 = ns_now();
        acc = 0;
        for (int i = 0; i < 200000; i++) acc += plumudp_decode(&q, buf, (size_t)n);
        t1 = ns_now();
        sink = acc;
        (void)sink;
        printf("  decode 1400 bytes: %.1f ns/datagram\n", (t1 - t0) / 200000.0);
    }

    printf("\nRESULTS: %d passed, %d failed\n", pass, fail);
    return fail ? 1 : 0;
}
