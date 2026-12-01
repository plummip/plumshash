/* test_bulk.c — the gate for keys over 384B.
 *
 * The hash has to stay nonlinear in the data at every length. A lane step
 * built from rotations only (L = rotr23(L ^ v)) is GF(2)-linear, and a
 * multiply applied after it cannot undo that. On such a kernel, measured on
 * this device for every base key and every seed:
 *
 *   - two keys that differ in ONE flipped bit each (bit b of word w versus
 *     bit (b+41) mod 64 of word w+7) hashed the SAME, for every base key
 *     and every seed: 40320/40320 pairs at 392B, 65280/65280 at 600B,
 *     116160/116160 at 1024B. That is a hash-flooding primitive for any
 *     table holding keys over 384B (plummap.h allows 1MB keys);
 *   - the 4.9M keys of a 392B buffer with <=2 set bits mapped onto 100,577
 *     hashes (2.04%), the largest bucket holding 9,408 of them. The count
 *     is the same at 600B and 1024B: 7 lanes x 64 bit positions give 448
 *     distinct columns, and C(449,2)+1 = 100,577 classes.
 *
 * test_comb16 stops at 352B, so nothing else in the gate reaches this
 * region. Every check here must fail against a bulk mix that is linear.
 */
#define PLUMSHASH_IMPLEMENTATION
#include "plumshash.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static uint64_t rs = 0x243F6A8885A308D3ULL;
static uint64_t rnd(void) {
    rs ^= rs >> 12; rs ^= rs << 25; rs ^= rs >> 27;
    return rs * 0x2545F4914F6CDD1DULL;
}
static int cmp_u64(const void *x, const void *y) {
    uint64_t a = *(const uint64_t *)x, b = *(const uint64_t *)y;
    return a < b ? -1 : a > b ? 1 : 0;
}

/* ── 1. one flipped bit vs one flipped bit: must never collide ── */
static void pair_test(int *pass, int *fail, size_t len) {
    uint8_t *base = (uint8_t *)malloc(len);
    uint8_t *a = (uint8_t *)malloc(len);
    uint8_t *b = (uint8_t *)malloc(len);
    uint64_t seeds[3] = { 0, 0x1234567890ABCDEFULL, 0xFFFFFFFFFFFFFFFFULL };
    size_t words = len / 8;
    long trials = 0, coll = 0;
    for (int t = 0; t < 4; t++) {
        for (size_t i = 0; i < len; i++) base[i] = (uint8_t)rnd();
        for (size_t w = 0; w + 7 < words; w++) {
            for (int bit = 0; bit < 64; bit += 7) {
                int bit2 = (bit + 41) & 63;
                memcpy(a, base, len); memcpy(b, base, len);
                a[w * 8 + bit / 8] ^= (uint8_t)(1u << (bit % 8));
                b[(w + 7) * 8 + bit2 / 8] ^= (uint8_t)(1u << (bit2 % 8));
                for (int s = 0; s < 3; s++) {
                    trials++;
                    if (plumshash(a, len, seeds[s]) == plumshash(b, len, seeds[s])) coll++;
                }
            }
        }
    }
    printf("  len=%5zu  %6ld pairs, %ld collisions", len, trials, coll);
    if (coll == 0) { (*pass)++; printf("  OK\n"); }
    else { (*fail)++; printf("  FAIL\n"); }
    free(base); free(a); free(b);
}

/* ── 2. sparse keys (<=2 set bits): every one must hash differently ── */
static void sparse_test(int *pass, int *fail, size_t len, long max_pairs) {
    size_t nbits = (len / 8) * 64;
    long npairs = (long)(nbits * (nbits - 1) / 2);
    long stride = (npairs > max_pairs) ? (npairs + max_pairs - 1) / max_pairs : 1;
    long cap = (long)nbits + npairs / stride + 16;
    uint64_t *hs = (uint64_t *)malloc(sizeof(uint64_t) * (size_t)cap);
    uint8_t *key = (uint8_t *)calloc(1, len);
    long n = 0, idx = 0;
    for (size_t p = 0; p < nbits; p++) {
        key[p / 8] ^= (uint8_t)(1u << (p % 8));
        hs[n++] = plumshash(key, len, 0);
        key[p / 8] ^= (uint8_t)(1u << (p % 8));
    }
    for (size_t p = 0; p < nbits; p++) {
        for (size_t q = p + 1; q < nbits; q++) {
            if (idx++ % stride) continue;
            key[p / 8] ^= (uint8_t)(1u << (p % 8));
            key[q / 8] ^= (uint8_t)(1u << (q % 8));
            hs[n++] = plumshash(key, len, 0);
            key[p / 8] ^= (uint8_t)(1u << (p % 8));
            key[q / 8] ^= (uint8_t)(1u << (q % 8));
        }
    }
    qsort(hs, (size_t)n, 8, cmp_u64);
    long distinct = 1, maxgroup = 1, cur = 1;
    for (long i = 1; i < n; i++) {
        if (hs[i] == hs[i - 1]) { cur++; if (cur > maxgroup) maxgroup = cur; }
        else { distinct++; cur = 1; }
    }
    printf("  len=%5zu  %8ld keys -> %8ld distinct (%.2f%%), max group %ld",
           len, n, distinct, 100.0 * distinct / n, maxgroup);
    if (maxgroup == 1) { (*pass)++; printf("  OK\n"); }
    else { (*fail)++; printf("  FAIL\n"); }
    free(hs); free(key);
}

/* ── 3. the tail must be read: a flip in the last byte must change the hash ── */
static void tail_test(int *pass, int *fail, size_t len) {
    uint8_t *buf = (uint8_t *)malloc(len);
    for (size_t i = 0; i < len; i++) buf[i] = (uint8_t)rnd();
    int ok = 1;
    for (int s = 0; s < 4 && ok; s++) {
        uint64_t seed = (uint64_t)s * 0x9E3779B97F4A7C15ULL;
        uint64_t h0 = plumshash(buf, len, seed);
        buf[len - 1] ^= 0x01;
        uint64_t h1 = plumshash(buf, len, seed);
        buf[len - 1] ^= 0x01;
        if (h0 == h1) ok = 0;
        buf[len - 9] ^= 0x80;              /* one word back from the end */
        uint64_t h2 = plumshash(buf, len, seed);
        buf[len - 9] ^= 0x80;
        if (h0 == h2) ok = 0;
    }
    printf("  len=%5zu  last byte and last word affect the hash", len);
    if (ok) { (*pass)++; printf("  OK\n"); }
    else { (*fail)++; printf("  FAIL\n"); }
    free(buf);
}

/* ── 4. neighbouring lengths must not collide ── */
static void length_test(int *pass, int *fail, size_t len) {
    uint8_t *buf = (uint8_t *)malloc(len + 64);
    for (size_t i = 0; i < len + 64; i++) buf[i] = (uint8_t)rnd();
    uint64_t h[64];
    int ok = 1;
    for (int i = 0; i < 64; i++) h[i] = plumshash(buf, (size_t)len + i, 0);
    for (int i = 0; i < 64 && ok; i++)
        for (int j = i + 1; j < 64; j++)
            if (h[i] == h[j]) { ok = 0; break; }
    printf("  len=%5zu  64 neighbouring lengths all differ", len);
    if (ok) { (*pass)++; printf("  OK\n"); }
    else { (*fail)++; printf("  FAIL\n"); }
    free(buf);
}

int main(void) {
    int pass = 0, fail = 0;
    printf("═══ BULK REGION (>384B) ═══\n\n");

    printf("── 1. one flipped bit vs one flipped bit (0 collisions required) ──\n");
    pair_test(&pass, &fail, 392);
    pair_test(&pass, &fail, 600);
    pair_test(&pass, &fail, 1024);
    pair_test(&pass, &fail, 4096);
    printf("\n");

    printf("── 2. sparse keys (<=2 set bits): every key distinct ──\n");
    sparse_test(&pass, &fail, 392, 2000000);
    sparse_test(&pass, &fail, 1024, 2000000);
    sparse_test(&pass, &fail, 4096, 500000);
    printf("\n");

    printf("── 3. the tail is read ──\n");
    tail_test(&pass, &fail, 385);
    tail_test(&pass, &fail, 392);
    tail_test(&pass, &fail, 1024);
    printf("\n");

    printf("── 4. neighbouring lengths differ ──\n");
    length_test(&pass, &fail, 385);
    length_test(&pass, &fail, 1024);
    printf("\n");

    printf("═══════════════════════════════\n");
    printf("RESULTS: %d passed, %d failed\n", pass, fail);
    return fail ? 1 : 0;
}
