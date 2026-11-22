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
