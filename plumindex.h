/*
 * plumindex.h — a read-mostly key -> value index on top of plumperfect.h.
 *
 *   #define PLUMPERFECT_IMPLEMENTATION
 *   #define PLUMINDEX_IMPLEMENTATION
 *   #include "plumindex.h"
 *
 * The perfect hash answers "where would this key live" in one multiply, one
 * cell lookup and one popcount — 4 bits/key, single probe, no comparisons.
 * What it cannot answer is "is this key here at all": an absent key hashes to
 * *some* rank in [0,n), and a rank that is wrong is indistinguishable from a
 * rank that is right.  So the index adds the one piece the hash deliberately
 * does not store:
 *
 *   hash-only  (default)   8 bytes/rank: the key's 64-bit hash.  A query is
 *                          rejected unless its hash matches the stored one,
 *                          so a false positive needs a 64-bit collision —
 *                          2^-64 per query, and independent of n.
 *   exact                  key pointer and length per rank instead: the
 *                          candidate must memcmp equal.  No collision at all,
 *                          at 16 bytes/rank more than hash-only, and the
 *                          caller's keys must outlive the index.
 *
 * Both are far larger than the 4 bits/key hash — that is the point: the
 * perfect hash is what makes the *lookup* one probe, the verification is the
 * price of the table actually meaning something.  Measured at n=1M (test_index,
 * test_collide): 3.39 bits/key for the hash, 16.4 bytes/key for the whole
 * hash-only index, 24.4 bytes/key exact (exact mode drops the hash array: the
 * memcmp decides, so storing both would buy nothing).  Lookup is
 * memory-bound, not hash-bound: 8 random bytes per query into an 8 MB array
 * cost 30-90 ns on a phone while the hash itself is ~5 ns.
 *
 * This is not a map: one value per key, built once, no delete, and a rebuild
 * is the only way to add a key (insert-or-update in place is supported via
 * plumindex_set, which cannot create).  For a mutable table use plummap.h.
 */
#ifndef PLUMINDEX_H
#define PLUMINDEX_H

#include <stddef.h>
#include <stdint.h>

#include "plumperfect.h"

#define PLUMINDEX_STORE_KEYS 1u /* keep key pointer + length for exact checks */

enum {
    PLUMINDEX_OK = 0,
    PLUMINDEX_ERR_NOMEM = -1,
    PLUMINDEX_ERR_DUPKEY = -2,
    PLUMINDEX_ERR_INTERNAL = -3
};

typedef struct {
    plumperfect pf;
    size_t n;
    unsigned flags;
    uint64_t *h;       /* per rank: key hash, for rejection */
    const void **keys; /* per rank: key pointer (exact mode only) */
    size_t *lens;      /* per rank: key length (exact mode only) */
    void **vals;       /* per rank: the value */
} plumindex;

/* Builds over n keys.  vals may be NULL (every value starts NULL) or an array
   of n values, taken in insertion order — the index reorders them internally
   to rank order.  The keys are borrowed: they must stay valid and unchanged
   while the index lives (exact mode compares against them). */
int plumindex_build(plumindex *ix, const void *const *keys, const size_t *lens,
                    void *const *vals, size_t n, unsigned flags);

/* Returns the stored value, or NULL if absent (so a NULL value is
   indistinguishable from an absent key — use plumindex_find to tell them
   apart). */
void *plumindex_get(const plumindex *ix, const void *key, size_t len);

/* 1 and *rank set if present, 0 (and *rank untouched) if absent. */
int plumindex_find(const plumindex *ix, const void *key, size_t len, size_t *rank);

void *plumindex_at(const plumindex *ix, size_t rank);

/* Insert-or-update by key. Cannot create a key: returns 0 if the key was not
   part of the build (the table would have to grow, and the ranks are fixed). */
int plumindex_set(plumindex *ix, const void *key, size_t len, void *val);

size_t plumindex_bytes(const plumindex *ix);
size_t plumindex_hash_bits_per_key(const plumindex *ix);
void plumindex_free(plumindex *ix);

#endif /* PLUMINDEX_H */

#ifdef PLUMINDEX_IMPLEMENTATION
#ifndef PLUMINDEX_IMPLEMENTED
#define PLUMINDEX_IMPLEMENTED

#include <stdlib.h>
#include <string.h>

static void plumindex_reset(plumindex *ix) { memset(ix, 0, sizeof *ix); }

int plumindex_build(plumindex *ix, const void *const *keys, const size_t *lens,
                    void *const *vals, size_t n, unsigned flags) {
    plumindex_reset(ix);
    int rc = plumperfect_build(&ix->pf, keys, lens, n);
    if (rc != PLUMPERFECT_OK) {
        /* leave a queryable empty index: a failed build must not leave a
           half-built table that dereferences NULL on the next get(). */
        plumperfect_free(&ix->pf);
        return rc == PLUMPERFECT_ERR_DUPKEY ? PLUMINDEX_ERR_DUPKEY
               : rc == PLUMPERFECT_ERR_NOMEM ? PLUMINDEX_ERR_NOMEM
                                             : PLUMINDEX_ERR_INTERNAL;
    }
    ix->n = n;
    ix->flags = flags;
    if (n == 0) return PLUMINDEX_OK;

    /* Exact mode verifies with memcmp, so it needs no hash array: storing
       both would pay 8 bytes/rank for a check the pointer already answers. */
    if (!(flags & PLUMINDEX_STORE_KEYS)) ix->h = malloc(n * sizeof *ix->h);
    ix->vals = malloc(n * sizeof *ix->vals);
    if (flags & PLUMINDEX_STORE_KEYS) {
        ix->keys = malloc(n * sizeof *ix->keys);
        ix->lens = malloc(n * sizeof *ix->lens);
    }
    if ((!(flags & PLUMINDEX_STORE_KEYS) && !ix->h) || !ix->vals ||
        ((flags & PLUMINDEX_STORE_KEYS) && (!ix->keys || !ix->lens))) {
        plumindex_free(ix);
        return PLUMINDEX_ERR_NOMEM;
    }
    for (size_t i = 0; i < n; i++) {
        size_t r = plumperfect_index(&ix->pf, keys[i], lens[i]);
        if (r >= n) { /* cannot happen: the hash is dense by contract */
            plumindex_free(ix);
            return PLUMINDEX_ERR_INTERNAL;
        }
        if (ix->h) ix->h[r] = plumshash(keys[i], lens[i], 0);
        ix->vals[r] = vals ? vals[i] : NULL;
        if (ix->keys) {
            ix->keys[r] = keys[i];
            ix->lens[r] = lens[i];
        }
    }
    return PLUMINDEX_OK;
}

static inline int plumindex_check(const plumindex *ix, uint64_t h, size_t r,
                                  const void *key, size_t len) {
    if (ix->keys) /* exact mode: the stored key decides, and only memcmp can */
        return ix->lens[r] == len && memcmp(ix->keys[r], key, len) == 0;
    return ix->h && ix->h[r] == h;
}

int plumindex_find(const plumindex *ix, const void *key, size_t len, size_t *rank) {
    if (ix->n == 0 || (!ix->h && !ix->keys)) return 0;
    uint64_t h = plumshash(key, len, 0);
    size_t r = plumperfect_index_hash(&ix->pf, h);
    if (r >= ix->n || !plumindex_check(ix, h, r, key, len)) return 0;
    if (rank) *rank = r;
    return 1;
}

void *plumindex_get(const plumindex *ix, const void *key, size_t len) {
    size_t r;
    return plumindex_find(ix, key, len, &r) ? ix->vals[r] : NULL;
}

void *plumindex_at(const plumindex *ix, size_t rank) {
    return (rank < ix->n && ix->vals) ? ix->vals[rank] : NULL;
}

int plumindex_set(plumindex *ix, const void *key, size_t len, void *val) {
    size_t r;
    if (!plumindex_find(ix, key, len, &r)) return 0;
    ix->vals[r] = val;
    return 1;
}

size_t plumindex_bytes(const plumindex *ix) {
    size_t b = sizeof *ix + plumperfect_bytes(&ix->pf);
    if (!ix->n || (!ix->h && !ix->keys)) return b;
    b += ix->n * sizeof(void *); /* vals */
    if (ix->h) b += ix->n * sizeof(uint64_t);
    if (ix->keys) b += ix->n * (sizeof(void *) + sizeof(size_t));
    return b;
}

size_t plumindex_hash_bits_per_key(const plumindex *ix) {
    return (size_t)(plumperfect_bits_per_key(&ix->pf) + 0.5);
}

void plumindex_free(plumindex *ix) {
    if (!ix) return;
    plumperfect_free(&ix->pf);
    free(ix->h);
    free(ix->keys);
    free(ix->lens);
    free(ix->vals);
    plumindex_reset(ix);
}

#endif /* PLUMINDEX_IMPLEMENTED */
#endif /* PLUMINDEX_IMPLEMENTATION */
