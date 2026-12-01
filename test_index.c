/* test_index.c — the index on top of the perfect hash.
 *
 * A perfect hash alone can place a key but cannot reject one: an absent key
 * still hashes into [0,n). Everything in this file is about that difference,
 * because an index that answers "here" for a key it never saw corrupts data
 * silently while every uniqueness check on the table still passes.
 *
 * Covered:
 *   - get() returns exactly the value that was built for each key;
 *   - absent keys are rejected, in both modes (hash-only and exact), over a
 *     large absent sample — not one probe;
 *   - the key that is one byte away from a present key ("k5-100" vs "k5-100X")
 *     is rejected: prefix-ish near misses are where a length-blind check fails;
 *   - set() updates an existing key and refuses an absent one (it cannot
 *     create: the ranks are fixed at build time);
 *   - values may legitimately be NULL, and find() is what tells that apart
 *     from absence;
 *   - duplicate keys are refused at build, the same contract as the hash;
 *   - the index's own size is reported, so the 4 bits/key hash is never
 *     mistaken for the cost of the index.
 */
#define PLUMSHASH_IMPLEMENTATION
#include "plumshash.h"
#define PLUMPERFECT_IMPLEMENTATION
#include "plumperfect.h"
#define PLUMINDEX_IMPLEMENTATION
#include "plumindex.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static int pass = 0, fail = 0;
static void ok(int cond, const char *what) {
    if (cond) pass++;
    else {
        fail++;
        printf("  FAIL %s\n", what);
    }
}

static void make_keys(char **k, size_t *len, size_t n, unsigned salt) {
    for (size_t i = 0; i < n; i++) {
        k[i] = malloc(24);
        len[i] = (size_t)snprintf(k[i], 24, "k%u-%zu", salt, i);
    }
}
static void free_keys(char **k, size_t n) {
    for (size_t i = 0; i < n; i++) free(k[i]);
    free(k);
}

static void test_roundtrip(size_t n, unsigned flags, const char *label) {
    char **k = malloc(n * sizeof *k);
    size_t *len = malloc(n * sizeof *len);
    void **vals = malloc(n * sizeof *vals);
    make_keys(k, len, n, 21);
    for (size_t i = 0; i < n; i++) vals[i] = (void *)(uintptr_t)(i + 1);

    plumindex ix;
    int rc = plumindex_build(&ix, (const void *const *)k, len, vals, n, flags);
    char msg[192];
    snprintf(msg, sizeof msg, "%s: n=%zu builds (rc=%d)", label, n, rc);
    ok(rc == PLUMINDEX_OK, msg);
    if (rc != PLUMINDEX_OK) {
        printf("  (skipping %s)\n\n", label);
        plumindex_free(&ix);
        free(vals); free(len); free_keys(k, n);
        return;
    }

    /* every inserted key returns its own value */
    int all = 1;
    for (size_t i = 0; i < n && all; i++)
        if (plumindex_get(&ix, k[i], len[i]) != (void *)(uintptr_t)(i + 1)) all = 0;
    snprintf(msg, sizeof msg, "%s: every key returns its own value", label);
    ok(all, msg);

    /* absent keys must be refused — the whole point of the layer */
    int rejected = 1, near_miss = 1;
    for (size_t i = 0; i < n && rejected; i += (n / 4096 ? n / 4096 : 1)) {
        char other[32];
        size_t ol = (size_t)snprintf(other, sizeof other, "absent-%zu", i);
        if (plumindex_find(&ix, other, ol, NULL)) rejected = 0;
    }
    ok(rejected, "absent keys are refused");
    {
        /* the near miss: same prefix, one extra byte. A length-blind
           verification accepts this one. */
        char nm[32];
        size_t nl = (size_t)snprintf(nm, sizeof nm, "%sX", k[0]);
        if (plumindex_find(&ix, nm, nl, NULL)) near_miss = 0;
    }
    ok(near_miss, "a one-byte-longer near miss is refused");

    /* values may be NULL; find() must still say the key is present */
    size_t r0 = 0;
    ok(plumindex_find(&ix, k[0], len[0], &r0), "find() locates a present key");
    ok(plumindex_set(&ix, k[0], len[0], NULL) == 1, "set() updates an existing key");
    ok(plumindex_get(&ix, k[0], len[0]) == NULL &&
           plumindex_find(&ix, k[0], len[0], NULL) == 1,
       "a NULL value is still a present key");
    ok(plumindex_set(&ix, "no-such-key", 11, (void *)1) == 0,
       "set() cannot create a key");
    ok(plumindex_at(&ix, r0) == NULL, "at(rank) agrees with the rank's value");

    double t0 = 0;
    struct timespec ts0, ts1;
    volatile size_t sink = 0;
    double best = 1e18;
    for (int rep = 0; rep < 5; rep++) {
        clock_gettime(CLOCK_MONOTONIC, &ts0);
        for (size_t i = 0; i < n; i++) sink += (size_t)plumindex_get(&ix, k[i], len[i]);
        clock_gettime(CLOCK_MONOTONIC, &ts1);
        t0 = (double)(ts1.tv_sec - ts0.tv_sec) * 1e9 +
             (double)(ts1.tv_nsec - ts0.tv_nsec);
        if (t0 / (double)n < best) best = t0 / (double)n;
    }
    (void)sink;
    printf("  %s: n=%zu | hash %.2f bits/key | index %.1f bytes/key | get %.1f ns\n",
           label, n, plumperfect_bits_per_key(&ix.pf),
           (double)plumindex_bytes(&ix) / (double)n, best);
    plumindex_free(&ix);
    free(vals); free(len); free_keys(k, n);
}

static void test_duplicates(void) {
    printf("── duplicates ──\n");
    const size_t n = 400;
    char **k = malloc(n * sizeof *k);
    size_t *len = malloc(n * sizeof *len);
    make_keys(k, len, n, 23);
    free(k[300]);
    k[300] = strdup(k[7]);
    len[300] = len[7];
    plumindex ix;
    int rc = plumindex_build(&ix, (const void *const *)k, len, NULL, n, 0);
    ok(rc == PLUMINDEX_ERR_DUPKEY, "a duplicated key returns ERR_DUPKEY");
    ok(plumindex_get(&ix, "anything", 8) == NULL, "a failed index answers nothing");
    plumindex_free(&ix);
    free(len); free_keys(k, n);
    printf("\n");
}

static void test_deterministic(size_t n) {
    printf("── determinism ──\n");
    char **k = malloc(n * sizeof *k);
    size_t *len = malloc(n * sizeof *len);
    make_keys(k, len, n, 31);
    plumindex a, b;
    int r1 = plumindex_build(&a, (const void *const *)k, len, NULL, n, PLUMINDEX_STORE_KEYS);
    int r2 = plumindex_build(&b, (const void *const *)k, len, NULL, n, PLUMINDEX_STORE_KEYS);
    ok(r1 == PLUMINDEX_OK && r2 == PLUMINDEX_OK, "both builds succeed");
    int same = 1;
    for (size_t i = 0; i < n && same; i++) {
        size_t ra = 0, rb = 0;
        if (!plumindex_find(&a, k[i], len[i], &ra)) same = 0;
        if (!plumindex_find(&b, k[i], len[i], &rb)) same = 0;
        if (ra != rb) same = 0;
    }
    ok(same, "the same keys give the same ranks");
    ok(plumindex_bytes(&a) == plumindex_bytes(&b), "same size");
    plumindex_free(&a);
    plumindex_free(&b);
    free(len); free_keys(k, n);
    printf("\n");
}

int main(int argc, char **argv) {
    size_t n = (argc > 1) ? (size_t)strtoull(argv[1], 0, 10) : 1000000;
    printf("plumindex: n=%zu, W=%d cells=%d\n\n", n, PLUMPERFECT_W, PLUMPERFECT_CELLS);
    printf("── hash-only verification ──\n");
    test_roundtrip(n, 0, "hash");
    printf("── exact verification (key pointers kept) ──\n");
    test_roundtrip(n, PLUMINDEX_STORE_KEYS, "exact");
    test_deterministic(n / 4);
    test_duplicates();

    printf("═══════════════════════════════\n");
    printf("RESULTS: %d passed, %d failed\n", pass, fail);
    return fail ? 1 : 0;
}
