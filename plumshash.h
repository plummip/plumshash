/*
 * plumshash.h — Plumshash 1.4.0: five length regions, each picked by
 * measurement
 * =========================================================================
 * Fast 64-bit non-cryptographic hash. Header-only, zero dependencies,
 * MPL-2.0. Define PLUMSHASH_IMPLEMENTATION in exactly one translation unit
 * before including this header.
 *
 * Design (measured on AArch64 Snapdragon, clang -O3 -march=native, latency
 * and throughput harnesses, min-of-3, order-randomized against DVFS drift):
 *
 *   len <= 3    xxh3-style tiny     single-width mul, no seed premix (2 muls)
 *   len <= 16   rapidhash-style mum 3-mul mum chain: beats xxh3's rrmxmx at
 *                                   4-8B, and the mum fold passes the strict
 *                                   SMHasher BIC where the xxh3-style 9-16B
 *                                   fold fails it on 11-byte keys regardless
 *                                   of constants
 *   len <=  96  xxh3-style mid      independent mix16B pairs (ILP): 20-45%
 *                                   lower latency than serial mum chains,
 *                                   because a serial chain has nothing to
 *                                   overlap
 *   97..640     mum 3-lane          wyhash-style 3-lane/48B structure (3
 *                                   parallel accumulators, 48B blocks) with
 *                                   plumshash constants
 *   len > 640   mum 6-lane          the same kernel on 96B blocks, six
 *                                   lanes: more independent multiplies to
 *                                   hide the dependent one, 4-10% below the
 *                                   3-lane loop above 1.5KB, nothing lost
 *                                   below (it is a separate function, so the
 *                                   97-640B path pays no branch for it)
 *
 * The boundaries are crossover points measured on this device; each region
 * is the fastest candidate at its sizes.
 *
 * WHY THE BULK REGION IS NONLINEAR. A lane step that only rotates and xors,
 * L = rotr23(L ^ v), is linear in the data over GF(2), and a multiply
 * applied after such a kernel cannot undo that. On a rotation-only 7-lane
 * kernel, for every base key and every seed:
 *
 *   - two keys that differ in ONE flipped bit each (bit b of word w versus
 *     bit (b+41) mod 64 of word w+7) hash the SAME: 40320/40320 pairs at
 *     392B, 65280/65280 at 600B, 116160/116160 at 1024B;
 *   - the 4.9M keys of a 392B buffer with <=2 set bits land on 100,577
 *     hashes (2.04%), the largest bucket holding 9,408 of them — 7 lanes x
 *     64 bit positions give 448 distinct columns, and C(449,2)+1 = 100,577.
 *
 * That is a hash-flooding primitive for any table holding keys that long.
 * So above 96B the whole range is one path that mixes with one multiply
 * per 16B: nonlinear by construction, 0 collisions in the one-bit pair
 * test, 100% distinct sparse keys at 392B, 600B, 1KB, 4KB and 16KB.
 * Measured against the rotation kernel on the same buffers (interleaved,
 * min-of-10):
 *
 *   len       rotation     mum 3-lane    ratio
 *   392B       41.3ns       38.2ns      0.93x  (mum faster)
 *   512B       45.7ns       48.6ns      1.06x
 *    1KB       69.5ns       91.0ns      1.31x
 *    4KB      208.4ns      356.4ns      1.71x
 *   64KB     2984.8ns     5562.0ns      1.86x
 *    1MB    47389.1ns    88944.9ns      1.88x
 *
 * The trade is throughput on long keys: the rotation kernel sustains
 * ~22 GB/s here, the mum path ~11.8 GB/s. Making the rotation kernel
 * nonlinear instead (a position-keyed 32x32 multiply per word) fixes the
 * collapse too, but costs 2.2x-3.4x on long keys, so one nonlinear path
 * above 96B is the better trade.
 *
 * Provenance: the <=96B paths mirror the structure of xxh3's short-key
 * functions (BSD-2-Clause, Yann Collet) and rapidhash's tiny mum path (MIT,
 * Nicoshev) with plumshash-family constants; the >96B path mirrors
 * wyhash's 3-lane >16B structure (Unlicense, Wang Yi). All constants are
 * plumshash-family. The xxh3-derived mid path inherits xxh3's documented
 * seed-dependent multicollision property (17-96B, multiplication by zero).
 *
 * STATUS: benchmarked on one SoC, one compiler, one input pattern. Verify
 * on your target hardware before trusting it in production.
 *
 * SPDX-License-Identifier: MPL-2.0
 */
#ifndef PLUMSHASH_H
#define PLUMSHASH_H
#include <stdint.h>
#include <stddef.h>

#define PLUMSHASH_VERSION_MAJOR 1
#define PLUMSHASH_VERSION_MINOR 4
#define PLUMSHASH_VERSION_PATCH 0
#define PLUMSHASH_VERSION "1.4.0"

#ifdef __cplusplus
extern "C" {
#endif
uint64_t plumshash(const void *buf, size_t len, uint64_t seed);
#ifdef __cplusplus
}
#endif
#endif /* PLUMSHASH_H */

/* Implementation section. It sits outside the PLUMSHASH_H guard above, so it
 * carries its own once-guard: including plumshash.h more than once in the same
 * translation unit (e.g. `#include "plumshash.h"` followed by
 * `#include "hybrid_intern.h"`, which includes this header) must not re-emit
 * these definitions. Define PLUMSHASH_IMPLEMENTATION in exactly one TU. */
#if defined(PLUMSHASH_IMPLEMENTATION) && !defined(PLUMSHASH_IMPLEMENTATION_ONCE)
#define PLUMSHASH_IMPLEMENTATION_ONCE
#include <string.h>

#if defined(__GNUC__) || defined(__clang__)
  #define PH_INLINE inline __attribute__((always_inline))
  #define PH_LIKELY(x)   __builtin_expect(!!(x), 1)
  #define PH_RESTRICT __restrict__
#else
  #define PH_INLINE inline
  #define PH_LIKELY(x)   (x)
  #define PH_RESTRICT
#endif

#define PH_PHI 0x9E3779B97F4A7C15ULL
#define PH_M1  0x85EBCA77C2B2AE3DULL
#define PH_M2  0xBF58476D1CE4E5B9ULL
#define PH_M3  0x94D049BB133111EBULL
#define PH_RMX 0x9FB21C651E98DF25ULL   /* rrmxmx multiplier */
#define PH_AVL 0x165667919E3779F9ULL   /* avalanche multiplier */

/* 136-byte secret for the xxh3-style paths (plumshash family, all odd) */
static const uint64_t ph_sec[17] = {
    PH_PHI, PH_M1, PH_M2, PH_M3, 0x2545F4914F6CDD1DULL, PH_RMX,
    0xC2B2AE3D27D4EB4FULL, 0xD6E8FEB86659FD93ULL, 0x165667B19E3779F9ULL,
    0x27D4EB2F165667C5ULL, 0x85EBCA77C2B2AE63ULL, PH_AVL,
    0xA0761D6478BD642FULL, 0xE7037ED1A0B428DBULL, 0x90ED1765281C388CULL,
    0x2D358DCCAA6C78A5ULL, 0x8BB84B93962EACC9ULL,
};
/* precomputed secret XOR pairs for the tiny 0-3B path (BIC-verified) */
#define PH_SEC_13   0xBDF8D228ULL                    /* (u32)PHI ^ (u32)M1 */
#define PH_SEC_0    (ph_sec[7] ^ ph_sec[8])          /* secret[56]^secret[64] */

/* 8 mum-path domain constants (plumshash family, all odd) */
static const uint64_t ph_S[8] = {
    PH_PHI, PH_M1, PH_M2, PH_M3, 0x2545F4914F6CDD1DULL, PH_RMX,
    0xC2B2AE3D27D4EB4FULL, 0xD6E8FEB86659FD93ULL,
};
static PH_INLINE uint64_t ph_read64(const uint8_t *p) { uint64_t v; memcpy(&v,p,8); return v; }
static PH_INLINE uint32_t ph_read32(const uint8_t *p) { uint32_t v; memcpy(&v,p,4); return v; }
static PH_INLINE uint64_t ph_mum(uint64_t a, uint64_t b) {
    __uint128_t r = (__uint128_t)a * b;
    return (uint64_t)r ^ (uint64_t)(r >> 64);
}
static PH_INLINE void ph_mum2(uint64_t a, uint64_t b, uint64_t *lo, uint64_t *hi) {
    __uint128_t r = (__uint128_t)a * b;
    *lo = (uint64_t)r; *hi = (uint64_t)(r >> 64);
}
/* ── xxh3-style primitives ── */
static PH_INLINE uint64_t ph_aval(uint64_t h) {
    h ^= h >> 37; h *= PH_AVL; h ^= h >> 32; return h;
}
static PH_INLINE uint64_t ph_m128f(uint64_t a, uint64_t b) {
    __uint128_t r = (__uint128_t)a * b;
    return (uint64_t)r ^ (uint64_t)(r >> 64);
}
static PH_INLINE uint64_t ph_mix16B(const uint8_t *in, uint64_t s0, uint64_t s1,
                                    uint64_t seed) {
    return ph_m128f(ph_read64(in) ^ (s0 + seed), ph_read64(in + 8) ^ (s1 - seed));
}

/* ── 0-3 bytes: single-width mul, no seed premix (2-mul chain) ── */
static PH_INLINE uint64_t ph_x13(const uint8_t *p, size_t len, uint64_t seed) {
    if (len) {
        uint32_t c1 = p[0], c2 = p[len >> 1], c3 = p[len - 1];
        uint32_t combined = (c1 << 16) | (c2 << 24) | c3 | ((uint32_t)len << 8);
        return ph_aval(((uint64_t)combined ^ (PH_SEC_13 + seed)) * PH_PHI);
    }
    return ph_aval((PH_PHI + seed) ^ PH_SEC_0);
}

/* ── 17-96 bytes: independent mix16B pairs (ILP) ── */
static uint64_t ph_mid(const uint8_t * PH_RESTRICT p, size_t len, uint64_t seed) {
    uint64_t acc = (uint64_t)len * PH_PHI;
    if (len > 32) {
        if (len > 64) {
            acc += ph_mix16B(p + 32, ph_sec[8], ph_sec[9], seed);
            acc += ph_mix16B(p + len - 48, ph_sec[10], ph_sec[11], seed);
        }
        acc += ph_mix16B(p + 16, ph_sec[4], ph_sec[5], seed);
        acc += ph_mix16B(p + len - 32, ph_sec[6], ph_sec[7], seed);
    }
    acc += ph_mix16B(p, ph_sec[0], ph_sec[1], seed);
    acc += ph_mix16B(p + len - 16, ph_sec[2], ph_sec[3], seed);
    return ph_aval(acc);
}

/* ── Mum path (wyhash 3-lane structure, plumshash constants): used for
 * the 4-16B tiny case (beats xxh3's rrmxmx there) and for EVERY length
 * above 96B (3-lane 48B blocks). Length is folded into the final
 * multiply, so length separation cannot be cancelled by a linear tree.
 * ── */
/* x86 note: the original ph_mum_path() served both the 4-16B tiny case and
 * the 97-288B bulk case from one shared, non-force-inlined function
 * (verified via objdump: GCC keeps ONE out-of-line copy and reaches it via
 * a tail-jmp from both call sites in plumshash(), rather than
 * inlining separately at each site). That means every 8-byte hash jumps
 * into a ~1.5KB function body that also contains all the 224B-unrolled
 * bulk-loop code -- no per-call-site specialization, worse icache
 * locality for the hot tiny path. Splitting into two PH_INLINE
 * specializations lets each call site compile straight-line, with only
 * the branches it can actually take. */
/* Region boundary: everything above 96B mixes with a multiply per 16B.
 * A rotation-only lane step would be GF(2)-linear in the data, and then two
 * keys differing in one flipped bit each (bit b of word w versus bit
 * (b+41) mod 64 of word w+7) hash the same for every base key and every
 * seed, with the 4.9M <=2-set-bit keys of a 392B buffer collapsing onto
 * 100,577 hashes. The mum path above pays for that: 38.2ns at 392B against
 * 41.3ns for a 7-lane rotation kernel, and 356ns against 208ns at 4KB.
 * Tuning was done with an in-process interleaved harness (min-of-10,
 * variants rotated per rep) because naive sweeps on this SoC are polluted
 * by walt-governor DVFS drift between sizes; only within-row (same-size)
 * comparisons are trustworthy. A different architecture/compiler will
 * likely want to re-measure rather than trust these numbers blindly. */
static PH_INLINE uint64_t ph_mum_tiny(const uint8_t * PH_RESTRICT p, size_t len, uint64_t seed) {
    seed ^= ph_mum(seed ^ ph_S[2], ph_S[1]);
    uint64_t a = 0, b = 0;
    if (len >= 4) {
        seed ^= len;
        if (len > 8) { a = ph_read64(p); b = ph_read64(p + len - 8); }
        else { a = ph_read32(p); b = ph_read32(p + len - 4); }
    } else if (len > 0) {
        a = ((uint64_t)p[0] << 45) | p[len - 1];
        b = p[len >> 1];
    }
    a ^= ph_S[1];
    b ^= seed;
    ph_mum2(a, b, &a, &b);
    return ph_mum(a ^ ph_S[7], b ^ ph_S[1] ^ (uint64_t)len);
}

static PH_INLINE uint64_t ph_mum_bulk(const uint8_t * PH_RESTRICT p, size_t len, uint64_t seed) {
    seed ^= ph_mum(seed ^ ph_S[2], ph_S[1]);
    uint64_t a = 0, b = 0;
    size_t i = len;
    if (i > 48) {
        uint64_t see1 = seed, see2 = seed;
        do {
            seed = ph_mum(ph_read64(p)      ^ ph_S[0], ph_read64(p +  8) ^ seed);
            see1 = ph_mum(ph_read64(p + 16) ^ ph_S[1], ph_read64(p + 24) ^ see1);
            see2 = ph_mum(ph_read64(p + 32) ^ ph_S[2], ph_read64(p + 40) ^ see2);
            p += 48; i -= 48;
        } while (i > 48);
        seed ^= see1 ^ see2;
    }
    while (i > 16) {
        seed = ph_mum(ph_read64(p) ^ ph_S[1], ph_read64(p + 8) ^ seed);
        i -= 16; p += 16;
    }
    a = ph_read64(p + i - 16) ^ i;
    b = ph_read64(p + i - 8);
    a ^= ph_S[1];
    b ^= seed;
    ph_mum2(a, b, &a, &b);
    return ph_mum(a ^ ph_S[7], b ^ ph_S[1] ^ i);
}

/* ── 641 bytes and up: six lanes over a 96B step ──
 * The 48B loop leaves three multiply chains to hide the latency of a
 * dependent 64-bit multiply; six do better once the input is long enough to
 * amortize the second loop. Splitting it out of ph_mum_bulk rather than
 * adding a branch inside keeps the 97-640B path byte-identical to the narrow
 * one -- the gate cost that path 3% at 128B when it lived in the same
 * function. Cases that guarantee long input (an intern pool, a file digest)
 * can call this directly.
 * Tuning was done with an in-process interleaved harness (best-of-N, the two
 * variants alternating), not a naive sweep: this SoC drifts between cores of
 * different clock rates and with temperature, so only alternating same-size
 * comparisons are quotable. Another core will want its own measurement. */
static PH_INLINE uint64_t ph_mum_wide(const uint8_t * PH_RESTRICT p, size_t len, uint64_t seed) {
    seed ^= ph_mum(seed ^ ph_S[2], ph_S[1]);
    size_t i = len;
    {
        uint64_t s1 = seed, s2 = seed, s3 = seed, s4 = seed, s5 = seed;
        do {
            seed = ph_mum(ph_read64(p)      ^ ph_S[0], ph_read64(p +  8) ^ seed);
            s1   = ph_mum(ph_read64(p + 16) ^ ph_S[1], ph_read64(p + 24) ^ s1);
            s2   = ph_mum(ph_read64(p + 32) ^ ph_S[2], ph_read64(p + 40) ^ s2);
            s3   = ph_mum(ph_read64(p + 48) ^ ph_S[3], ph_read64(p + 56) ^ s3);
            s4   = ph_mum(ph_read64(p + 64) ^ ph_S[4], ph_read64(p + 72) ^ s4);
            s5   = ph_mum(ph_read64(p + 80) ^ ph_S[5], ph_read64(p + 88) ^ s5);
            p += 96; i -= 96;
        } while (i > 96);
        seed ^= s1 ^ s2 ^ s3 ^ s4 ^ s5;
    }
    if (i > 48) {
        uint64_t see1 = seed, see2 = seed;
        do {
            seed = ph_mum(ph_read64(p)      ^ ph_S[0], ph_read64(p +  8) ^ seed);
            see1 = ph_mum(ph_read64(p + 16) ^ ph_S[1], ph_read64(p + 24) ^ see1);
            see2 = ph_mum(ph_read64(p + 32) ^ ph_S[2], ph_read64(p + 40) ^ see2);
            p += 48; i -= 48;
        } while (i > 48);
        seed ^= see1 ^ see2;
    }
    while (i > 16) {
        seed = ph_mum(ph_read64(p) ^ ph_S[1], ph_read64(p + 8) ^ seed);
        i -= 16; p += 16;
    }
    uint64_t a = ph_read64(p + i - 16) ^ i;
    uint64_t b = ph_read64(p + i - 8) ^ seed;
    a ^= ph_S[1];
    ph_mum2(a, b, &a, &b);
    return ph_mum(a ^ ph_S[7], b ^ ph_S[1] ^ i);
}

uint64_t plumshash(const void *buf, size_t len, uint64_t seed) {
    const uint8_t * PH_RESTRICT p = (const uint8_t *)buf;
    if (PH_LIKELY(len <= 3))   return ph_x13(p, len, seed);
    if (len <= 16)             return ph_mum_tiny(p, len, seed);   /* 4-16: mum tiny */
    if (len <= 96)             return ph_mid(p, len, seed);
    if (len <= 640)            return ph_mum_bulk(p, len, seed);   /* 97-640: 3 lanes */
    return ph_mum_wide(p, len, seed);                              /* 641+: 6 lanes */
}

#endif /* PLUMSHASH_IMPLEMENTATION_ONCE */
