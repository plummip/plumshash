/*
 * test_rudp.c — the claims in rudp.c are checked here, not in a comment.
 *
 * The file this replaces said "100% recovery", "checksummed packets" and
 * "NACK-driven retransmission" and none of it held. Each test below targets
 * one of those claims, so a regression is a failing test and not a retyped
 * paragraph.
 *
 * Build:  make rudp-test   (ASan/UBSan)
 */
#define RUDP_NO_MAIN
#include "rudp.c"

static int fails;

#define CHECK(cond) do {                                                    \
    if (!(cond)) { fails++;                                                 \
        printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); }            \
} while (0)

static void test_checksum(void) {
    uint8_t cid[8] = { 9, 8, 7, 6, 5, 4, 3, 2 };
    uint8_t body[16];
    for (int i = 0; i < 16; i++) body[i] = (uint8_t)(i * 11 + 1);

    Packet p = pkt_make(cid, 1, PKT_DATA, body, 16);
    /* The failure that made the original reject 100% of its own packets:
     * the sum must verify against the packet that produced it. */
    CHECK(pkt_intact(&p));

    /* Every single-bit flip in the covered region must be caught. */
    for (size_t bit = 0; bit < (RUDP_SUM_A_SZ + 16) * 8; bit++) {
        Packet q = p;
        uint8_t *b = (uint8_t *)&q;
        size_t off = bit / 8;
        /* payload starts at sizeof(Header); the header's tail is 0..15 */
        if (off >= RUDP_SUM_A_SZ) {
            size_t i = off - RUDP_SUM_A_SZ;
            if (i >= 16) break;
            q.payload[i] ^= (uint8_t)(1u << (bit % 8));
        } else {
            b[off] ^= (uint8_t)(1u << (bit % 8));
        }
        CHECK(!pkt_intact(&q));
    }

    /* A wire length is data: it must be bounded before it is hashed. */
    Packet big = p;
    big.hdr.len = 0xFFFF;
    CHECK(!pkt_intact(&big));               /* was a 64 KB over-read */
    big.hdr.len = RUDP_PAYLOAD + 1;
    CHECK(!pkt_intact(&big));
    big.hdr.len = RUDP_PAYLOAD;             /* legal max still verifies */
    big.hdr.checksum = pkt_sum(&big);
    CHECK(pkt_intact(&big));

    /* Identity is part of acceptance. */
    Conn c;
    Cong cg;
    cong_init(&cg);
    conn_init(&c, cid, 8, 2, 16, &cg);
    CHECK(conn_accept(&c, &p));
    Packet other = p;
    ((uint8_t *)&other.hdr.cid)[0] ^= 0xFF;
    other.hdr.checksum = pkt_sum(&other);
    CHECK(!conn_accept(&c, &other));
}

/* The queue must hold a whole superframe: k data + n parity. The original
 * sized it 64 for a 66-packet default frame and dropped both parity packets,
 * which is why its "100% 2-loss" could never be true. */
static void test_queue_holds_frame(void) {
    Frame f;
    uint8_t data[RUDP_MAX_K * RUDP_PAYLOAD];
    for (uint32_t i = 0; i < sizeof data; i++) data[i] = (uint8_t)i;

    uint8_t cid[8] = { 1 };
    Cong cg; cong_init(&cg);
    Conn c;
    conn_init(&c, cid, RUDP_MAX_K, RUDP_MAX_PARITY, RUDP_PAYLOAD, &cg);
    frame_init(&f, RUDP_MAX_K, RUDP_MAX_PARITY, RUDP_PAYLOAD);
    CHECK(conn_send(&c, &cg, &f, data));
    CHECK(c.queue_n == RUDP_MAX_K + RUDP_MAX_PARITY);
    CHECK(RUDP_QUEUE_MAX >= RUDP_MAX_K + RUDP_MAX_PARITY);
    for (uint32_t i = 0; i < c.queue_n; i++)
        CHECK(pkt_intact(&c.queue[i]));   /* including the parity packets */
}

/* Recovery is real: for every pair of lost DATA packets, rebuild both and
 * compare against the original bytes. Exhaustive over C(8,2) = 28 pairs. */
static void test_recovery_all_pairs(void) {
    enum { K = 8, N = 2, LEN = 64 };
    uint8_t data[K * LEN];
    for (uint32_t i = 0; i < sizeof data; i++) data[i] = (uint8_t)(i * 37u + 5u);

    for (uint32_t a = 0; a < K; a++) {
        for (uint32_t b = a + 1; b < K; b++) {
            Frame f;
            frame_init(&f, K, N, LEN);
            for (uint32_t i = 0; i < K; i++) {
                memcpy(f.data[i], data + (size_t)i * LEN, LEN);
                f.have[i] = true;
            }
            frame_encode(&f);
            f.have[a] = f.have[b] = false;
            int got = frame_recover(&f);
            if (got != 2) { fails++; printf("FAIL recover pair %u,%u got %d\n", a, b, got); continue; }
            CHECK(memcmp(f.data[a], data + (size_t)a * LEN, LEN) == 0);
            CHECK(memcmp(f.data[b], data + (size_t)b * LEN, LEN) == 0);
            for (uint32_t i = 0; i < K; i++)
                CHECK(memcmp(f.data[i], data + (size_t)i * LEN, LEN) == 0);
        }
    }
}

/* One data + one parity lost is also two losses, and is solvable: the parity
 * packet is recomputed from the recovered data. Both parity lost is not. */
static void test_recovery_parity(void) {
    enum { K = 8, N = 2, LEN = 32 };
    uint8_t data[K * LEN];
    for (uint32_t i = 0; i < sizeof data; i++) data[i] = (uint8_t)(i ^ 0x5A);

    for (uint32_t d = 0; d < K; d++) {
        for (uint32_t p = 0; p < N; p++) {
            Frame f;
            frame_init(&f, K, N, LEN);
            for (uint32_t i = 0; i < K; i++) {
                memcpy(f.data[i], data + (size_t)i * LEN, LEN);
                f.have[i] = true;
            }
            frame_encode(&f);
            uint8_t want[RUDP_PAYLOAD];
            memcpy(want, f.parity[p], LEN);
            f.have[d] = false;
            f.have[K + p] = false;
            CHECK(frame_recover(&f) == 2);
            CHECK(memcmp(f.data[d], data + (size_t)d * LEN, LEN) == 0);
            CHECK(memcmp(f.parity[p], want, LEN) == 0);
        }
    }

    Frame f;
    frame_init(&f, K, N, LEN);
    for (uint32_t i = 0; i < K; i++) f.have[i] = true;
    frame_encode(&f);
    f.have[K] = f.have[K + 1] = false;
    CHECK(frame_recover(&f) == -1);         /* honest: both parity gone */
}

/* A bit error must be caught before recovery trusts the packet. */
static void test_corrupt_not_accepted(void) {
    uint8_t cid[8] = { 0 };
    uint8_t body[8] = { 1, 2, 3, 4, 5, 6, 7, 8 };
    Packet p = pkt_make(cid, 7, PKT_DATA, body, 8);
    p.payload[3] ^= 0x01;
    CHECK(!pkt_intact(&p));
}

/* The congestion window opens on ACK and closes on loss; the RTO follows the
 * measured RTT instead of sitting at a constant nobody reads. */
static void test_congestion(void) {
    uint8_t cid[8] = { 3 };
    Cong cg; cong_init(&cg);
    Conn c;
    conn_init(&c, cid, 4, 2, 16, &cg);
    Frame f;
    frame_init(&f, 4, 2, 16);
    uint8_t data[4 * 16] = { 0 };

    uint32_t start = cg.cwnd;
    CHECK(conn_send(&c, &cg, &f, data));
    CHECK(cg.in_flight == 1);               /* one FRAME, not 6 packets */
    conn_on_ack(&c, &cg, 5, now_ms());
    CHECK(cg.in_flight == 0);
    CHECK(cg.cwnd > start);                 /* opened */
    CHECK(cg.rto_ms >= cg.initial_rto_ms);

    /* A loss halves the window. */
    conn_send(&c, &cg, &f, data);
    uint32_t before = cg.cwnd;
    f.have[1] = f.have[2] = false;
    conn_on_nack(&c, &cg, &f);
    CHECK(cg.cwnd < before);
    CHECK(c.nacks == 1 && c.recovered > 0);   /* counters are real */

    /* Retransmission fires only once the RTO has actually elapsed. */
    conn_send(&c, &cg, &f, data);
    CHECK(conn_retransmit(&c, &cg, now_ms()) == 0);
    CHECK(conn_retransmit(&c, &cg, now_ms() + cg.rto_ms + 1.0) == c.queue_n);
    CHECK(c.pkt_rtx > 0);
}

static void test_close(void) {
    uint8_t cid[8] = { 4 };
    Cong cg; cong_init(&cg);
    Conn c;
    conn_init(&c, cid, 4, 2, 16, &cg);
    Frame f;
    frame_init(&f, 4, 2, 16);
    uint8_t data[4 * 16] = { 0 };
    conn_send(&c, &cg, &f, data);

    Packet p;
    conn_close(&c, &p);
    CHECK(p.hdr.type == PKT_CLOSE);
    CHECK(c.state_open == false);
    CHECK(!conn_send(&c, &cg, &f, data));   /* refuses after close */
}

int main(void) {
    test_checksum();
    test_queue_holds_frame();
    test_recovery_all_pairs();
    test_recovery_parity();
    test_corrupt_not_accepted();
    test_congestion();
    test_close();
    if (fails) { printf("test_rudp: %d FAILED\n", fails); return 1; }
    printf("test_rudp: all passed\n");
    return 0;
}
