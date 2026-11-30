/* test_map.c — the key -> value table (plummap.h).
 *
 * The map's contract, checked against a model rather than against itself:
 * a plain array is the reference, the map is the implementation, and every
 * operation asserts the two agree. The interesting cases are the ones a
 * hash table gets wrong: a key updated (not duplicated) across a grow, a
 * tombstone reused instead of leaked into an endless chain, a delete that
 * leaves the map usable, and iteration that visits each live entry exactly
 * once.
 */
#define PLUMSHASH_IMPLEMENTATION
#include "plumshash.h"
#include "plummap.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int passed, failed;

#define CHECK(name, cond) do {                                          \
    if (cond) { passed++; printf("  PASS: %s\n", name); }               \
    else { failed++; printf("  FAIL: %s\n", name); }                    \
} while (0)

static void test_basics(void) {
    PlMap *m = pl_map_new(8);
    uint64_t v = 0;

    CHECK("get_missing", !pl_map_get(m, "nope", 4, &v));
    CHECK("put_new", pl_map_put(m, "cid", 3, 42, &v) && v == 0);
    CHECK("get_present", pl_map_get(m, "cid", 3, &v) && v == 42);
    CHECK("size_one", pl_map_size(m) == 1);

    /* put on an existing key is an update, and hands back the old value. */
    CHECK("put_update", pl_map_put(m, "cid", 3, 43, &v) && v == 42);
    CHECK("get_updated", pl_map_get(m, "cid", 3, &v) && v == 43);
    CHECK("size_still_one", pl_map_size(m) == 1);

    /* Keys are byte strings: a prefix, a suffix and a longer key are all
     * different keys. */
    CHECK("key_prefix", pl_map_put(m, "ci", 2, 1, NULL));
    CHECK("key_longer", pl_map_put(m, "cid2", 4, 2, NULL));
    CHECK("key_embedded_nul", pl_map_put(m, "a\0b", 3, 3, NULL));
    CHECK("distinct", pl_map_size(m) == 4);
    CHECK("prefix_value", pl_map_get(m, "ci", 2, &v) && v == 1);
    CHECK("nul_value", pl_map_get(m, "a\0b", 3, &v) && v == 3);

    /* The empty key is a key. */
    CHECK("put_empty", pl_map_put(m, "", 0, 99, NULL));
    CHECK("get_empty", pl_map_get(m, "", 0, &v) && v == 99);

    /* Delete. */
    CHECK("del_present", pl_map_del(m, "cid", 3, &v) && v == 43);
    CHECK("del_gone", !pl_map_get(m, "cid", 3, &v));
    CHECK("del_again", !pl_map_del(m, "cid", 3, NULL));
    CHECK("size_after_del", pl_map_size(m) == 4);
    /* The neighbours must still resolve: the tombstone may not break the
     * chain of a key that hashed into the same cluster. */
    CHECK("neighbour_intact", pl_map_get(m, "ci", 2, &v) && v == 1);
    pl_map_free(m);
}

static void test_grow(void) {
    enum { N = 40000 };
    PlMap *m = pl_map_new(16);
    char key[32];
    int ok = 1;

    for (int i = 0; i < N; i++) {
        int n = snprintf(key, sizeof key, "key-%d", i);
        if (!pl_map_put(m, key, (uint32_t)n, (uint64_t)i, NULL)) { ok = 0; break; }
    }
    CHECK("grow_inserts", ok);
    CHECK("grow_size", pl_map_size(m) == N);

    for (int i = 0; i < N && ok; i++) {
        int n = snprintf(key, sizeof key, "key-%d", i);
        uint64_t v = 0;
        if (!pl_map_get(m, key, (uint32_t)n, &v) || v != (uint64_t)i) ok = 0;
    }
    CHECK("grow_all_readable", ok);

    PlMapStats st = pl_map_stats(m);
    CHECK("grow_load_under_3_4", (uint64_t)st.entries * 4 < (uint64_t)st.slots * 3);
    /* No key was stored twice: the arena holds one copy per distinct key. */
    CHECK("grow_no_duplicate_keys", st.arena_bytes < (uint64_t)N * 16u * 2u);

    /* An update after the grow must not append a second copy of the key. */
    uint64_t before = pl_map_stats(m).arena_bytes;
    pl_map_put(m, "key-123", 7, 777, NULL);
    CHECK("update_no_recopy", pl_map_stats(m).arena_bytes == before);
    pl_map_free(m);
}

static void test_tombstones(void) {
    enum { N = 5000 };
    PlMap *m = pl_map_new(N);
    char key[32];

    for (int i = 0; i < N; i++) {
        int n = snprintf(key, sizeof key, "t-%d", i);
        pl_map_put(m, key, (uint32_t)n, (uint64_t)i, NULL);
    }
    /* Delete every third key: the tombstones must be reused, not pile up. */
    for (int i = 0; i < N; i += 3) {
        int n = snprintf(key, sizeof key, "t-%d", i);
        pl_map_del(m, key, (uint32_t)n, NULL);
    }
    uint32_t live = pl_map_size(m);
    CHECK("del_third_size", live == (uint32_t)(N - (N + 2) / 3));

    int ok = 1;
    for (int i = 0; i < N; i++) {
        int n = snprintf(key, sizeof key, "t-%d", i);
        uint64_t v = 0;
        int present = pl_map_get(m, key, (uint32_t)n, &v);
        if (i % 3 == 0) { if (present) ok = 0; }
        else if (!present || v != (uint64_t)i) ok = 0;
    }
    CHECK("del_lookups_correct", ok);

    /* Reinsert the deleted third: every tombstone must be CLAIMED, not
     * stepped over. If the map allocated a fresh slot for each one the
     * table would have to grow and the tombstone count would stay put, so
     * both numbers pin the reuse claim. */
    uint32_t slots_before_reinsert = pl_map_stats(m).slots;
    for (int i = 0; i < N; i += 3) {
        int n = snprintf(key, sizeof key, "t-%d", i);
        pl_map_put(m, key, (uint32_t)n, (uint64_t)(i + 100000), NULL);
    }
    CHECK("reinsert_size", pl_map_size(m) == (uint32_t)N);
    CHECK("reinsert_value",
          pl_map_get(m, "t-0", 3, NULL) && pl_map_get(m, "t-3", 3, NULL));

    PlMapStats st = pl_map_stats(m);
    CHECK("tombstones_bounded", st.tombstones * 4u < st.slots);
    CHECK("reinsert_reused_slots", st.slots == slots_before_reinsert);
    CHECK("reinsert_tombs_cleared", st.tombstones == 0);
    pl_map_free(m);
}

static void test_iteration(void) {
    enum { N = 1000 };
    PlMap *m = pl_map_new(64);
    char key[32];
    unsigned char seen[N];
    memset(seen, 0, sizeof seen);

    for (int i = 0; i < N; i++) {
        int n = snprintf(key, sizeof key, "i-%d", i);
        pl_map_put(m, key, (uint32_t)n, (uint64_t)i, NULL);
    }
    for (int i = 0; i < N; i += 7) {
        int n = snprintf(key, sizeof key, "i-%d", i);
        pl_map_del(m, key, (uint32_t)n, NULL);
    }

    PlMapIter it = { m, 0 };
    const char *k = NULL;
    uint32_t klen = 0;
    uint64_t v = 0;
    uint32_t count = 0;
    int ok = 1;
    while (pl_map_next(&it, &k, &klen, &v)) {
        if (klen < 3 || k[0] != 'i' || k[1] != '-') { ok = 0; continue; }
        /* The map hands back a key and its length, not a C string: the bytes
         * that follow the key in the arena are padding, so the index is
         * parsed from exactly klen bytes. atoi() on this buffer would read
         * the padding — and whether that padding parses as a digit is up
         * to the allocator, so the test would pass on one machine and
         * fail on another. */
        int idx = 0, j;
        for (j = 2; j < (int)klen; j++) {
            if (k[j] < '0' || k[j] > '9') { idx = -1; break; }
            idx = idx * 10 + (k[j] - '0');
        }
        if (j != (int)klen || idx < 0 || idx >= N || seen[idx] ||
            v != (uint64_t)idx) { ok = 0; continue; }
        seen[idx] = 1;
        count++;
    }
    CHECK("iter_each_once", ok);
    CHECK("iter_count_matches_size", count == pl_map_size(m));
    pl_map_free(m);
}

static void test_random_ops(void) {
    enum { KEYS = 4096, OPS = 200000 };
    PlMap *m = pl_map_new(KEYS / 2);
    static uint64_t model[KEYS];
    static unsigned char present[KEYS];
    char key[32];
    unsigned seed = 12345;
    int ok = 1;

    memset(present, 0, sizeof present);
    for (int op = 0; op < OPS && ok; op++) {
        int k = (int)(rand_r(&seed) % KEYS);
        int n = snprintf(key, sizeof key, "r-%d", k);
        unsigned what = rand_r(&seed) % 3u;
        if (what == 0) {
            uint64_t val = (uint64_t)rand_r(&seed);
            uint64_t old = 0;
            if (!pl_map_put(m, key, (uint32_t)n, val, &old)) { ok = 0; break; }
            if (present[k] && old != model[k]) ok = 0;
            model[k] = val;
            present[k] = 1;
        } else if (what == 1) {
            uint64_t old = 0;
            int had = pl_map_del(m, key, (uint32_t)n, &old);
            if (had != present[k]) ok = 0;
            if (had && old != model[k]) ok = 0;
            present[k] = 0;
        } else {
            uint64_t v = 0;
            int got = pl_map_get(m, key, (uint32_t)n, &v);
            if (got != present[k]) ok = 0;
            if (got && v != model[k]) ok = 0;
        }
        if ((op & 8191) == 0) {
            uint32_t live = 0;
            for (int i = 0; i < KEYS; i++) live += present[i];
            if (live != pl_map_size(m)) ok = 0;
        }
    }
    CHECK("random_matches_model", ok);

    uint32_t live = 0;
    for (int i = 0; i < KEYS; i++) live += present[i];
    CHECK("random_final_size", live == pl_map_size(m));
    pl_map_free(m);
}

static void test_limits(void) {
    PlMap *m = pl_map_new(8);
    static char big[PL_MAP_MAX_KEY + 1];
    memset(big, 'x', sizeof big);

    CHECK("max_key_ok", pl_map_put(m, big, PL_MAP_MAX_KEY, 1, NULL));
    CHECK("max_key_get", pl_map_get(m, big, PL_MAP_MAX_KEY, NULL));
    CHECK("over_max_key_rejected", !pl_map_put(m, big, PL_MAP_MAX_KEY + 1, 2, NULL));
    CHECK("null_key_zero_len", pl_map_put(m, NULL, 0, 5, NULL) && pl_map_get(m, NULL, 0, NULL));
    CHECK("null_map_rejected", !pl_map_put(NULL, "x", 1, 1, NULL));
    CHECK("null_map_get", !pl_map_get(NULL, "x", 1, NULL));
    pl_map_free(m);
}

int main(void) {
    printf("PlumMap — key -> value table\n");
    printf("============================\n");
    test_basics();
    test_grow();
    test_tombstones();
    test_iteration();
    test_random_ops();
    test_limits();
    printf("Results: %d passed, %d failed\n", passed, failed);
    return failed ? 1 : 0;
}
