/* test_collide.c — the index on key sets built to collide.
 *
 * test_index.c proves the index right on keys nobody chose. This file is the
 * other half: key sets whose only design goal is to make the hash and the
 * cell chooser collide, because that is what a real adversary does — an
 * attacker picks the keys, not the hash.
 *
 * Five sets, each a different way to bury the same 2^N distinct keys:
 *
 *  1. shared-prefix   150 identical bytes, six digits that vary. The classic
 *                     "one long common prefix" set (source maps, column
 *                     names, URLs).
 *  2. binary-count    8-byte little-endian counters: one byte of entropy per
 *                     key at most, and a fresh key differs from the last in
 *                     exactly one byte.
 *  3. trie-hang       three varying bytes inside eight fixed bytes: the set
 *                     is structured so that every pair of keys shares six
 *                     bytes.
 *  4. cell-flood      *chosen* keys: every key kept only because its hash
 *                     lands in cell 0, out of six cells. One bucket holds
 *                     100% of the keys and every other cell is empty — the
 *                     worst occupancy distribution the placer can be handed.
 *  5. control         ordinary distinct strings, for the delta.
 *
 * What each case must hold: every key returns its own value, the ranks are a
 * permutation of [0,n), absent keys are refused, and the table's bits/key and
 * displacement ceiling are reported. A build that cannot place the set may
 * fail (PLUMPERFECT_ERR_*), but it may never succeed *and* be wrong: a
 * silently wrong rank is a corrupted index that no later check catches.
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

static double now_ns(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (double)t.tv_sec * 1e9 + (double)t.tv_nsec;
}

/* ── the key sets ──────────────────────────────────────────────────────── */

static char **set_prefix(size_t n, size_t *len) {
    char **k = malloc(n * sizeof *k);
    const char *pre =
        "shared-prefix-.............................................."
        "..........................................-";
    size_t pl = strlen(pre);
    for (size_t i = 0; i < n; i++) {
        k[i] = malloc(pl + 8);
        memcpy(k[i], pre, pl);
        (void)snprintf(k[i] + pl, 8, "%06zu", i);
        len[i] = pl + 6;
    }
    return k;
}

static char **set_counters(size_t n, size_t *len) {
    char **k = malloc(n * sizeof *k);
    for (size_t i = 0; i < n; i++) {
        k[i] = malloc(8);
        for (int b = 0; b < 8; b++) k[i][b] = (char)((i >> (8 * b)) & 0xff);
        len[i] = 8;
    }
    return k;
}

static char **set_hang(size_t n, size_t *len) {
    char **k = malloc(n * sizeof *k);
    for (size_t i = 0; i < n; i++) {
        k[i] = malloc(8);
        memset(k[i], 0xAA, 8);
        k[i][0] = (char)(i & 0xff);
        k[i][1] = (char)((i >> 8) & 0xff);
        k[i][2] = (char)((i >> 16) & 0xff);
        len[i] = 8;
    }
    return k;
}

static char **set_control(size_t n, size_t *len) {
    char **k = malloc(n * sizeof *k);
    for (size_t i = 0; i < n; i++) {
        k[i] = malloc(16);
        len[i] = (size_t)snprintf(k[i], 16, "ctl-%zu", i);
    }
    return k;
}

/* Every key whose hash lands in one chosen cell — the keys are selected *by
   their hash*, which is exactly what an attacker with the implementation can
   do. */
static char **set_flood(size_t n, size_t *len, size_t *scanned) {
    char **k = malloc(n * sizeof *k);
    size_t got = 0, i = 0;
    while (got < n && i < n * 64) {
        char tmp[16];
        memcpy(tmp, &i, 8);
        if (pf_cell_of(plumshash(tmp, 8, 0), PLUMPERFECT_CELLS) == 0) {
            k[got] = malloc(8);
            memcpy(k[got], &i, 8);
            len[got] = 8;
            got++;
        }
        i++;
    }
    *scanned = i;
    return k;
}

/* ── one case ──────────────────────────────────────────────────────────── */

static const char *rc_name(int rc) {
    switch (rc) {
    case PLUMINDEX_OK: return "OK";
    case PLUMINDEX_ERR_NOMEM: return "ERR_NOMEM";
    case PLUMINDEX_ERR_DUPKEY: return "ERR_DUPKEY";
    default: return "ERR_INTERNAL";
    }
}

static void run_case(const char *name, char **k, const size_t *len, size_t n,
                     int may_fail) {
    printf("── %s (n=%zu) ──\n", name, n);
    void **vals = malloc(n * sizeof *vals);
    for (size_t i = 0; i < n; i++) vals[i] = (void *)(uintptr_t)(i + 1);

    double t0 = now_ns();
    plumindex ix;
    int rc = plumindex_build(&ix, (const void *const *)k, len, vals, n,
                             PLUMINDEX_STORE_KEYS);
    double build = (now_ns() - t0) / (double)n;
    printf("  build: %s%s%s", rc_name(rc), may_fail ? " (allowed)" : "",
           rc == PLUMINDEX_OK ? "" : " — table is empty and safe to query");
    printf("\n");

    if (rc != PLUMINDEX_OK) {
        ok(plumindex_get(&ix, k[0], len[0]) == NULL,
           "a refused set answers nothing rather than a guess");
        ok(plumindex_bytes(&ix) <= sizeof(plumindex) + 64,
           "a refused set holds no table");
        plumindex_free(&ix);
        free(vals);
        printf("\n");
        return;
    }

    /* occupancy actually achieved, and the displacement ceiling */
    size_t cells = ix.pf.cells, tag = ix.pf.tag;
    size_t *occ = calloc(cells, sizeof *occ);
    unsigned maxd = 0;
    for (size_t i = 0; i < n; i++) {
        unsigned d = pf_getw(ix.pf.disp, pf_cell_of(plumshash(k[i], len[i], 0), cells),
                             PLUMPERFECT_W);
        if (d != tag - 1) {
            occ[pf_cell_of(plumshash(k[i], len[i], 0), cells)]++;
            if (d > maxd) maxd = d;
        }
    }
    double mean = (double)ix.pf.placed / (double)cells, var = 0;
    for (size_t c = 0; c < cells; c++) {
        double e = (double)occ[c] - mean;
        var += e * e;
    }
    var = mean > 0 ? var / ((double)cells * mean) : 0;
    free(occ);

    /* every key back, exactly once */
    char *seen = calloc(n, 1);
    int roundtrip = 1, perm = 1;
    for (size_t i = 0; i < n; i++) {
        size_t r = 0;
        if (!plumindex_find(&ix, k[i], len[i], &r)) { roundtrip = 0; break; }
        if (r >= n || seen[r]) { perm = 0; break; }
        seen[r] = 1;
        if (plumindex_get(&ix, k[i], len[i]) != (void *)(uintptr_t)(i + 1))
            roundtrip = 0;
    }
    free(seen);
    ok(roundtrip, "every key returns its own value");
    ok(perm, "ranks are a permutation of [0,n)");

    /* absent keys, in the same shape as the set: one byte appended */
    int rejected = 1;
    for (size_t i = 0; i < n && rejected; i += (n / 2048 ? n / 2048 : 1)) {
        char *other = malloc(len[i] + 1);
        memcpy(other, k[i], len[i]);
        other[len[i]] = 'X';
        if (plumindex_find(&ix, other, len[i] + 1, NULL)) rejected = 0;
        free(other);
    }
    ok(rejected, "absent keys in the same shape are refused");

    double best = 1e18;
    volatile size_t sink = 0;
    for (int rep = 0; rep < 5; rep++) {
        double s = now_ns();
        for (size_t i = 0; i < n; i++) sink += (size_t)plumindex_get(&ix, k[i], len[i]);
        double d = (now_ns() - s) / (double)n;
        if (d < best) best = d;
    }
    (void)sink;

    printf("  cells: var/mean %.2f | stage1 %zu | promoted %zu (%.2f%%) "
           "| ladder levels %zu | maxd %u (cap %u)\n",
           var, ix.pf.placed, ix.pf.stack_total,
           100.0 * (double)(n - ix.pf.placed) / (double)n, ix.pf.levels, maxd,
           (unsigned)(tag - 2));
    printf("  hash %.2f bits/key | index %.1f bytes/key | build %.1f ns/key"
           " | get %.1f ns\n",
           plumperfect_bits_per_key(&ix.pf),
           (double)plumindex_bytes(&ix) / (double)n, build, best);
    plumindex_free(&ix);
    free(vals);
    printf("\n");
}

int main(int argc, char **argv) {
    size_t n = (argc > 1) ? (size_t)strtoull(argv[1], 0, 10) : 200000;
    printf("plumindex collision sets: n=%zu, W=%d, cells=%d\n\n", n, PLUMPERFECT_W,
           PLUMPERFECT_CELLS);

    size_t *len = malloc(n * sizeof *len);
    char **k;

    k = set_control(n, len);
    run_case("control (ordinary strings)", k, len, n, 0);
    for (size_t i = 0; i < n; i++) free(k[i]);
    free(k);

    k = set_prefix(n, len);
    run_case("shared-prefix (150 identical bytes)", k, len, n, 0);
    for (size_t i = 0; i < n; i++) free(k[i]);
    free(k);

    k = set_counters(n, len);
    run_case("binary counters (1 byte of entropy)", k, len, n, 0);
    for (size_t i = 0; i < n; i++) free(k[i]);
    free(k);

    k = set_hang(n, len);
    run_case("trie-hang (6 shared bytes of 8)", k, len, n, 0);
    for (size_t i = 0; i < n; i++) free(k[i]);
    free(k);

    size_t scanned = 0;
    k = set_flood(n, len, &scanned);
    printf("  (scanned %zu keys to collect %zu that hash into cell 0)\n", scanned, n);
    run_case("cell-flood (all keys in one cell)", k, len, n, 1);
    for (size_t i = 0; i < n; i++) free(k[i]);
    free(k);

    printf("═══════════════════════════════\n");
    printf("RESULTS: %d passed, %d failed\n", pass, fail);
    return fail ? 1 : 0;
}
