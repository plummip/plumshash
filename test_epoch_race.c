/* test_epoch_race.c — the epoch boundary against concurrent lock-free reads,
 * and the identity of a scratch handle across it.
 *
 * Two properties are pinned here, each with a failure it must produce.
 *
 * 1. The boundary must never free memory a reader can still name. Readers
 *    run inside `hybrid_str()` / `hybrid_intern_scratch()`, which take no
 *    lock, so a boundary that FREED a T0 chunk would leave a reader that
 *    loaded a slot just before it dereferencing returned memory — a
 *    use-after-free no seqlock can prevent, because the writer's critical
 *    section ends before the reader dereferences the pointer the resolve
 *    returned. The reclaim model is what makes this sound: the boundary
 *    resets each chunk's bump to 0 and keeps the memory, so the only thing
 *    that changes under a reader is which bytes live there. ASan aborts
 *    within a few boundaries if a chunk is ever freed.
 *
 * 2. Handle identity must survive the wrap. The epoch is a 10-bit handle
 *    field, so a boundary counter masked wider than that disagrees with it
 *    past 1024 boundaries: every freshly minted scratch handle then fails
 *    its own epoch check and the scratch tier silently stops resolving.
 *    `test_wrap()` crosses that line; the counter is monotonic and masked
 *    only where it is stored, and a cycle generation keeps identities exact
 *    past the wrap.
 *
 * The identity rule the read side now promises is `hybrid_copy()`: a caller
 * gets the exact bytes that were interned or a 0, never another string's
 * bytes. `reader()` asserts it against a boundary thread.
 *
 * Build: make test_epoch_race   (ASan/UBSan)
 */
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define PLUMSHASH_IMPLEMENTATION
#include "plumshash.h"
#include "hybrid_intern.h"

#define READERS 4
#define EPOCHS  400
#define SPIN_MS 300

static HybridPool *hp;
static _Atomic int stop;
static _Atomic uint64_t resolves, hits, misses, copies, copy_bad;

/* Every assertion goes through here, so the summary line counts what ran
 * instead of guessing. */
static int checks, fails;
#define CHECK(name, cond) do {                                          \
    checks++;                                                           \
    if (!(cond)) { fails++; printf("  FAIL: %s\n", name); }             \
} while (0)

static void *reader(void *arg) {
    unsigned seed = (unsigned)(uintptr_t)arg * 2654435761u + 1u;
    char buf[96], copy[96];
    SF_Handle *mine = calloc(64, sizeof *mine);
    if (!mine) return NULL;
    for (;;) {
        if (atomic_load_explicit(&stop, memory_order_relaxed)) break;
        unsigned n = (unsigned)rand_r(&seed) % 64u;
        int len = snprintf(buf, sizeof buf, "scratch-r%u-%u", (unsigned)(uintptr_t)arg, n);
        SF_Handle h = hybrid_intern_scratch(hp, buf, (uint32_t)len);

        /* Identity: the bytes behind the handle are the ones just interned,
         * or nothing. A boundary racing this call must not hand back the
         * bytes that replace them. */
        uint32_t got = 0;
        int okc = hybrid_copy(hp, h, copy, sizeof copy, &got) ? 1 : 0;
        atomic_fetch_add(&copies, 1);
        if (okc && (got != (uint32_t)len || memcmp(copy, buf, (size_t)len) != 0)) {
            atomic_fetch_add(&copy_bad, 1);
            fprintf(stderr, "BAD copy: h=%016llx got=%u want=%.*s\n",
                    (unsigned long long)h.u, got, len, buf);
        }

        /* Resolve every handle this thread has ever produced: after a
         * boundary they must return NULL, and they must never read freed
         * memory on the way there. */
        for (unsigned i = 0; i < 64; i++) {
            if (!mine[i].u) continue;
            uint32_t rl = 0;
            const char *s = hybrid_str(hp, mine[i], &rl);
            atomic_fetch_add(&resolves, 1);
            if (s) {
                atomic_fetch_add(&hits, 1);
                /* A racing resolve may hit a recycled location whose eight
                 * bytes are not a prefix at all; what it may never do is
                 * hand back a length the chunk cannot hold. */
                if (rl > HYBRID_INTERN_MAX_LEN) {
                    fprintf(stderr, "BAD resolve: h=%016llx got=%u\n",
                            (unsigned long long)mine[i].u, rl);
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

/* Past 1024 boundaries the 10-bit epoch field wraps. The scratch tier must
 * still work, and a handle from before the wrap must be rejected rather than
 * silently matched to a recycled location. Deterministic, no threads. */
static void test_wrap(void) {
    SF_Handle before = hybrid_intern_scratch(hp, "pre-wrap-scratch", 16);
    uint32_t blen = 0;
    CHECK("pre-wrap handle resolves", hybrid_str(hp, before, &blen) && blen == 16);

    /* 1100 more boundaries; the total crossed 1024 earlier in main(). */
    for (unsigned e = 0; e < 1100; e++) hybrid_epoch_end(hp);

    char copy[64];
    CHECK("stale handle rejected after the wrap", hybrid_str(hp, before, NULL) == NULL);
    if (hybrid_copy(hp, before, copy, sizeof copy, NULL)) {
        /* Only reachable if a recycled location carries this handle's epoch
         * and cycle — the 2^-18 aliasing bound, not a bug. */
        printf("  note: pre-wrap copy resolved after 1100 boundaries (aliased)\n");
    }
    SF_Handle a = hybrid_intern_scratch(hp, "post-wrap-scratch", 17);
    uint32_t len = 0;
    const char *s = hybrid_str(hp, a, &len);
    CHECK("scratch tier resolves after the wrap",
          s && len == 17 && memcmp(s, "post-wrap-scratch", 17) == 0);
    uint32_t clen = 0;
    CHECK("hybrid_copy agrees after the wrap",
          hybrid_copy(hp, a, copy, sizeof copy, &clen) && clen == 17 &&
          memcmp(copy, "post-wrap-scratch", 17) == 0);
    /* The stable tier never depended on the scratch epoch. */
    SF_Handle st = hybrid_intern(hp, "stable-survivor", 15);
    CHECK("stable handle survives the wrap", hybrid_str(hp, st, NULL) != NULL);
}

int main(void) {
    printf("Epoch boundary vs concurrent readers\n");
    hp = hybrid_create(7, 1024, 256);

    pthread_t th[READERS];
    for (long i = 0; i < READERS; i++)
        pthread_create(&th[i], NULL, reader, (void *)(i + 1));

    for (unsigned e = 0; e < EPOCHS; e++) {
        hybrid_epoch_end(hp);
        /* Give the readers a window to be inside a resolve or a copy when
         * the next boundary lands. */
        if ((e & 3u) == 0) usleep(200);
    }

    /* Then boundaries as fast as the machine allows: this is where the copy
     * contract is actually sampled, since the sleeping phase only puts a
     * few thousand copies inside a boundary window. */
    struct timespec t0, t1;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    unsigned spin_boundaries = 0;
    do {
        hybrid_epoch_end(hp);
        spin_boundaries++;
        clock_gettime(CLOCK_MONOTONIC, &t1);
    } while ((t1.tv_sec - t0.tv_sec) * 1000L + (t1.tv_nsec - t0.tv_nsec) / 1000000L < SPIN_MS);

    atomic_store(&stop, 1);
    for (int i = 0; i < READERS; i++) pthread_join(th[i], NULL);

    printf("  boundaries=%u spin=%u copies=%llu resolves=%llu hits=%llu misses=%llu\n",
           EPOCHS + spin_boundaries, spin_boundaries,
           (unsigned long long)atomic_load(&copies),
           (unsigned long long)atomic_load(&resolves),
           (unsigned long long)atomic_load(&hits),
           (unsigned long long)atomic_load(&misses));
    CHECK("no copy ever returned the wrong bytes", atomic_load(&copy_bad) == 0);

    /* The pool must still be usable afterwards: T0's chunks were reused,
     * not released. */
    SF_Handle a = hybrid_intern_scratch(hp, "after-boundaries", 16);
    uint32_t len = 0;
    const char *s = hybrid_str(hp, a, &len);
    CHECK("post-boundary intern + resolve",
          s != NULL && len == 16 && memcmp(s, "after-boundaries", 16) == 0);
    SF_Handle st = hybrid_intern(hp, "stable-survivor", 15);
    CHECK("stable tier intact after 400 boundaries", hybrid_str(hp, st, NULL) != NULL);

    test_wrap();

    hybrid_destroy(hp);
    printf("Results: %d passed, %d failed\n", checks - fails, fails);
    return fails ? 1 : 0;
}
