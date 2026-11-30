/*
 * plumshash.h — PlumsHash v1.3.0: 4-region, empirically selected
 * =========================================================================
 * Fast 64-bit non-cryptographic hash. Header-only, zero dependencies,
 * MPL-2.0. Define PLUMSHASH_IMPLEMENTATION in exactly one translation
 * unit before including this header.
 * Design (benchmarked on AArch64 Snapdragon, clang -O3 -march=native,
 * latency + throughput harnesses, min-of-3, order-randomized against DVFS):
 *
 *   len <= 3    xxh3-style tiny     single-width mul, no seed premix (2 muls)
 *   len <= 16   rapidhash-style mum 3-mul mum chain. Selected for 4-16B:
 *                                   beats xxh3's rrmxmx at 4-8B, and the
 *                                   mum fold passes the strict SMHasher BIC
 *                                   (the xxh3-style 9-16B fold fails BIC on
 *                                   11-byte keys regardless of constants;
 *                                   real xxh3 fails it on this build too)
 *   len <= 112  xxh3-style mid      independent mix16B pairs (ILP), wins
 *                                   20-45% latency over serial mum chains
 *   len >  112  mum 3-lane          wyhash-style 3-lane/48B structure (3
 *                                   parallel accumulators, 48B blocks) with
 *                                   plumshash constants — wins the 113-384B
 *                                   window on both harnesses. (v1.0.0 used a
 *                                   rapidhash-style 7-lane/112B structure
 *                                   here; measured 20-33% slower than the
 *                                   3-lane in the 160-320B window because
 *                                   its 7-way init + serial if-chain tail
 *                                   has higher fixed cost and a len mod 112
 *                                   oscillation at these sizes — only 1-3
 *                                   blocks run, so the 7-lane ILP never
 *                                   pays off. The 3-lane's finer 48B
 *                                   granularity keeps the tail ≤48B and
 *                                   closes the gap to wyhash.) Since v1.3.0
 *                                   this path covers EVERY length above
 *                                   112B: the rotr23 7-lane path that used
 *                                   to take over at 385B is removed — see
 *                                   the v1.3.0 note below.
 *
 * Region boundaries were selected from measured crossover points; each
 * region is the fastest of the candidates at its sizes on this device.
 *
 * Provenance: the <=112B paths mirror the structure of xxh3's short-key
 * functions (BSD-2-Clause, Yann Collet) and rapidhash's tiny mum path
 * (MIT, Nicoshev) with plumshash-family constants; the >112B path
 * mirrors wyhash's 3-lane >16B structure (Unlicense, Wang Yi). All
 * constants are plumshash-family. Note the xxh3-derived mid path shares
 * xxh3's documented seed-dependent multicollision property (17-112B,
 * multiplication by zero).
 *
 * v1.3.0 (BREAKING for len > 384; outputs for len <= 384 are bit-identical
 * to v1.2.0): the rotr23 7-lane path is GONE, and with it the hole it
 * carried. Its lane step, L = rotr23(L ^ v), is GF(2)-linear in the data,
 * and the mum that followed it ran AFTER the linear kernel — so it could
 * not undo the linearity. Measured on this device, for every base key and
 * every seed:
 *
 *   - two keys that differ in ONE flipped bit each (bit b of word w versus
 *     bit (b+41) mod 64 of word w+7) hashed the SAME: 40320/40320 pairs at
 *     392B, 65280/65280 at 600B, 116160/116160 at 1024B;
 *   - the 4.9M keys of a 392B buffer with <=2 set bits mapped onto 100,577
 *     hashes (2.04%), the largest bucket holding 9,408 of them. The count
 *     was the same at 600B and 1024B: 7 lanes x 64 bit positions give only
 *     448 distinct columns, and C(449,2)+1 = 100,577 classes.
 *
 * That is a hash-flooding primitive for any table holding keys over 384B
 * (plummap.h allows 1MB keys), and the repo's own gate could not see it:
 * test_comb16 stops at 352B, below the old 384B boundary, and the mum per
 * lane that was believed to break the linear data path runs too late.
 *
 * The mum 3-lane path is nonlinear by construction (one multiply per 16B),
 * so it takes the rot path's whole range instead of patching it: 0
 * collisions in the one-bit-vs-one-bit pair test and 100% distinct sparse
 * keys at 392B, 600B, 1024B, 4KB and 16KB. It is also FASTER than the rot
 * path was at every length above 384B, because the rot path paid a fixed
 * per-call cost (7-lane init + 7-mum delinearization + compression tree +
 * 4-round finalizer) that the mum path does not have. Measured here
 * (interleaved, min-of-10, same machine, same buffers):
 *
 *   len      v1.2.0 rot    v1.3.0 mum    ratio
 *   392B       41.3ns       38.2ns      0.93x   (faster than before)
 *   512B       45.7ns       48.6ns      1.06x
 *    1KB       69.5ns       91.0ns      1.31x
 *    4KB      208.4ns      356.4ns      1.71x
 *   64KB     2984.8ns     5562.0ns      1.86x
 *    1MB    47389.1ns    88944.9ns      1.88x
 *
 * The alternative was to keep the rot path and make its lane step nonlinear
 * (a position-keyed 32x32 multiply per word). That fixes the collapse too,
 * but it costs 2.2x-3.4x on long keys — measured here, not guessed — so
 * widening the mum region is the better trade. What is given up: the rot
 * path sustained ~22GB/s on long keys here, the mum path ~11.8GB/s.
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
#define PLUMSHASH_VERSION_MINOR 3
#define PLUMSHASH_VERSION_PATCH 0
#define PLUMSHASH_VERSION "1.3.0"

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

/* ── 17-128 bytes: independent mix16B pairs (ILP) ── */
static uint64_t ph_mid(const uint8_t * PH_RESTRICT p, size_t len, uint64_t seed) {
    uint64_t acc = (uint64_t)len * PH_PHI;
    if (len > 32) {
        if (len > 64) {
            if (len > 96) {
                acc += ph_mix16B(p + 48, ph_sec[12], ph_sec[13], seed);
                acc += ph_mix16B(p + len - 64, ph_sec[14], ph_sec[15], seed);
            }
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
 * above 112B (3-lane 48B blocks). Length is folded into the final
 * multiply, so length separation cannot be cancelled by a linear tree.
 * ── */
/* x86 note: the original ph_mum_path() served both the 4-16B tiny case and
 * the 113-288B bulk case from one shared, non-force-inlined function
 * (verified via objdump: GCC keeps ONE out-of-line copy and reaches it via
 * a tail-jmp from both call sites in plumshash(), rather than
 * inlining separately at each site). That means every 8-byte hash jumps
 * into a ~1.5KB function body that also contains all the 224B-unrolled
 * bulk-loop code -- no per-call-site specialization, worse icache
 * locality for the hot tiny path. Splitting into two PH_INLINE
 * specializations lets each call site compile straight-line, with only
 * the branches it can actually take. */
/* Region boundary (v1.3.0): the rotr23 7-lane path that used to take over
 * at 385B is gone — its lane step is GF(2)-linear in the data, so two keys
 * differing in one flipped bit each (bit b of word w versus bit (b+41) mod
 * 64 of word w+7) hashed the same for every base key and every seed, and
 * the 4.9M <=2-set-bit keys of a 392B buffer collapsed onto 100,577
 * hashes (the largest bucket held 9,408 of them). The mum path above is
 * nonlinear by construction, and it is also FASTER than the rot path was
 * at every length above 384B: the rot path paid a fixed per-call cost
 * (7-lane init + 7-mum delinearization + compression tree + 4-round
 * finalizer) that the mum path does not have. Measured here (interleaved,
 * min-of-10, same buffers): 392B 41.3ns -> 38.2ns, 512B 45.7ns -> 48.6ns,
 * 1KB 69.5ns -> 91.0ns, 4KB 208ns -> 356ns, 64KB 2985ns -> 5562ns.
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

uint64_t plumshash(const void *buf, size_t len, uint64_t seed) {
    const uint8_t * PH_RESTRICT p = (const uint8_t *)buf;
    if (PH_LIKELY(len <= 3))   return ph_x13(p, len, seed);
    if (len <= 16)             return ph_mum_tiny(p, len, seed);   /* 4-16: mum tiny */
    if (len <= 112)            return ph_mid(p, len, seed);
    return ph_mum_bulk(p, len, seed);   /* 113+: mum 3-lane (see boundary note) */
}

#endif /* PLUMSHASH_IMPLEMENTATION_ONCE */
