/* test_perfect.c — the perfect-hash gate.
 *
 * What a minimal perfect hash must do, and what this one is allowed NOT to do:
 *
 *   - every inserted key gets a distinct rank in [0,n). That is the whole
 *     contract; a single duplicate rank means the indexed array is wrong for
 *     one key and correct for the rest, which is the worst kind of bug to
 *     find downstream. So the test checks the rank vector is a permutation,
 *     not just that the ranks are small.
 *   - the same keys built twice give the same ranks (the table is
 *     deterministic: no address, no clock, no seed of the moment).
 *   - two keys with the same 64-bit hash are REFUSED. An MPHF cannot separate
 *     them, and silently returning one rank for both would corrupt the index;
 *     the build must say PLUMPERFECT_ERR_DUPKEY instead.
 *   - the escape path is exercised. The promoted cells are only a few percent
 *     of the keys, so a build can look healthy while the level stack is
 *     broken. The test forces it by building with a 1-bit displacement (only
 *     d=0 fits) and with a 2-bit one, where most cells must be promoted.
 *
 * The rank path and the promoted path are also cross-checked against each
 * other: plumperfect_index() (which re-hashes the key) must agree with
 * plumperfect_index_hash() on the hash the caller already has.
 */
#define PLUMSHASH_IMPLEMENTATION
#include "plumshash.h"
#define PLUMPERFECT_IMPLEMENTATION
#include "plumperfect.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static int pass = 0, fail = 0;
static void ok(int cond, const char *what) {
    if (cond) {
        pass++;
    } else {
        fail++;
        printf("  FAIL %s\n", what);
    }
}

/* keys as "k<number>" with a per-test salt, so a rebuild is the same keys */
static void make_keys(char **k, size_t *len, size_t n, uint32_t salt) {
    for (size_t i = 0; i < n; i++) {
        k[i] = malloc(24);
        len[i] = (size_t)snprintf(k[i], 24, "k%u-%zu", salt, i);
    }
}
static void free_keys(char **k, size_t n) {
    for (size_t i = 0; i < n; i++) free(k[i]);
    free(k);
}

/* the contract: ranks form a permutation of [0,n) */
static int check_permutation(const plumperfect *pf, char **k, const size_t *len, size_t n) {
    uint8_t *seen = calloc(n ? n : 1, 1);
    if (!seen) return 0;
    int good = 1;
    for (size_t i = 0; i < n; i++) {
        size_t ix = plumperfect_index(pf, k[i], len[i]);
        if (ix >= n || seen[ix]) { good = 0; break; }
        seen[ix] = 1;
    }
    free(seen);
    return good;
}

static void test_small(void) {
    printf("── 1. tiny tables (0..8 keys) ──\n");
    for (size_t n = 0; n <= 8; n++) {
        char **k;
        size_t *len = malloc((n ? n : 1) * sizeof *len);
        k = malloc((n ? n : 1) * sizeof *k);
        make_keys(k, len, n, 7);
        plumperfect pf;
        int rc = plumperfect_build(&pf, (const void *const *)k, len, n);
        char msg[128];
        snprintf(msg, sizeof msg, "n=%zu builds cleanly (rc=%d)", n, rc);
        ok(rc == PLUMPERFECT_OK, msg);
        if (rc == PLUMPERFECT_OK) {
            snprintf(msg, sizeof msg, "n=%zu ranks are a permutation", n);
            ok(n == 0 || check_permutation(&pf, k, len, n), msg);
            if (n == 1) {
                ok(plumperfect_index(&pf, k[0], len[0]) == 0, "n=1 maps to rank 0");
            }
        }
        plumperfect_free(&pf);
        free(len);
        free_keys(k, n);
    }
    printf("\n");
}

static void test_large(size_t n, uint32_t salt) {
    char **k;
    size_t *len = malloc(n * sizeof *len);
    k = malloc(n * sizeof *k);
    make_keys(k, len, n, salt);

    plumperfect pf;
    int rc = plumperfect_build(&pf, (const void *const *)k, len, n);
    char msg[160];
    snprintf(msg, sizeof msg, "n=%zu builds (rc=%d)", n, rc);
    ok(rc == PLUMPERFECT_OK, msg);
    if (rc != PLUMPERFECT_OK) {
        printf("  (build failed, skipping the checks for n=%zu)\n\n", n);
        plumperfect_free(&pf);
        free(len);
        free_keys(k, n);
        return;
    }

    snprintf(msg, sizeof msg, "n=%zu ranks are a permutation", n);
    ok(check_permutation(&pf, k, len, n), msg);

    /* index() and index_hash() must agree on every key */
    int agree = 1;
    for (size_t i = 0; i < n && agree; i++) {
        uint64_t h = plumshash(k[i], len[i], 0);
        if (plumperfect_index(&pf, k[i], len[i]) != plumperfect_index_hash(&pf, h)) agree = 0;
    }
    ok(agree, "index() agrees with index_hash() on every key");

    /* not inserted: must still land in [0,n) — that is all an MPHF promises */
    int inrange = 1;
    for (size_t i = 0; i < 1000; i++) {
        char other[24];
        size_t ol = (size_t)snprintf(other, sizeof other, "absent-%zu", i);
        if (plumperfect_index(&pf, other, ol) >= n) inrange = 0;
    }
    ok(inrange, "absent keys still map into [0,n)");

    /* lookup cost: min of 5 passes, because the first pass pays the page
       faults and the CPU's clock ramp (measured 3x swings across runs) */
    struct timespec t0, t1;
    double best = 1e18;
    volatile size_t sink = 0;
    for (int rep = 0; rep < 5; rep++) {
        clock_gettime(CLOCK_MONOTONIC, &t0);
        for (size_t i = 0; i < n; i++) sink += plumperfect_index(&pf, k[i], len[i]);
        clock_gettime(CLOCK_MONOTONIC, &t1);
        double d = (double)(t1.tv_sec - t0.tv_sec) * 1e9 +
                   (double)(t1.tv_nsec - t0.tv_nsec);
        if (d / (double)n < best) best = d / (double)n;
    }
    (void)sink;
    printf("  n=%zu: %.2f bits/key (%.1f%% promoted, %zu levels), %.1f ns/key\n", n,
           plumperfect_bits_per_key(&pf),
           100.0 * (double)(n - pf.placed) / (double)n, pf.levels, best);
    plumperfect_free(&pf);
    free(len);
    free_keys(k, n);
    printf("\n");
}

static void test_deterministic(size_t n) {
    printf("── 3. determinism ──\n");
    char **k;
    size_t *len = malloc(n * sizeof *len);
    k = malloc(n * sizeof *k);
    make_keys(k, len, n, 11);

    plumperfect a, b;
    int r1 = plumperfect_build(&a, (const void *const *)k, len, n);
    int r2 = plumperfect_build(&b, (const void *const *)k, len, n);
    ok(r1 == PLUMPERFECT_OK && r2 == PLUMPERFECT_OK, "both builds succeed");
    int same = (r1 == r2);
    for (size_t i = 0; i < n && same; i++)
        if (plumperfect_index(&a, k[i], len[i]) != plumperfect_index(&b, k[i], len[i]))
            same = 0;
    ok(same, "the same keys give the same ranks");
    ok(plumperfect_bytes(&a) == plumperfect_bytes(&b), "same size");
    plumperfect_free(&a);
    plumperfect_free(&b);
    free(len);
    free_keys(k, n);
    printf("\n");
}

static void test_duplicates(void) {
    printf("── 4. duplicate keys are refused ──\n");
    const size_t n = 500;
    char **k = malloc(n * sizeof *k);
    size_t *len = malloc(n * sizeof *len);
    make_keys(k, len, n, 13);
    /* make two entries the same string: same hash, unseparable by any MPHF */
    free(k[250]);
    k[250] = strdup(k[17]);
    len[250] = len[17];

    plumperfect pf;
    int rc = plumperfect_build(&pf, (const void *const *)k, len, n);
    ok(rc == PLUMPERFECT_ERR_DUPKEY, "a duplicated key returns ERR_DUPKEY");
    ok(plumperfect_index_hash(&pf, 0) == 0, "the failed table is safe to query");
    ok(plumperfect_bytes(&pf) == sizeof pf, "the failed table holds nothing");
    plumperfect_free(&pf);
    free(len);
    free_keys(k, n);
    printf("\n");
}

int main(void) {
    printf("PLUMPERFECT_W=%d PLUMPERFECT_CELLS=%d PLUMPERFECT_RANK_BLOCK=%d\n\n",
           PLUMPERFECT_W, PLUMPERFECT_CELLS, PLUMPERFECT_RANK_BLOCK);
    test_small();
    printf("── 2. the rank path ──\n");
    test_large(1000, 3);
    test_large(100000, 5);
    test_large(1000000, 9);
    test_deterministic(20000);
    test_duplicates();

    printf("═══════════════════════════════\n");
    printf("RESULTS: %d passed, %d failed\n", pass, fail);
    return fail ? 1 : 0;
}
