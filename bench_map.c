/* bench_map.c — the key -> value table against a Swiss-style one.
 *
 * Same strings, same hash function (plumshash), same ctrl-byte group probe,
 * same process, interleaved ABBA per repetition and a median of the
 * per-repetition RATIOS — because on this device two builds of the same
 * source have been measured 24.6 to 94.7 M ops/s apart. An absolute number
 * from one run is not evidence; a ratio measured inside one repetition is.
 *
 * The baseline is the same shape as bench_swiss's Swiss table, extended
 * with a uint64 value and get/del so it is a MAP and not an intern table:
 *
 *   swiss map   slot = { hash64, key ptr, len, value } = 32 bytes
 *   plummap     slot = { key_loc, key_len, value }    = 16 bytes
 *
 * so plummap's slot is half the size, which is the whole hypothesis: same
 * probe, half the bytes to stream on every miss, and a key location that
 * is an arena coordinate instead of a pointer.
 *
 * Build: make bench_map     Run: ./bench_map [n] [reps]
 */
#define _GNU_SOURCE
#define PLUMSHASH_IMPLEMENTATION
#include "plumshash.h"
#include "plummap.h"

#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#if defined(__ARM_NEON) || defined(__aarch64__)
#include <arm_neon.h>
#endif

/* ----------------------------------------------------------------------
 * baseline: a Swiss-style key -> value map, 32-byte slots
 * ---------------------------------------------------------------------- */
#define CTRL_EMPTY   0x80u
#define CTRL_DELETED 0xFFu
#define GROUP        16

typedef struct {
    uint64_t hash;
    const char *key;
    uint32_t len;
    uint32_t _pad;
    uint64_t value;
} MSlot;

typedef struct {
    uint8_t *ctrl;
    MSlot   *slots;
    uint32_t M;
    uint32_t groups;
    uint64_t seed;
    char    *arena;
    size_t   arena_used, arena_cap;
    uint32_t count;
} MSwiss;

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

static inline uint32_t m_match_mask(const uint8_t *c, uint8_t tag) {
#if defined(__ARM_NEON) || defined(__aarch64__)
    return neon_mask16(vceqq_u8(vld1q_u8(c), vdupq_n_u8(tag)));
#else
    uint32_t m = 0;
    for (uint32_t i = 0; i < GROUP; i++) if (c[i] == tag) m |= 1u << i;
    return m;
#endif
}
static inline uint32_t m_empty_mask(const uint8_t *c) {
#if defined(__ARM_NEON) || defined(__aarch64__)
    return neon_mask16(vceqq_u8(vld1q_u8(c), vdupq_n_u8((uint8_t)CTRL_EMPTY)));
#else
    uint32_t m = 0;
    for (uint32_t i = 0; i < GROUP; i++) if (c[i] == CTRL_EMPTY) m |= 1u << i;
    return m;
#endif
}
static inline uint32_t m_deleted_mask(const uint8_t *c) {
#if defined(__ARM_NEON) || defined(__aarch64__)
    return neon_mask16(vceqq_u8(vld1q_u8(c), vdupq_n_u8((uint8_t)CTRL_DELETED)));
#else
    uint32_t m = 0;
    for (uint32_t i = 0; i < GROUP; i++) if (c[i] == CTRL_DELETED) m |= 1u << i;
    return m;
#endif
}

static void mswiss_init(MSwiss *t, uint32_t expected, uint64_t seed) {
    uint64_t target = (uint64_t)expected * 4 / 3;
    uint32_t M = 1;
    while ((uint64_t)M < target) M <<= 1;
    t->M = M;
    t->groups = M / GROUP;
    t->seed = seed;
    t->ctrl = (uint8_t *)calloc(M, 1);
    t->slots = (MSlot *)calloc(M, sizeof(MSlot));
    t->arena_cap = (size_t)expected * 48 + 4096;
    t->arena = (char *)malloc(t->arena_cap);
    t->arena_used = 0;
    t->count = 0;
    memset(t->ctrl, CTRL_EMPTY, M);
}

static void mswiss_free(MSwiss *t) {
    free(t->ctrl); free(t->slots); free(t->arena);
}

/* find, or (when insert) place. Returns the slot index or UINT32_MAX. */
static uint32_t mswiss_find(MSwiss *t, const char *key, uint32_t len, int insert) {
    uint64_t h = plumshash(key, len, t->seed);
    uint8_t tag = (uint8_t)(h >> 57);
    if (tag >= CTRL_EMPTY) tag = 1;

    uint32_t probe = (uint32_t)h & (t->M - 1);
    uint32_t first_del = UINT32_MAX;
    for (uint32_t g = 0; g < t->groups; g++) {
        uint32_t group = probe & ~(uint32_t)(GROUP - 1);
        const uint8_t *c = t->ctrl + group;
        uint32_t before = 0;
        if (g == 0 && (probe & (GROUP - 1)))
            before = (1u << (probe & (GROUP - 1))) - 1u;

        uint32_t mm = m_match_mask(c, tag) & ~before;
        while (mm) {
            uint32_t i = ctz32(mm);
            mm &= mm - 1u;
            MSlot *s = &t->slots[group + i];
            if (s->hash != h || s->len != len) continue;
            if (memcmp(s->key, key, len) != 0) continue;
            return group + i;
        }
        uint32_t em = m_empty_mask(c) & ~before;
        if (em) {
            if (!insert) return UINT32_MAX;
            uint32_t slot = (first_del != UINT32_MAX) ? first_del : group + ctz32(em);
            if (t->arena_used + len + 1 > t->arena_cap) {
                t->arena_cap = t->arena_cap * 2 + len + 64;
                t->arena = (char *)realloc(t->arena, t->arena_cap);
            }
            char *dst = t->arena + t->arena_used;
            memcpy(dst, key, len);
            dst[len] = '\0';
            t->arena_used += len + 1u;
            MSlot *s = &t->slots[slot];
            s->hash = h; s->key = dst; s->len = len; s->value = 0;
            t->ctrl[slot] = tag;
            t->count++;
            return slot;
        }
        if (insert && first_del == UINT32_MAX) {
            uint32_t dm = m_deleted_mask(c) & ~before;
            if (dm) first_del = group + ctz32(dm);
        }
        probe = (probe + GROUP) & (t->M - 1);
    }
    return UINT32_MAX;
}

static inline void mswiss_put(MSwiss *t, const char *key, uint32_t len, uint64_t v) {
    uint32_t s = mswiss_find(t, key, len, 1);
    if (s != UINT32_MAX) t->slots[s].value = v;
}

static inline uint64_t mswiss_get(MSwiss *t, const char *key, uint32_t len, int *hit) {
    uint32_t s = mswiss_find(t, key, len, 0);
    *hit = s != UINT32_MAX;
    return *hit ? t->slots[s].value : 0;
}

/* ----------------------------------------------------------------------
 * the two halves, in separate functions (code alignment: see bench_swiss)
 * ---------------------------------------------------------------------- */
typedef struct { double put, get, miss, upd; } Times;

static void note(double *best, double dt, uint32_t n) {
    double ns = dt * 1e9 / (double)n;
    if (ns < *best) *best = ns;
}

__attribute__((noinline)) static void map_half(uint32_t n, const char *keys,
                                               uint32_t klen, Times *t) {
    PlMap *m = pl_map_new(n);
    double t0 = now_sec();
    for (uint32_t i = 0; i < n; i++)
        pl_map_put(m, keys + (size_t)i * klen, klen - 1u, i + 1u, NULL);
    note(&t->put, now_sec() - t0, n);

    uint64_t acc = 0;
    t0 = now_sec();
    for (uint32_t i = 0; i < n; i++) {
        uint64_t v = 0;
        acc += pl_map_get(m, keys + (size_t)i * klen, klen - 1u, &v) ? v : 0;
    }
    note(&t->get, now_sec() - t0, n);

    /* update in place: one probe, one store, no key copy */
    t0 = now_sec();
    for (uint32_t i = 0; i < n; i++)
        pl_map_put(m, keys + (size_t)i * klen, klen - 1u, acc + i, NULL);
    note(&t->upd, now_sec() - t0, n);

    /* the miss half: same keys, first byte flipped in the last char */
    char miss_key[64];
    memcpy(miss_key, keys, klen);
    miss_key[klen - 2] = 'z';
    t0 = now_sec();
    for (uint32_t i = 0; i < n; i++) {
        uint64_t v = 0;
        acc += pl_map_get(m, miss_key, klen - 1u, &v) ? v : 1;
    }
    note(&t->miss, now_sec() - t0, n);
    if (acc == 0x123456789ULL) printf("x");
    pl_map_free(m);
}

__attribute__((noinline)) static void swiss_half(uint32_t n, const char *keys,
                                                 uint32_t klen, Times *t) {
    MSwiss m;
    mswiss_init(&m, n, 0x1234567890abcdefULL);
    double t0 = now_sec();
    for (uint32_t i = 0; i < n; i++)
        mswiss_put(&m, keys + (size_t)i * klen, klen - 1u, i + 1u);
    note(&t->put, now_sec() - t0, n);

    uint64_t acc = 0;
    int hit = 0;
    t0 = now_sec();
    for (uint32_t i = 0; i < n; i++)
        acc += mswiss_get(&m, keys + (size_t)i * klen, klen - 1u, &hit);
    note(&t->get, now_sec() - t0, n);

    t0 = now_sec();
    for (uint32_t i = 0; i < n; i++)
        mswiss_put(&m, keys + (size_t)i * klen, klen - 1u, acc + i);
    note(&t->upd, now_sec() - t0, n);

    char miss_key[64];
    memcpy(miss_key, keys, klen);
    miss_key[klen - 2] = 'z';
    t0 = now_sec();
    for (uint32_t i = 0; i < n; i++)
        acc += mswiss_get(&m, miss_key, klen - 1u, &hit) ? 0 : 1;
    note(&t->miss, now_sec() - t0, n);
    if (acc == 0x123456789ULL) printf("x");
    mswiss_free(&m);
}

static void pin_to_cpu(int cpu) {
    cpu_set_t set;
    CPU_ZERO(&set);
    CPU_SET(cpu, &set);
    sched_setaffinity(0, sizeof(set), &set);
}

static void warm_up(void) {
    double t0 = now_sec();
    volatile uint64_t x = 1;
    while (now_sec() - t0 < 1.5)
        for (int i = 0; i < 100000; i++)
            x = x * 6364136223846793005ULL + 1442695040888963407ULL;
}

static int cmp_d(const void *a, const void *b) {
    double x = *(const double *)a, y = *(const double *)b;
    return (x > y) - (x < y);
}

int main(int argc, char **argv) {
    uint32_t n = (uint32_t)(argc > 1 ? atoi(argv[1]) : 100000);
    int reps = (argc > 2 ? atoi(argv[2]) : 9);
    const char *cpu_env = getenv("BM_CPU");
    int cpu = cpu_env ? atoi(cpu_env) : 0;
    pin_to_cpu(cpu);
    printf("bench pinned_cpu=%d n=%u reps=%d\n", cpu, n, reps);
    warm_up();

    const uint32_t klen = 32;
    char *keys = (char *)malloc((size_t)n * klen);
    for (uint32_t i = 0; i < n; i++) {
        char *p = keys + (size_t)i * klen;
        snprintf(p, klen, "s%08u", i);
        memset(p + strlen(p), '.', klen - 1u - strlen(p));
        p[klen - 1] = '\0';
    }

    Times map = { 1e30, 1e30, 1e30, 1e30 };
    Times sw  = { 1e30, 1e30, 1e30, 1e30 };
    double *r_put = malloc(sizeof(double) * (size_t)reps);
    double *r_get = malloc(sizeof(double) * (size_t)reps);
    double *r_ms  = malloc(sizeof(double) * (size_t)reps);
    double *r_upd = malloc(sizeof(double) * (size_t)reps);

    for (int r = 0; r < reps; r++) {
        Times a = { 1e30, 1e30, 1e30, 1e30 }, b = { 1e30, 1e30, 1e30, 1e30 };
        /* ABBA: a frequency change inside a repetition hits both halves. */
        map_half(n, keys, klen, &a);
        swiss_half(n, keys, klen, &b);
        swiss_half(n, keys, klen, &b);
        map_half(n, keys, klen, &a);
        if (a.put < map.put) map.put = a.put;
        if (a.get < map.get) map.get = a.get;
        if (a.miss < map.miss) map.miss = a.miss;
        if (a.upd < map.upd) map.upd = a.upd;
        if (b.put < sw.put) sw.put = b.put;
        if (b.get < sw.get) sw.get = b.get;
        if (b.miss < sw.miss) sw.miss = b.miss;
        if (b.upd < sw.upd) sw.upd = b.upd;
        r_put[r] = map.put / sw.put;
        r_get[r] = map.get / sw.get;
        r_ms[r]  = map.miss / sw.miss;
        r_upd[r] = map.upd / sw.upd;
    }

    qsort(r_put, (size_t)reps, sizeof(double), cmp_d);
    qsort(r_get, (size_t)reps, sizeof(double), cmp_d);
    qsort(r_ms,  (size_t)reps, sizeof(double), cmp_d);
    qsort(r_upd, (size_t)reps, sizeof(double), cmp_d);

    printf("bench case=swiss_put     ns=%.1f\n", sw.put);
    printf("bench case=swiss_get     ns=%.1f\n", sw.get);
    printf("bench case=swiss_update  ns=%.1f\n", sw.upd);
    printf("bench case=swiss_miss    ns=%.1f\n", sw.miss);
    printf("bench case=map_put       ns=%.1f\n", map.put);
    printf("bench case=map_get       ns=%.1f\n", map.get);
    printf("bench case=map_update    ns=%.1f\n", map.upd);
    printf("bench case=map_miss      ns=%.1f\n", map.miss);
    printf("bench ratio_put    map_over_swiss=%.3f (median of %d)\n", r_put[reps / 2], reps);
    printf("bench ratio_get    map_over_swiss=%.3f (median of %d)\n", r_get[reps / 2], reps);
    printf("bench ratio_update map_over_swiss=%.3f (median of %d)\n", r_upd[reps / 2], reps);
    printf("bench ratio_miss   map_over_swiss=%.3f (median of %d)\n", r_ms[reps / 2], reps);
    return 0;
}
