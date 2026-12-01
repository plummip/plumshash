/*
 * test_mt_chunk.c — concurrent inserts across an arena CHUNK BOUNDARY.
 *
 * The T1 arena is a bump allocator over 1 MB chunks. When a chunk fills up,
 * the allocator appends a new one: `n_chunks++`, `chunks[id] = ...`,
 * `cur_chunk` moves. That is shared bookkeeping, and it has to be
 * serialised. It was not (the insert path prepared its arena data before
 * taking the pool lock, "the bump allocator is atomic"), so two threads
 * inserting while a chunk filled could both be handed the SAME id:
 *
 *   thread A: id = a->n_chunks++   (0)
 *   thread B: id = a->n_chunks++   (still 0 — A's increment not yet visible)
 *   thread A: a->chunks[0] = chunk_A
 *   thread B: a->chunks[0] = chunk_B      <- chunk_A is now unreachable
 *
 * Every handle that names a location in chunk_A now resolves through
 * chunk_B: the offset is out of range (a NULL) or, worse, lands on a
 * DIFFERENT string. Not a leak — silent wrong data.
 *
 * The test interns disjoint strings from N threads into a pool whose first
 * chunk is deliberately small, so the boundary is crossed early and often,
 * then resolves every handle and compares the bytes. Any mismatch is a
 * corruption; the expected values are recomputed rather than stored, so a
 * corrupted entry cannot "agree" with a corrupted expectation.
 *
 * Build: clang -O2 -march=native -pthread -I. -o test_mt_chunk test_mt_chunk.c
 * Run:   ./test_mt_chunk [threads] [strings-per-thread] [rounds]
 *
 * Cheap enough for the gate (a few seconds): the chunk boundary is what is
 * under test, not raw throughput.
 */
#define PLUMSHASH_IMPLEMENTATION
#include "plumshash.h"
#include "hybrid_intern.h"

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define MT_MAXLEN 48

typedef struct {
    HybridPool *hp;
    int         tid;
    int         n;
    SF_Handle  *out;
} MtWorker;

/* Distinct per (thread, index), and long enough that 60k strings cross a
 * 1 MB chunk several times. */
static int mt_key(char *buf, size_t cap, int tid, int i) {
    return snprintf(buf, cap, "t%03d-str%07d-padpadpadpadpad", tid, i);
}

/* The reservation helper, without threads. An insert reserves its range
 * OUTSIDE the pool lock (that is what makes the copy scale), so an insert
 * that then loses the dedup race inside the lock -- the string was interned
 * while it waited -- holds a range it will never publish. Leaving it
 * abandoned would grow the arena once per lost race, so
 * `_arena_unreserve` hands it back, but only when it is still the chunk's
 * tail: a range with another reservation above it must be left alone, or
 * the CAS would cancel somebody else's bytes. All four cases are checked
 * here. */
static int unreserve_phase(void) {
    int fails = 0;
    HybridPool *hp = hybrid_create(3, 512, 512);
    if (!hp) { printf("  FAIL: unreserve phase: hybrid_create\n"); return 1; }
    Pool  *p = hp->long_pool;
    Arena *a = &p->t1;
    uint8_t c1 = 0, c2 = 0, c3 = 0, c4 = 0;
    uint32_t o1 = 0, o2 = 0, o3 = 0, o4 = 0;
    /* Same length, so all four reservations need the same span. */
    uint32_t need = _arena_need(5 + (uint32_t)sizeof(IpPrefix));

    if (!_arena_reserve(a, "alpha", 5, &c1, &o1) ||
        !_arena_reserve(a, "bravo", 5, &c2, &o2)) {
        printf("  FAIL: unreserve phase: reserve\n");
        hybrid_destroy(hp);
        return 1;
    }
    if (c1 != c2 || o2 != o1 + need) {
        printf("  FAIL: unreserve phase: reservations not contiguous\n");
        fails++;
    }

    /* 1. The tail is reclaimed. */
    _arena_unreserve(a, c2, o2, need);
    if (atomic_load_explicit(&a->chunks[c2]->bump, memory_order_relaxed) != o2) {
        printf("  FAIL: unreserve did not reclaim the tail\n");
        fails++;
    }

    /* 2. The reclaimed range is handed out again, byte for byte. */
    if (!_arena_reserve(a, "sun", 3, &c3, &o3) || c3 != c2 || o3 != o2) {
        printf("  FAIL: reclaimed range not reused\n");
        fails++;
    } else if (memcmp(a->chunk_data[c3] + o3 + sizeof(IpPrefix), "sun", 3) != 0) {
        printf("  FAIL: reused range does not hold the new string\n");
        fails++;
    }

    /* 3. A range with another reservation above it is NOT reclaimed. */
    if (!_arena_reserve(a, "delta", 5, &c4, &o4)) {
        printf("  FAIL: unreserve phase: fourth reserve\n");
        fails++;
    }
    uint32_t bump = atomic_load_explicit(&a->chunks[c4]->bump, memory_order_relaxed);
    _arena_unreserve(a, c3, o3, need);
    if (atomic_load_explicit(&a->chunks[c4]->bump, memory_order_relaxed) != bump) {
        printf("  FAIL: unreserve cancelled a range that was not the tail\n");
        fails++;
    }

    /* 4. Unreserving the same tail twice is a no-op the second time. */
    _arena_unreserve(a, c4, o4, need);
    _arena_unreserve(a, c4, o4, need);
    if (atomic_load_explicit(&a->chunks[c4]->bump, memory_order_relaxed) != o4) {
        printf("  FAIL: double unreserve moved the bump past the range\n");
        fails++;
    }

    hybrid_destroy(hp);
    printf("  unreserve: %s\n", fails ? "FAILED" : "PASSED");
    return fails;
}

static void *mt_worker(void *arg) {
    MtWorker *w = (MtWorker *)arg;
    for (int i = 0; i < w->n; i++) {
        char buf[MT_MAXLEN];
        int len = mt_key(buf, sizeof buf, w->tid, i);
        w->out[i] = hybrid_intern(w->hp, buf, (uint32_t)len);
    }
    return NULL;
}

int main(int argc, char **argv) {
    int nthreads = argc > 1 ? atoi(argv[1]) : 8;
    int nstr     = argc > 2 ? atoi(argv[2]) : 60000;
    int rounds   = argc > 3 ? atoi(argv[3]) : 2;
    int failed   = 0;

    printf("test_mt_chunk: %d threads x %d strings x %d rounds\n",
           nthreads, nstr, rounds);
    if (nthreads < 2) { printf("FAIL: needs at least 2 threads\n"); return 1; }

    failed += unreserve_phase();

    for (int round = 0; round < rounds; round++) {
        /* A SMALL size hint on purpose: the first chunk is then small, so
         * the boundary is crossed in the first few thousand inserts. */
        HybridPool *hp = hybrid_create(1, (uint32_t)nthreads * 64u,
                                          (uint32_t)nthreads * 64u);
        if (!hp) { printf("FAIL: hybrid_create\n"); return 1; }

        MtWorker  *w  = calloc((size_t)nthreads, sizeof *w);
        pthread_t *th = calloc((size_t)nthreads, sizeof *th);
        for (int t = 0; t < nthreads; t++) {
            w[t].hp  = hp;
            w[t].tid = t;
            w[t].n   = nstr;
            w[t].out = calloc((size_t)nstr, sizeof *w[t].out);
            if (!w[t].out) { printf("FAIL: calloc\n"); return 1; }
        }
        for (int t = 0; t < nthreads; t++) pthread_create(&th[t], NULL, mt_worker, &w[t]);
        for (int t = 0; t < nthreads; t++) pthread_join(th[t], NULL);

        long nulls = 0, wrong = 0, first_bad = -1;
        for (int t = 0; t < nthreads; t++) {
            for (int i = 0; i < nstr; i++) {
                char buf[MT_MAXLEN];
                int len = mt_key(buf, sizeof buf, t, i);
                uint32_t got_len = 0;
                const char *got = hybrid_str(hp, w[t].out[i], &got_len);
                if (!got) { nulls++; if (first_bad < 0) first_bad = t * nstr + i; continue; }
                if ((int)got_len != len || memcmp(got, buf, (size_t)len) != 0) {
                    wrong++;
                    if (first_bad < 0) first_bad = t * nstr + i;
                }
            }
        }

        HybridStats st = hybrid_stats(hp);
        printf("  round %d: %ld handles, %ld null, %ld wrong, long_entries=%u\n",
               round, (long)nthreads * nstr, nulls, wrong, st.long_entries);
        if (nulls || wrong) {
            failed++;
            printf("  FAIL: first bad handle at string #%ld\n", first_bad);
        }

        for (int t = 0; t < nthreads; t++) free(w[t].out);
        free(w);
        free(th);
        hybrid_destroy(hp);
    }

    printf(failed ? "MT CHUNK TEST FAILED (%d round(s))\n"
                  : "MT CHUNK TEST PASSED\n", failed);
    return failed ? 1 : 0;
}
