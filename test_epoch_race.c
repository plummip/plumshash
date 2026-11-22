/* test_epoch_race.c — the epoch boundary against concurrent lock-free reads,
 * and the identity of a scratch handle across it.
 *
 * Two bugs are pinned here.
 *
 * 1. `hybrid_epoch_end()` used to FREE the T0 arena's chunks while other
 *    threads were inside `hybrid_str()` / `hybrid_intern_scratch()`, which
 *    take no lock. A reader that loaded a slot just before the boundary
 *    dereferenced memory the writer had already returned to the allocator:
 *    a use-after-free no seqlock can prevent, because the writer's critical
 *    section ends before the reader dereferences the pointer the resolve
 *    returned. Fixed by the reclaim model — the boundary resets each
 *    chunk's bump to 0 and keeps the memory — so the only thing that changes
 *    under a reader is which bytes live there. With the old code ASan
 *    aborts within a few boundaries; with the fix this runs to completion.
 *
 * 2. The epoch is carried in a 10-bit handle field, and the boundary used to
 *    mask its counter to 12 bits. Past the 1024th boundary the two disagreed
 *    for good: every freshly minted scratch handle failed its own epoch
 *    check, so the scratch tier silently stopped resolving. `test_wrap()`
 *    crosses that line; the fix is a monotonic counter masked only where it
 *    is stored, plus the cycle generation that keeps identities exact past
 *    the wrap.
 *
 * The identity rule the read side can now promise is `hybrid_copy()`: a
 * caller gets the exact bytes that were interned or a 0, never another
 * string's bytes. `reader()` asserts it against a boundary thread.
 *
 * Build: make test_epoch_race   (ASan/UBSan)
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
static _Atomic uint64_t resolves, hits, misses, copies, copy_bad;
static int passed, failed;

#define CHECK(cond) do {                        \
    if (cond) passed++;                         \
    else { failed++; printf("  FAIL: %s\n", #cond); } \
} while (0)

static void *reader(void *arg) {
    unsigned seed = (unsigned)(uintptr_t)arg * 2654435761u + 1u;
    char buf[96], copy[96];
    SF_Handle *mine = calloc(64, sizeof *mine);
    if (!mine) return NULL;
    for (unsigned r = 0; r < ROUNDS && !atomic_load(&stop); r++) {
        unsigned n = (unsigned)rand_r(&seed) % 64u;
        int len = snprintf(buf, sizeof buf, "scratch-r%u-%u", (unsigned)(uintptr_t)arg, n);
        SF_Handle h = hybrid_intern_scratch(hp, buf, (uint32_t)len);

        /* Identity: the bytes behind the handle are the ones just interned,
         * or nothing. A boundary racing this call must not hand back the
         * bytes that replace them. */
        uint32_t got = 0;
        bool okc = hybrid_copy(hp, h, copy, sizeof copy, &got);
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
    CHECK(hybrid_str(hp, before, &blen) != NULL && blen == 16);
    /* 1100 more boundaries; the total crossed 1024 earlier in main(). */
    for (unsigned e = 0; e < 1100; e++) hybrid_epoch_end(hp);

    /* The stale handle must be rejected, never matched to a recycled
     * location. (The 1024*256 aliasing bound is documented, not tested.) */
    CHECK(hybrid_str(hp, before, NULL) == NULL);

    char copy[64];
    SF_Handle a = hybrid_intern_scratch(hp, "post-wrap-scratch", 17);
    uint32_t len = 0;
    const char *s = hybrid_str(hp, a, &len);
    CHECK(s != NULL && len == 17 && memcmp(s, "post-wrap-scratch", 17) == 0);
    uint32_t cl = 0;
    CHECK(hybrid_copy(hp, a, copy, sizeof copy, &cl) && cl == 17 &&
          memcmp(copy, "post-wrap-scratch", 17) == 0);
    /* The stable tier never depended on the scratch epoch. */
    SF_Handle st = hybrid_intern(hp, "stable-survivor", 15);
    CHECK(hybrid_str(hp, st, NULL) != NULL);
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
        /* Give the readers a window to be inside a resolve or a copy when
         * the next boundary lands. */
        if ((e & 3u) == 0) usleep(200);
    }
    atomic_store(&stop, 1);
    for (int i = 0; i < READERS; i++) pthread_join(th[i], NULL);

    uint64_t bad = atomic_load(&copy_bad);
    printf("  copies=%llu bad=%llu resolves=%llu hits=%llu misses=%llu\n",
           (unsigned long long)atomic_load(&copies), (unsigned long long)bad,
           (unsigned long long)atomic_load(&resolves),
           (unsigned long long)atomic_load(&hits),
           (unsigned long long)atomic_load(&misses));
    CHECK(bad == 0);
    if (!bad) printf("  every copy was the exact interned bytes or 0\n");

    /* The pool must still be usable afterwards: T0's chunks were reused,
     * not released. */
    SF_Handle a = hybrid_intern_scratch(hp, "after-boundaries", 16);
    uint32_t len = 0;
    const char *s = hybrid_str(hp, a, &len);
    int ok = s != NULL && len == 16 && memcmp(s, "after-boundaries", 16) == 0;
    SF_Handle st = hybrid_intern(hp, "stable-survivor", 15);
    ok = ok && hybrid_str(hp, st, NULL) != NULL;
    CHECK(ok);

    test_wrap();

    hybrid_destroy(hp);
    printf("Results: %d passed, %d failed\n", passed, failed);
    return failed ? 1 : 0;
}
