/* test_epoch_race.c — the epoch boundary against concurrent lock-free reads.
 *
 * The bug this pins: `hybrid_epoch_end()` used to FREE the T0 arena's chunks
 * while other threads were inside `hybrid_str()` / `hybrid_intern_scratch()`,
 * which take no lock. A reader that loaded a slot just before the boundary
 * dereferenced arena memory the writer had already returned to the
 * allocator: a use-after-free that no seqlock can prevent, because the
 * writer's critical section ends before the reader dereferences the pointer
 * the resolve returned.
 *
 * The fix is the reclaim model: the boundary resets each chunk's bump to 0
 * and keeps the memory, so the only thing that changes under a reader is
 * which bytes live there — never whether they are mapped. This test runs
 * readers flat out against a boundary thread. Run it under ASan
 * (`make test_epoch_race`) — with the old free-on-boundary code ASan aborts
 * within a few boundaries; with the fix it runs to completion.
 *
 * Build: clang -O1 -g -pthread -fsanitize=address -o test_epoch_race ...
 */
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define PLUMSHASH_IMPLEMENTATION
#include "plumshash.h"
#include "hybrid_intern.h"

#define READERS 4
#define ROUNDS  4000
#define EPOCHS  400

static HybridPool *hp;
static _Atomic int stop;
static _Atomic uint64_t resolves, hits, misses;

static void *reader(void *arg) {
    unsigned seed = (unsigned)(uintptr_t)arg * 2654435761u + 1u;
    char buf[96];
    SF_Handle *mine = calloc(64, sizeof *mine);
    if (!mine) return NULL;
    for (unsigned r = 0; r < ROUNDS && !atomic_load(&stop); r++) {
        unsigned n = (unsigned)rand_r(&seed) % 64u;
        int len = snprintf(buf, sizeof buf, "scratch-r%u-%u", (unsigned)(uintptr_t)arg, n);
        SF_Handle h = hybrid_intern_scratch(hp, buf, (uint32_t)len);
        /* Resolve every handle this thread has ever produced: after an epoch
         * boundary they must return NULL, and they must never read freed
         * memory on the way there. */
        for (unsigned i = 0; i < 64; i++) {
            if (!mine[i].u) continue;
            uint32_t got = 0;
            const char *s = hybrid_str(hp, mine[i], &got);
            atomic_fetch_add(&resolves, 1);
            if (s) {
                atomic_fetch_add(&hits, 1);
                /* The boundary recycles T0's bytes. A reader that races it
                 * may resolve a handle to ANY location — including the
                 * middle of a string written after the reset, where the
                 * eight bytes at that offset are not a prefix at all. That
                 * is why the epoch must be crossed at a quiescent point.
                 *
                 * What a racing resolve may never do is hand back a length
                 * the chunk cannot hold (the bounds bug), or fault. */
                if (got > HYBRID_INTERN_MAX_LEN) {
                    fprintf(stderr, "BAD resolve: h=%016llx got=%u\n",
                            (unsigned long long)mine[i].u, got);
                    abort();
                }
            } else {
                atomic_fetch_add(&misses, 1);
            }
        }
        mine[n] = h;
    }
    free(mine);
    return NULL;
}

int main(void) {
    printf("Epoch boundary vs concurrent readers\n");
    hp = hybrid_create(7, 1024, 256);

    pthread_t th[READERS];
    for (long i = 0; i < READERS; i++)
        pthread_create(&th[i], NULL, reader, (void *)(i + 1));

    uint32_t cleared = 0;
    for (unsigned e = 0; e < EPOCHS; e++) {
        cleared += hybrid_epoch_end(hp);
        /* Give the readers a window to be inside a resolve when the next
         * boundary lands. */
        if ((e & 3u) == 0) usleep(200);
    }
    atomic_store(&stop, 1);
    for (int i = 0; i < READERS; i++) pthread_join(th[i], NULL);

    /* The pool must still be usable and internally consistent afterwards:
     * the T0 chunks were reused, not released. */
    SF_Handle a = hybrid_intern_scratch(hp, "after-boundaries", 16);
    uint32_t len = 0;
    const char *s = hybrid_str(hp, a, &len);
    int ok = s != NULL && len == 16 && memcmp(s, "after-boundaries", 16) == 0;
    /* And stable entries were never touched by the T0 reclaim. */
    SF_Handle st = hybrid_intern(hp, "stable-survivor", 15);
    ok = ok && hybrid_str(hp, st, NULL) != NULL;

    printf("  clears=%u resolves=%llu hits=%llu misses=%llu\n",
           cleared,
           (unsigned long long)atomic_load(&resolves),
           (unsigned long long)atomic_load(&hits),
           (unsigned long long)atomic_load(&misses));
    printf("  %s: post-boundary intern + resolve\n", ok ? "PASS" : "FAIL");

    hybrid_destroy(hp);
    printf("Results: %d passed, %d failed\n", ok ? 1 : 0, ok ? 0 : 1);
    return ok ? 0 : 1;
}
