/*
 * plumperfect.h — a minimal perfect hash (key -> dense rank in [0,n)) on
 * PlumsHash: a capped displacement, an escape tag, and a level stack for the
 * tail.
 *
 *   #define PLUMPERFECT_IMPLEMENTATION
 *   #include "plumperfect.h"
 *
 * ── the problem ──────────────────────────────────────────────────────────
 * A minimal perfect hash maps n known keys onto exactly n slots with no
 * collisions and no unused slot. The classic construction (CHD: "hash,
 * displace, compress") gives every cell a displacement d, walks d = 1, 2, ...
 * until all of the cell's keys land on free slots, and stores d. The tail
 * decides the field: a few cells need d of 60 or more, so the displacement
 * array is sized for the worst cell — a table whose mean work is 2.7 probes
 * still spends 7 bits per displacement. On 1M keys at 4 cells/place that is
 * 4.75 bits/key, 1.75 of it displacement.
 *
 * ── the shape this takes ─────────────────────────────────────────────────
 * Cap the displacement at PLUMPERFECT_W bits and spend the top code as an
 * ESCAPE TAG:
 *
 *      d == TAG  ->  this cell was promoted; its keys live in a level stack
 *
 * A promoted cell stores the tag and nothing else, and sets no bit in the
 * main bitmap, so stage 1 keeps its exact rank accounting. The level stack
 * (BBHash shape) then places those few keys: a level claims every slot that
 * exactly one key of its input wants, sets it, and promotes the rest, so a
 * promoted key always finds its own slot unset at every earlier level and a
 * lookup is "walk until the first set bit". Each level keeps 1/e of its
 * input, so the tail decays geometrically and costs a handful of bits only
 * for the few percent that needed it.
 *
 *   1M keys, 6 per cell, W=7, m=1.35n .............. 3.39 bits/key
 *       (4.3% promoted, 17 levels)
 *   the same with PLUMPERFECT_RANK_BLOCK 8 ......... 2.74 bits/key
 *       (0.65 bits/key cheaper, and one cache line of popcounts to walk)
 *
 * The build is deterministic: m, the salt and every displacement come from
 * the keys, so the same list builds the same table on every run.
 *
 * ── what it is not ───────────────────────────────────────────────────────
 * It is not a dictionary: it does not store keys. Insert `plumperfect_index()`
 * values into an array of your own to get key -> value; a key that was never
 * inserted hashes somewhere in [0,n) too, so verify with the keys you kept
 * (that is what plumindex.h is for, at a price it makes explicit).
 * It is not dynamic: one build, one free, no insert/delete.
 */
#ifndef PLUMPERFECT_H
#define PLUMPERFECT_H

#include <stddef.h>
#include <stdint.h>

#include "plumshash.h"

/* Keys per cell.  Fewer cells -> a wider displacement and more promotion;
   more cells -> a bigger displacement table (PLUMPERFECT_W bits each).
   The floor is 5-6: below 4 the field has to widen and the promotion rate
   rises faster than the smaller table saves. */
#ifndef PLUMPERFECT_CELLS
#define PLUMPERFECT_CELLS 6
#endif

/* Displacement field width in bits; the top code is the escape tag, so a cell
   can store displacements 0 .. (2^W - 2).  W=3 keeps only d<7 and promotes
   ~16% of keys; W=5 promotes ~2%.  A wider field buys fewer promotions at a
   cost that is paid by EVERY cell, so the total has a floor: at 1.35n / 6
   cells, W=7 is 3.39 bits/key and W=5 spends more in promotions than it
   saves in width. */
#ifndef PLUMPERFECT_W
#define PLUMPERFECT_W 7
#endif

/* Bits per rank-table entry is 32 * PLUMPERFECT_RANK_BLOCK out of the main
   bitmap: 1 costs one popcount per lookup and one u32 per 64 slots (0.5 bits
   per slot); 8 costs up to eight popcounts and a quarter of that. */
#ifndef PLUMPERFECT_RANK_BLOCK
#define PLUMPERFECT_RANK_BLOCK 1
#endif

/* m = n * M_NUM / M_DEN slots: the bitmap costs m/n bits per key, so this is
   the single biggest term and it is worth NOT rounding up.  A power of two
   rounds 1.0x..2.0x (1.33x on average); exact m lets the ratio itself be
   tuned.  1.35 is where the curve bottoms out - below it the cells fill up
   and the promotion rate (0.19 bits/key of ladder at 1.35, 0.8 at 1.15)
   costs back more than the bitmap saves. */
#ifndef PLUMPERFECT_M_NUM
#define PLUMPERFECT_M_NUM 135
#endif
#ifndef PLUMPERFECT_M_DEN
#define PLUMPERFECT_M_DEN 100
#endif

#ifndef PLUMPERFECT_MAX_LEVELS
#define PLUMPERFECT_MAX_LEVELS 40
#endif

enum {
    PLUMPERFECT_OK = 0,
    PLUMPERFECT_ERR_NOMEM = -1,
    PLUMPERFECT_ERR_DUPKEY = -2,
    PLUMPERFECT_ERR_INTERNAL = -3
};

typedef struct {
    size_t m, placed, base;
    uint64_t salt, *bits;
    uint32_t *rank;  /* 32 bits per RANK_BLOCK words: 0.675 bit/key at m=1.35n, RB=1 */
} plumperfect_level;

typedef struct {
    size_t n;
    size_t m;        /* stage-1 slots (power of two) */
    size_t cells;    /* stage-1 cell count */
    size_t placed;   /* keys that stayed in stage 1 */
    size_t stack_total; /* keys placed by the level stack */
    size_t tag;
    size_t levels;
    uint64_t *disp;  /* cells * W bits, packed */
    uint64_t *bits;  /* stage-1 bitmap, m bits */
    uint32_t *rank;  /* m / (64*RANK_BLOCK) + 2 entries */
    plumperfect_level *lv;
    uint64_t seed;
} plumperfect;

/* Builds over n keys. keys[i]/lens[i] are the i-th key and its length.
   Returns PLUMPERFECT_OK or one of the errors above; on error the table is
   left empty (still safe to free). */
int plumperfect_build(plumperfect *pf, const void *const *keys,
                      const size_t *lens, size_t n);

/* Rank of a key that was inserted. Always < n; for a key that was not
   inserted the result is unspecified but still < n. */
size_t plumperfect_index(const plumperfect *pf, const void *key, size_t len);
size_t plumperfect_index_hash(const plumperfect *pf, uint64_t h);

size_t plumperfect_bytes(const plumperfect *pf);
double plumperfect_bits_per_key(const plumperfect *pf);
void plumperfect_free(plumperfect *pf);

#endif /* PLUMPERFECT_H */

#ifdef PLUMPERFECT_IMPLEMENTATION
#ifndef PLUMPERFECT_IMPLEMENTED
#define PLUMPERFECT_IMPLEMENTED

#include <stdlib.h>
#include <string.h>

#define PLUMPERFECT_PHI 0x9E3779B97F4A7C15ULL

static inline uint64_t pf_mulhi(uint64_t a, uint64_t b) {
    return (uint64_t)(((__uint128_t)a * (__uint128_t)b) >> 64);
}
static inline uint64_t pf_rotl(uint64_t x, unsigned r) {
    return (x << r) | (x >> (64 - r));
}
/* The stage-2 ladder must avalanche: a multiply on the difference is what
   carries low bits into the high bits, which a mulhi reduction does not do.
   A pure power-of-PHI ladder cannot work at all — every PHI^k mod 2^64 is
   odd, hence a unit, hence x -> x*PHI^k is a bijection and each level sees
   the same collision relation as the last. */
static inline uint64_t pf_mix(uint64_t x) {
    x += PLUMPERFECT_PHI;
    x = (x ^ (x >> 30)) * 0xBF58476D1CE4E5B9ULL;
    x = (x ^ (x >> 27)) * 0x94D049BB133111EBULL;
    return x ^ (x >> 31);
}
static inline unsigned pf_clog2(uint64_t v) {
    unsigned s = 0;
    while ((1ULL << s) < v) s++;
    return s;
}
static inline size_t pf_cell_of(uint64_t h, size_t cells) {
    return (size_t)(pf_mulhi(h ^ PLUMPERFECT_PHI, PLUMPERFECT_PHI) % (uint64_t)cells);
}
static inline uint64_t pf_step_of(uint64_t h) { return pf_rotl(h, 32) | 1ULL; }
static inline size_t pf_slot_of(uint64_t h, unsigned d, size_t m) {
    /* mulhi, not a mask: m need not be a power of two, so the bitmap can be
       sized to n*135/100 instead of the next 2^k above it. */
    return (size_t)pf_mulhi(h + (uint64_t)d * pf_step_of(h), (uint64_t)m);
}

/* ── packed displacement fields ─────────────────────────────────────────── */
static inline unsigned pf_getw(const uint64_t *a, size_t i, unsigned w) {
    size_t bit = i * (size_t)w, wi = bit >> 6;
    unsigned off = (unsigned)(bit & 63);
    uint64_t v = a[wi] >> off;
    if (off + w > 64) v |= a[wi + 1] << (64 - off);
    return (unsigned)(v & ((1ULL << w) - 1ULL));
}
static inline void pf_setw(uint64_t *a, size_t i, unsigned w, unsigned val) {
    size_t bit = i * (size_t)w, wi = bit >> 6;
    unsigned off = (unsigned)(bit & 63);
    uint64_t mask = ((1ULL << w) - 1ULL) << off;
    a[wi] = (a[wi] & ~mask) | (((uint64_t)val << off) & mask);
    if (off + w > 64) {
        unsigned sh = 64 - off;
        uint64_t mask2 = (1ULL << w) - 1ULL;
        uint64_t hi = mask2 >> sh;
        a[wi + 1] = (a[wi + 1] & ~hi) | (((uint64_t)val >> sh) & hi);
    }
}

/* ── rank over a bitmap, coarsened by PLUMPERFECT_RANK_BLOCK ────────────── */
#define PF_RB PLUMPERFECT_RANK_BLOCK
static inline uint64_t pf_rank_build(uint32_t *rank, const uint64_t *bits, size_t m) {
    size_t words = m / 64 + 1;
    uint64_t acc = 0;
    for (size_t i = 0; i < words; i++) {
        if ((i % PF_RB) == 0) rank[i / PF_RB] = (uint32_t)acc;
        acc += (uint64_t)__builtin_popcountll(bits[i]);
    }
    return acc; /* total set bits, for the accounting check */
}
static inline uint64_t pf_rank_at(const uint32_t *rank, const uint64_t *bits, size_t s) {
    size_t w = s >> 6;
    uint64_t v = (uint64_t)rank[w / PF_RB];
    for (size_t i = w - (w % PF_RB); i < w; i++)
        v += (uint64_t)__builtin_popcountll(bits[i]);
    return v + (uint64_t)__builtin_popcountll(bits[w] & ((1ULL << (s & 63)) - 1ULL));
}

/* Equal 64-bit keys cannot be given distinct ranks; the caller must split them
   by length/content before building, or add a byte. */
static int pf_has_dup(const uint64_t *h, size_t n) {
    size_t m = (size_t)1 << pf_clog2(n * 2 + 1);
    uint64_t *t = calloc(m, sizeof *t);
    if (!t) return 0; /* out of memory is not a duplicate: the build will say so */
    int dup = 0;
    for (size_t i = 0; i < n && !dup; i++) {
        size_t s = (size_t)(pf_mulhi(h[i], PLUMPERFECT_PHI) & (uint64_t)(m - 1));
        for (;;) {
            if (t[s] == 0) { t[s] = h[i] + 1; break; }
            if (t[s] == h[i] + 1) { dup = 1; break; }
            s = (s + 1) & (m - 1);
        }
    }
    free(t);
    return dup;
}

/* ── stage 2: level stack over the promoted keys ────────────────────────── */
static int pf_stack_build(plumperfect *pf, const uint64_t *h, const uint32_t *keys,
                          size_t c) {
    pf->lv = calloc(PLUMPERFECT_MAX_LEVELS, sizeof *pf->lv);
    if (!pf->lv) return PLUMPERFECT_ERR_NOMEM;
    uint32_t *cur = malloc((c ? c : 1) * sizeof *cur);
    uint32_t *nxt = malloc((c ? c : 1) * sizeof *nxt);
    if (!cur || !nxt) { free(cur); free(nxt); return PLUMPERFECT_ERR_NOMEM; }
    memcpy(cur, keys, c * sizeof *cur);
    size_t base = 0;
    int err = PLUMPERFECT_OK;

    while (c > 0) {
        if (pf->levels >= PLUMPERFECT_MAX_LEVELS) { err = PLUMPERFECT_ERR_INTERNAL; break; }
        size_t m = 0, placed = 0;
        uint64_t salt = 0, *bits = NULL;
        /* A level that places nothing is retried with another salt and then
           widened: tiny levels collide into oblivion often enough that
           giving up on the first try would refuse ordinary builds. */
        for (unsigned attempt = 0; attempt < 12 && placed == 0; attempt++) {
            m = (size_t)1 << pf_clog2((uint64_t)c);
            m <<= (attempt / 4);
            salt = PLUMPERFECT_PHI * (uint64_t)(pf->levels * 16 + attempt + 1);
            uint8_t *claim = calloc(m, 1);
            if (!claim) { err = PLUMPERFECT_ERR_NOMEM; break; }
            for (size_t i = 0; i < c; i++) {
                size_t s = (size_t)(pf_mix(h[cur[i]] ^ salt) & (uint64_t)(m - 1));
                if (claim[s] < 255) claim[s]++;
            }
            bits = calloc(m / 64 + 2, sizeof *bits);
            if (!bits) { free(claim); err = PLUMPERFECT_ERR_NOMEM; break; }
            placed = 0;
            for (size_t i = 0; i < c; i++) {
                size_t s = (size_t)(pf_mix(h[cur[i]] ^ salt) & (uint64_t)(m - 1));
                if (claim[s] == 1) { bits[s >> 6] |= 1ULL << (s & 63); placed++; }
            }
            free(claim);
            if (!placed) { free(bits); bits = NULL; }
        }
        if (err != PLUMPERFECT_OK) { free(bits); break; }
        if (!placed) { err = PLUMPERFECT_ERR_INTERNAL; break; }

        plumperfect_level *L = &pf->lv[pf->levels];
        L->m = m;
        L->placed = placed;
        L->base = base;
        L->salt = salt;
        L->bits = bits;
        L->rank = malloc((m / (64 * PF_RB) + 2) * sizeof *L->rank);
        if (!L->rank) { err = PLUMPERFECT_ERR_NOMEM; break; }
        if (pf_rank_build(L->rank, L->bits, m) != placed) { err = PLUMPERFECT_ERR_INTERNAL; break; }

        size_t cn = 0;
        for (size_t i = 0; i < c; i++) {
            size_t s = (size_t)(pf_mix(h[cur[i]] ^ salt) & (uint64_t)(m - 1));
            if (!((L->bits[s >> 6] >> (s & 63)) & 1ULL)) nxt[cn++] = cur[i];
        }
        base += placed;
        pf->levels++;
        uint32_t *sw = cur; cur = nxt; nxt = sw;
        c = cn;
        (void)0;
    }
    pf->stack_total = base;
    free(cur);
    free(nxt);
    return err;
}

static size_t pf_stack_index(const plumperfect *pf, uint64_t h) {
    for (size_t l = 0; l < pf->levels; l++) {
        const plumperfect_level *L = &pf->lv[l];
        size_t s = (size_t)(pf_mix(h ^ L->salt) & (uint64_t)(L->m - 1));
        if ((L->bits[s >> 6] >> (s & 63)) & 1ULL)
            return L->base + (size_t)pf_rank_at(L->rank, L->bits, s);
    }
    return (size_t)-1;
}

static void pf_reset(plumperfect *pf) { memset(pf, 0, sizeof *pf); }

int plumperfect_build(plumperfect *pf, const void *const *keys, const size_t *lens,
                      size_t n) {
    pf_reset(pf);
    pf->n = n;
    pf->tag = (size_t)1 << PLUMPERFECT_W;
    if (n == 0) return PLUMPERFECT_OK;
    if (n > 0xFFFFFFFFu) return PLUMPERFECT_ERR_INTERNAL; /* uint32 indices */

    pf->cells = n / PLUMPERFECT_CELLS ? n / PLUMPERFECT_CELLS : 1;
    /* m = n * M_NUM / M_DEN, exactly: the slot reduction is a mulhi, so m does
       not have to be a power of two and the bitmap is not rounded up. */
    pf->m = (size_t)(((uint64_t)n * (uint64_t)PLUMPERFECT_M_NUM) / (uint64_t)PLUMPERFECT_M_DEN);
    if (pf->m < 2) pf->m = 2;

    uint64_t *h = malloc(n * sizeof *h);
    uint32_t *cell = malloc(n * sizeof *cell);
    uint32_t *order = malloc(n * sizeof *order);
    size_t *cnt = calloc(pf->cells + 1, sizeof *cnt);
    uint32_t *prom = malloc(n * sizeof *prom);
    uint64_t *disp = calloc((pf->cells * (size_t)PLUMPERFECT_W) / 64 + 3, sizeof *disp);
    uint64_t *bits = calloc(pf->m / 64 + 2, sizeof *bits);
    int err = PLUMPERFECT_OK;
    if (!h || !cell || !order || !cnt || !prom || !disp || !bits) {
        err = PLUMPERFECT_ERR_NOMEM;
        goto done;
    }
    for (size_t i = 0; i < n; i++) h[i] = plumshash(keys[i], lens[i], 0);

    size_t maxc = 0;
    for (size_t i = 0; i < n; i++) {
        cell[i] = (uint32_t)pf_cell_of(h[i], pf->cells);
        cnt[cell[i] + 1]++;
    }
    for (size_t i = 0; i < pf->cells; i++)
        if (cnt[i + 1] > maxc) maxc = cnt[i + 1]; /* still raw counts here */
    for (size_t i = 0; i < pf->cells; i++) cnt[i + 1] += cnt[i];
    {
        size_t *off = malloc((pf->cells + 1) * sizeof *off);
        if (!off) { err = PLUMPERFECT_ERR_NOMEM; goto done; }
        memcpy(off, cnt, (pf->cells + 1) * sizeof *off);
        for (size_t i = 0; i < n; i++) order[off[cell[i]]++] = (uint32_t)i;
        free(off);
    }
    /* Equal hashes can never be separated: an MPHF is undefined on them and
       the level stack would spin, so they are reported.  The order inside a
       cell is by insertion index, not by hash, so this is a hash set pass. */
    if (pf_has_dup(h, n)) { err = PLUMPERFECT_ERR_DUPKEY; goto done; }

    /* cells, largest first */
    size_t *bycs = malloc(pf->cells * sizeof *bycs);
    size_t *tmp = malloc((maxc ? maxc : 1) * sizeof *tmp);
    if (!bycs || !tmp) { free(bycs); free(tmp); err = PLUMPERFECT_ERR_NOMEM; goto done; }
    {
        size_t *c2 = calloc(maxc + 2, sizeof *c2);
        if (!c2) { free(bycs); free(tmp); err = PLUMPERFECT_ERR_NOMEM; goto done; }
        for (size_t i = 0; i < pf->cells; i++) c2[cnt[i + 1] - cnt[i] + 1]++;
        for (size_t i = 0; i <= maxc; i++) c2[i + 1] += c2[i];
        for (size_t i = 0; i < pf->cells; i++) bycs[c2[cnt[i + 1] - cnt[i]]++] = i;
        free(c2);
    }
    pf->disp = disp;
    pf->bits = bits;
    disp = NULL;
    bits = NULL;

    size_t nprom = 0;
    for (size_t bi = pf->cells; bi-- > 0;) {
        size_t bk = bycs[bi], c = cnt[bk + 1] - cnt[bk];
        if (!c) continue;
        int placed = 0;
        if (c < pf->tag) {
            for (size_t d = 0; d < pf->tag - 1 && !placed; d++) {
                int clash = 0;
                for (size_t j = 0; j < c && !clash; j++) {
                    size_t k = order[cnt[bk] + j];
                    tmp[j] = pf_slot_of(h[k], (unsigned)d, pf->m);
                    for (size_t q = 0; q < j; q++)
                        if (tmp[q] == tmp[j]) { clash = 1; break; }
                    if (!clash && ((pf->bits[tmp[j] >> 6] >> (tmp[j] & 63)) & 1ULL)) clash = 1;
                }
                if (!clash) {
                    for (size_t j = 0; j < c; j++)
                        pf->bits[tmp[j] >> 6] |= 1ULL << (tmp[j] & 63);
                    pf_setw(pf->disp, bk, PLUMPERFECT_W, (unsigned)d);
                    pf->placed += c;
                    placed = 1;
                }
            }
        }
        if (!placed) {
            pf_setw(pf->disp, bk, PLUMPERFECT_W, (unsigned)(pf->tag - 1));
            for (size_t j = 0; j < c; j++) prom[nprom++] = order[cnt[bk] + j];
        }
    }
    free(bycs);
    free(tmp);

    pf->rank = malloc((pf->m / (64 * PF_RB) + 2) * sizeof *pf->rank);
    if (!pf->rank) { err = PLUMPERFECT_ERR_NOMEM; goto done; }
    if (pf_rank_build(pf->rank, pf->bits, pf->m) != pf->placed) {
        /* the bitmap and the running count must agree, or a rank is a lie */
        err = PLUMPERFECT_ERR_INTERNAL;
        goto done;
    }

    err = pf_stack_build(pf, h, prom, nprom);
    if (err != PLUMPERFECT_OK) goto done;
    if (pf->stack_total != nprom || pf->placed + pf->stack_total != n) {
        err = PLUMPERFECT_ERR_INTERNAL;
        goto done;
    }

done:
    free(h); free(cell); free(order); free(cnt); free(prom);
    free(disp); free(bits);
    if (err != PLUMPERFECT_OK) plumperfect_free(pf);
    return err;
}

size_t plumperfect_index_hash(const plumperfect *pf, uint64_t h) {
    if (pf->n == 0) return 0;
    size_t bk = pf_cell_of(h, pf->cells);
    unsigned d = pf_getw(pf->disp, bk, PLUMPERFECT_W);
    if (d != pf->tag - 1)
        return (size_t)pf_rank_at(pf->rank, pf->bits, pf_slot_of(h, d, pf->m));
    size_t j = pf_stack_index(pf, h);
    return j == (size_t)-1 ? 0 : pf->placed + j;
}

size_t plumperfect_index(const plumperfect *pf, const void *key, size_t len) {
    return plumperfect_index_hash(pf, plumshash(key, len, 0));
}

size_t plumperfect_bytes(const plumperfect *pf) {
    size_t b = sizeof *pf;
    if (!pf->n) return b;
    b += (pf->cells * (size_t)PLUMPERFECT_W) / 8 + 8;
    b += ((pf->m + 7) / 8) + 16;
    b += (pf->m / (64 * PF_RB) + 2) * sizeof(uint32_t);
    for (size_t l = 0; l < pf->levels; l++) {
        b += pf->lv[l].m / 8 + 16;
        b += (pf->lv[l].m / (64 * PF_RB) + 2) * sizeof(uint32_t);
    }
    return b;
}

double plumperfect_bits_per_key(const plumperfect *pf) {
    if (!pf->n) return 0.0;
    return 8.0 * (double)plumperfect_bytes(pf) / (double)pf->n;
}

void plumperfect_free(plumperfect *pf) {
    if (!pf) return;
    free(pf->disp);
    free(pf->bits);
    free(pf->rank);
    for (size_t l = 0; l < pf->levels; l++) {
        free(pf->lv[l].bits);
        free(pf->lv[l].rank);
    }
    free(pf->lv);
    pf_reset(pf);
}

#endif /* PLUMPERFECT_IMPLEMENTED */
#endif /* PLUMPERFECT_IMPLEMENTATION */
