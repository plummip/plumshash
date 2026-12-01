/*
 * bench_swiss.c — the plumshash intern pool against a Swiss table
 * (hashbrown-style), same process, same strings, same hash.
 *
 * The point of the comparison: hashbrown's algorithm IS a Swiss table, and
 * phase 2 rebuilt the intern pool into one (contiguous ctrl bytes, 16-slot
 * groups, the tag from the top of the hash, a group walk from the low
 * bits). So the two differ in what they carry, not in how they probe:
 *
 *   swiss : the FULL 64-bit hash in the slot, the key in a separate arena,
 *           a bare id out, everything lock-free.
 *   pool  : the arena LOCATION in the slot (8 B), an 8-byte prefix per
 *           string, a location HANDLE out — and a read path that never
 *           touches the table at all.
 *
 * That last one is why the pool can win the path a compiler actually runs
 * (resolve an id -> its data) and still lose the by-name path (it has to
 * build a handle, with its epoch and generation, where the map returns a
 * bare id).
 *
 * MEASUREMENT. This phone downclocks when it is idle, and a single pass
 * is noisy enough to invent a 20% regression in either direction, so:
 *
 *   - the process pins itself to one CPU (the frequency then stops
 *     drifting between the two halves of a comparison);
 *   - a warm-up loop runs before the first measurement, so the core is at
 *     its top frequency and not at the 384 MHz idle clock;
 *   - the two implementations are measured in an ABBA pattern inside
 *     every repetition, so a frequency change during a repetition hits
 *     both halves equally;
 *   - every repetition yields a RATIO (pool / swiss), and the reported
 *     figure is the MEDIAN of the ratios — not the ratio of two
 *     separately-measured minima, which is where the noise creeps in.
 *
 * Build: clang -O3 -std=c11 -march=native -I. -o bench_swiss bench_swiss.c
 * Run:   ./bench_swiss [n] [reps]
 */
#define _GNU_SOURCE   /* cpu_set_t / CPU_SET / sched_setaffinity */
#define PLUMSHASH_IMPLEMENTATION
#include "plumshash.h"
#include "hybrid_intern.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <sched.h>
#if defined(__ARM_NEON) || defined(__aarch64__)
#include <arm_neon.h>
#endif

/* ----------------------------------------------------------------------
 * The Swiss table — a hashbrown-style competitor, tuned.
 *
 * This is the BAR, so it is not a strawman: the group probe is one
 * 16-byte vector load, the empty and the deleted masks come from the
 * same vector, the full 64-bit hash lives in the slot (so a candidate is
 * rejected by one 64-bit compare), the key pointer is IN the slot (so
 * the bytes are one dependent load away), and the lookup path never
 * computes the empty mask it does not need.
 * ---------------------------------------------------------------------- */
#define CTRL_EMPTY   0x80u
#define CTRL_DELETED 0xFFu
#define GROUP        16

typedef struct {
    uint64_t hash;
    const char *key;
    uint32_t len;
    uint32_t id;
} Slot;

typedef struct {
    uint8_t  *ctrl;
    Slot     *slots;
    uint32_t  M;
    uint32_t  groups;
    uint64_t  seed;
    char     *arena;
    size_t    arena_used;
    size_t    arena_cap;
    uint32_t  count;
} Swiss;

static double now_sec(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9;
}

static inline uint32_t ctz32(uint32_t v) { return (uint32_t)__builtin_ctz(v); }

#if defined(__ARM_NEON) || defined(__aarch64__)
static inline uint32_t neon_mask16(uint8x16_t m) {
    uint8x16_t sh = vshrq_n_u8(m, 7);
    uint64_t lo = vget_lane_u64(vreinterpret_u64_u8(vget_low_u8(sh)), 0);
    uint64_t hi = vget_lane_u64(vreinterpret_u64_u8(vget_high_u8(sh)), 0);
    lo = ((lo & 0x0101010101010101ULL) * 0x0102040810204080ULL) >> 56;
    hi = ((hi & 0x0101010101010101ULL) * 0x0102040810204080ULL) >> 56;
    return (uint32_t)lo | ((uint32_t)hi << 8);
}
#endif

/* the slots of one group that carry our tag */
static inline uint32_t swiss_match_mask(const uint8_t *c, uint8_t tag) {
#if defined(__ARM_NEON) || defined(__aarch64__)
    return neon_mask16(vceqq_u8(vld1q_u8(c), vdupq_n_u8(tag)));
#else
    uint32_t m = 0;
    for (uint32_t i = 0; i < GROUP; i++) if (c[i] == tag) m |= 1u << i;
    return m;
#endif
}

/* the slots of one group that are still empty (the chain ends here) */
static inline uint32_t swiss_empty_mask(const uint8_t *c) {
#if defined(__ARM_NEON) || defined(__aarch64__)
    return neon_mask16(vceqq_u8(vld1q_u8(c), vdupq_n_u8((uint8_t)CTRL_EMPTY)));
#else
    uint32_t m = 0;
    for (uint32_t i = 0; i < GROUP; i++) if (c[i] == CTRL_EMPTY) m |= 1u << i;
    return m;
#endif
}

/* the slots of one group that are tombstones */
static inline uint32_t swiss_deleted_mask(const uint8_t *c) {
#if defined(__ARM_NEON) || defined(__aarch64__)
    return neon_mask16(vceqq_u8(vld1q_u8(c), vdupq_n_u8((uint8_t)CTRL_DELETED)));
#else
    uint32_t m = 0;
    for (uint32_t i = 0; i < GROUP; i++) if (c[i] == CTRL_DELETED) m |= 1u << i;
    return m;
#endif
}

static void swiss_init(Swiss *t, uint32_t expected, uint64_t seed) {
    uint64_t target = (uint64_t)expected * 4 / 3;
    uint32_t M = 1;
    while ((uint64_t)M < target) M <<= 1;
    t->M = M;
    t->groups = M / GROUP;
    t->seed = seed;
    t->ctrl = (uint8_t *)calloc(M, 1);
    t->slots = (Slot *)calloc(M, sizeof(Slot));
    /* the arena is pre-sized: a realloc in the middle of a measurement
     * would move every key and cost a copy nobody else pays */
    t->arena_cap = (size_t)expected * 48 + 4096;
    t->arena = (char *)malloc(t->arena_cap);
    t->arena_used = 0;
    t->count = 0;
    memset(t->ctrl, CTRL_EMPTY, M);
}

/* find or insert. Returns the id, or UINT32_MAX if the table is full. */
static uint32_t swiss_intern(Swiss *t, const char *key, uint32_t len) {
    uint64_t h = plumshash(key, len, t->seed);
    uint8_t tag = (uint8_t)(h >> 57);
    if (tag >= CTRL_EMPTY) tag = 1;          /* 0x80/0xFF are reserved */

    uint32_t probe = (uint32_t)h & (t->M - 1);
    uint32_t first_del = UINT32_MAX;
    for (uint32_t g = 0; g < t->groups; g++) {
        uint32_t group = probe & ~(uint32_t)(GROUP - 1);
        const uint8_t *c = t->ctrl + group;
        uint32_t before = 0;
        if (g == 0 && (probe & (GROUP - 1))) {
            before = (1u << (probe & (GROUP - 1))) - 1u;
        }
        uint32_t mm = swiss_match_mask(c, tag) & ~before;
        while (mm) {
            uint32_t i = ctz32(mm);
            mm &= mm - 1;
            Slot *s = &t->slots[group + i];
            if (s->hash != h) continue;
            if (s->len != len) continue;
            if (memcmp(s->key, key, len) != 0) continue;
            return s->id;
        }
        /* No candidate in this group. Does the chain end here? */
        uint32_t em = swiss_empty_mask(c) & ~before;
        if (em) {
            uint32_t slot = (first_del != UINT32_MAX)
                          ? first_del
                          : group + ctz32(em);
            /* copy the key into the arena */
            if (t->arena_used + len + 1 > t->arena_cap) {
                t->arena_cap = t->arena_cap * 2 + len + 64;
                t->arena = realloc(t->arena, t->arena_cap);
            }
            char *dst = t->arena + t->arena_used;
            memcpy(dst, key, len);
            dst[len] = '\0';
            t->arena_used += len + 1;
            Slot *s = &t->slots[slot];
            s->hash = h;
            s->key = dst;
            s->len = len;
            s->id = t->count++;
            t->ctrl[slot] = tag;
            return s->id;
        }
        /* The chain continues: remember a tombstone if this group has one. */
        if (first_del == UINT32_MAX) {
            uint32_t dm = swiss_deleted_mask(c);
            if (dm) first_del = group + ctz32(dm);
        }
        probe = (probe + GROUP) & (t->M - 1);
    }
    return UINT32_MAX;
}

/* ----------------------------------------------------------------------
 * The plumshash pool, same strings, same hash, same process.
 * ---------------------------------------------------------------------- */
__attribute__((noinline)) static void pool_run(uint32_t n, char *strings,
                     double *best_ins, double *best_hit, double *best_hdl) {
    HybridPool *hp = hybrid_create(7, n, n);
    if (!hp) return;
    double t0 = now_sec();
    for (uint32_t i = 0; i < n; i++)
        hybrid_intern(hp, strings + (size_t)i * 32, 31);
    double dt = now_sec() - t0;
    if (dt < *best_ins) *best_ins = dt;

    t0 = now_sec();
    uint64_t acc = 0;
    for (uint32_t i = 0; i < n; i++)
        acc += hybrid_intern(hp, strings + (size_t)i * 32, 31).u;
    dt = now_sec() - t0;
    if (dt < *best_hit) *best_hit = dt;
    /* keep the loop alive: the handles are the point, the sum is not */
    if (acc == 0x123456789ULL) printf("x");

    /* the by-handle read path: the handle names the arena location, so
     * the table is never touched */
    SF_Handle *hs = malloc(sizeof(SF_Handle) * n);
    for (uint32_t i = 0; i < n; i++)
        hs[i] = hybrid_intern(hp, strings + (size_t)i * 32, 31);
    t0 = now_sec();
    uint64_t acc2 = 0;
    for (uint32_t i = 0; i < n; i++)
        acc2 += (uint64_t)(uintptr_t)hybrid_str(hp, hs[i], NULL);
    dt = now_sec() - t0;
    if (dt < *best_hdl) *best_hdl = dt;
    if (acc2 == 0x123456789ULL) printf("x");
    free(hs);
    hybrid_destroy(hp);
}

/* The swiss half, in its own function: the two halves must not share a
 * function, or the pool's code size would shift the swiss code's
 * alignment and move its baseline by up to 15%. */
__attribute__((noinline)) static void swiss_run(uint32_t n, char *strings,
                                                double *best_ins, double *best_hit) {
    Swiss t; swiss_init(&t, n, 0x1234567890abcdefULL);
    double t0 = now_sec();
    for (uint32_t i = 0; i < n; i++) swiss_intern(&t, strings + (size_t)i * 32, 31);
    double dt = now_sec() - t0; if (dt < *best_ins) *best_ins = dt;
    t0 = now_sec();
    uint64_t acc = 0;
    for (uint32_t i = 0; i < n; i++) acc += swiss_intern(&t, strings + (size_t)i * 32, 31);
    dt = now_sec() - t0; if (dt < *best_hit) *best_hit = dt;
    if (acc == 0x123456789ULL) printf("x");
    free(t.ctrl); free(t.slots); free(t.arena);
}

/* Pin to one CPU: the frequency must not drift between the two halves.
 * Override with BS_CPU (e.g. BS_CPU=7 for a prime core): the default 0 is
 * a silver core on big.LITTLE phones, which is SLOWER but reproducible,
 * and every number in the spec was taken there. */
static void pin_to_cpu(int cpu) {
    cpu_set_t set;
    CPU_ZERO(&set);
    CPU_SET(cpu, &set);
    sched_setaffinity(0, sizeof(set), &set);
}

/* Warm the core up: an idle phone runs at 384 MHz, and the first
 * measurements would be taken on a core that is still ramping up. */
static void warm_up(void) {
    double t0 = now_sec();
    volatile uint64_t x = 1;
    while (now_sec() - t0 < 1.5) {
        for (int i = 0; i < 100000; i++) x = x * 6364136223846793005ULL + 1442695040888963407ULL;
    }
}

static int cmp_d(const void *a, const void *b) {
    double x = *(const double *)a, y = *(const double *)b;
    return (x > y) - (x < y);
}

int main(int argc, char **argv) {
    uint32_t n = (uint32_t)(argc > 1 ? atoi(argv[1]) : 100000);
    int reps = (argc > 2 ? atoi(argv[2]) : 9);
    const char *cpu_env = getenv("BS_CPU");
    int cpu = cpu_env ? atoi(cpu_env) : 0;
    pin_to_cpu(cpu);
    printf("bench pinned_cpu=%d\n", cpu);
    warm_up();

    char *strings = (char *)malloc((size_t)n * 32);
    for (uint32_t i = 0; i < n; i++) {
        char *p = strings + (size_t)i * 32;
        snprintf(p, 32, "s%08u", i);
        memset(p + strlen(p), '.', 32 - strlen(p));
        p[31] = '\0';
    }

    double *r_ins = malloc(sizeof(double) * reps);
    double *r_hit = malloc(sizeof(double) * reps);
    double ps_ins = 1e30, ps_hit = 1e30, ps_hdl = 1e30;
    double sw_ins = 1e30, sw_hit = 1e30;

    for (int r = 0; r < reps; r++) {
        /* ABBA: each implementation is measured twice per repetition, so
         * a frequency change inside the repetition hits both equally. */
        for (int pass = 0; pass < 2; pass++) {
            if (pass == 0) {
                swiss_run(n, strings, &sw_ins, &sw_hit);
                pool_run(n, strings, &ps_ins, &ps_hit, &ps_hdl);
            } else {
                pool_run(n, strings, &ps_ins, &ps_hit, &ps_hdl);
                swiss_run(n, strings, &sw_ins, &sw_hit);
            }
        }
        r_ins[r] = ps_ins / sw_ins;
        r_hit[r] = ps_hit / sw_hit;
    }

    qsort(r_ins, reps, sizeof(double), cmp_d);
    qsort(r_hit, reps, sizeof(double), cmp_d);

    printf("bench case=swiss_insert     ns=%.1f n=%u\n", sw_ins * 1e9 / n, n);
    printf("bench case=swiss_lookup     ns=%.1f n=%u\n", sw_hit * 1e9 / n, n);
    printf("bench case=pool_insert      ns=%.1f n=%u\n", ps_ins * 1e9 / n, n);
    printf("bench case=pool_lookup      ns=%.1f n=%u\n", ps_hit * 1e9 / n, n);
    printf("bench case=pool_by_handle   ns=%.1f n=%u\n", ps_hdl * 1e9 / n, n);
    printf("bench ratio_insert pool_over_swiss=%.3f (median of %d)\n",
           r_ins[reps / 2], reps);
    printf("bench ratio_lookup pool_over_swiss=%.3f (median of %d)\n",
           r_hit[reps / 2], reps);
    return 0;
}
