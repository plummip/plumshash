/*
 * plummap.h — the key -> value table, on the same probe as the intern pool
 * =========================================================================
 * PlumsHash ships five table structures, and each answers a different
 * question:
 *
 *   hybrid_intern.h   "these bytes are THIS string"   string -> handle
 *                     one copy per distinct string, an 8-byte handle that
 *                     resolves back to the bytes zero-copy, T0/T1
 *                     lifetimes, lock-free reads.
 *
 *   plummap.h (here)  "this key has THIS value"       key -> uint64
 *                     the caller brings a value, the map owns a copy of
 *                     the key, `get` returns the value. No handles, no
 *                     tiers, no epochs, no lock.
 *
 *   plumperfect.h     "these n keys ARE these n ranks" key -> [0, n)
 *                     built once from a key list: 3.4 bits/key, one
 *                     multiply and one popcount, no comparison on the
 *                     hit path.
 *
 *   plumindex.h       "this key has THIS value, in dense order"
 *                     plumperfect plus the one word per rank that rejects
 *                     absent keys. The read-mostly shape of what this map
 *                     is for the mutable case.
 *
 *   plumkw.h          "this WORD has id K"            keyword -> small id
 *                     a few hundred keys that never change and fit in L1:
 *                     one probe, 16 bytes a slot.
 *
 * The intern pool is not a map and must not be pressed into being one: it
 * dedups by content and hands back an identity, so attaching a value means
 * a side table anyway, and it pays for epochs, tiers and a lock that a map
 * owned by one caller does not need. What all five share is the probe — a
 * ctrl byte per slot, one vector compare per group, the fingerprint from
 * the top of the hash — because that part is worth getting right once.
 *
 * DESIGN
 *   probe       open addressing, group-at-a-time (16 or 32 ctrl bytes per
 *               vector load), linear scan within a group, tombstones
 *               reused on the insert path only.
 *   slot        16 bytes: { uint32 key_loc; uint32 key_lf; uint64 value }.
 *               `key_loc` packs the arena chunk (8 bits) and the offset in
 *               it (20 bits), as a pool slot does, so a key may be 1 MB
 *               and the slot stays two cache-line halves wide. `key_lf`
 *               holds the length in its low 20 bits and a 12-bit
 *               fingerprint above it, so length and tag arrive in the load
 *               that finds the slot.
 *   home        bucket = mulhi(h rotated 32, M), never mulhi(h, M): mulhi
 *               reads the TOP bits and the tag is the top 7, so an
 *               unrotated home would file every key of a group under that
 *               group's own tag and the tag would stop rejecting anything.
 *   keys        COPIED into a map-owned bump arena on insert of a new key,
 *               and never copied again — updating a key's value costs one
 *               probe and one store. Case-sensitive byte strings; `\0` is
 *               not special and a key may be empty.
 *   values      uint64. Anything that fits: an int, a pointer (cast
 *               through uintptr_t), a packed tag.
 *   load        m = ceil(keys * 8/5) slots, so 0.625; a grow rehashes the
 *               live entries into twice the slot count and drops every
 *               tombstone on the way.
 *   threads     NONE. Writers must be serialized by the caller and reads
 *               must not overlap writes. This is deliberate: a map is
 *               usually owned by one caller, so a lock would be paid for on
 *               every get to protect a table that only one thread touches.
 *               Add a lock at the call site where a map really is shared.
 *   reclamation the key arena is retained until destroy. A grow reallocates
 *               the TABLE and frees the old one, and that is safe because
 *               the table is not the memory keys live in: an entry's key
 *               location is an arena coordinate, not a pointer.
 *
 * Usage:
 *
 *   #define PLUMSHASH_IMPLEMENTATION      // in exactly one TU
 *   #include "plumshash.h"
 *   #include "plummap.h"
 *
 *   PlMap *m = pl_map_new(1024);
 *   pl_map_put(m, "cid", 3, 42);
 *   uint64_t v;
 *   if (pl_map_get(m, "cid", 3, &v)) { ... }
 *   pl_map_free(m);
 *
 * `pl_map_put` returns the previous value through `old` when the key was
 * already present, so put is also "get and set" in one probe.
 */
#ifndef PLUMMAP_H
#define PLUMMAP_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#if defined(__AVX2__) || defined(__SSE2__)
#include <immintrin.h>
#endif
#if defined(__ARM_NEON) || defined(__aarch64__)
#include <arm_neon.h>
#endif

#include "plumshash.h"

#ifdef __cplusplus
extern "C" {
#endif

#define PL_MAP_MAX_KEY       0xFFFFFu     /* the slot's 20-bit length field */
#define PL_MAP_CHUNK_MAX     (1u << 20)
#define PL_MAP_MAX_CHUNKS    255u
#define PL_MAP_MAX_SLOTS     (1u << 24)
#define PL_LOAD_NUM          3u
#define PL_LOAD_DEN          4u

/* The table is a SIZE, not a mask. M is rounded to a whole number of probe
 * groups and a slot is found with a mulhi, so a 1M-key table allocates
 * 1.34M slots instead of 2.10M. The mask forced M to the next power of two,
 * which padded the slot array by up to 2x and the ctrl array with it — the
 * padding is not a stream a MISS touches, but it is TLB and cache a HIT
 * pays for on every dependent load. */
#ifndef PL_TABLE_SLACK_NUM
#define PL_TABLE_SLACK_NUM   8u
#endif
#ifndef PL_TABLE_SLACK_DEN
#define PL_TABLE_SLACK_DEN   5u
#endif

/* ctrl byte values. A tag is 1..0x7F; 0 is "never used" (the probe's stop
 * signal) and 0x80 is a tombstone. */
#define PL_CTRL_EMPTY   0x00u
#define PL_CTRL_DELETED 0x80u

#if defined(__AVX2__)
# define PL_GROUP 32
#else
# define PL_GROUP 16
#endif

typedef struct PlChunk {
    struct PlChunk *next;
    uint32_t        cap;
    uint32_t        bump;
    uint8_t         data[];
} PlChunk;

typedef struct {
    PlChunk *chunks[PL_MAP_MAX_CHUNKS];
    uint8_t  n_chunks;
    uint8_t  cur;
} PlArena;

typedef struct {
    uint32_t key_loc;   /* chunk (8 bits) << 20 | offset (20 bits) */
    uint32_t key_lf;    /* length (20 bits) | fingerprint (12 bits) */
    uint64_t value;
} PlSlot;

/* The length and the fingerprint share one word: together they reject every
 * candidate that is not a match outright, BEFORE the probe touches the key
 * arena. Without the fingerprint a tag collision costs a dependent load
 * into the arena and a memcmp — which is exactly what a MISS-heavy workload
 * pays, and where the 32-byte Swiss baseline (which stores the full hash)
 * beat a 16-byte slot without one. 20 bits of length covers the 1 MB key
 * cap, so the fingerprint is free. */
#define PL_LF_LEN(lf) ((uint32_t)((lf) & 0xFFFFFu))
#define PL_LF_FP(lf)  ((uint16_t)((lf) >> 20))
#define PL_LF_MAKE(len, fp) \
    ((uint32_t)(((uint32_t)(len) & 0xFFFFFu) | ((uint32_t)(fp) << 20)))

/* Fingerprint bits are disjoint from the tag (top 7) and from the index
 * (the low bits of the hash, which the whole hash feeds). */
#define PL_HASH_FP(h) ((uint16_t)(((h) >> 41) & 0xFFFu))

typedef struct {
    uint8_t *ctrl;
    PlSlot  *slots;
    uint32_t M;
} PlTable;

typedef struct {
    PlTable *table;
    uint64_t seed;
    uint32_t n_entries;
    uint32_t n_tombs;
    PlArena  arena;
} PlMap;

/* ----------------------------------------------------------------------
 * probe machinery — the same shape as hybrid_intern's, kept separate so
 * this header is self-contained (the two tables are meant to be linkable
 * independently, and the pool's version carries tier/fingerprint tests
 * this one has no use for).
 * ---------------------------------------------------------------------- */

static inline uint32_t _pl_ctz32(uint32_t v) {
#if defined(__GNUC__) || defined(__clang__)
    return (uint32_t)__builtin_ctz(v);
#else
    uint32_t n = 0; while (!(v & 1u)) { v >>= 1; n++; } return n;
#endif
}

#if defined(__ARM_NEON) || defined(__aarch64__)
static inline uint32_t _pl_neon_mask16(uint8x16_t m) {
    uint8x16_t s = vshrq_n_u8(m, 7);
    uint64_t lo = vget_lane_u64(vreinterpret_u64_u8(vget_low_u8(s)), 0);
    uint64_t hi = vget_lane_u64(vreinterpret_u64_u8(vget_high_u8(s)), 0);
    lo = ((lo & 0x0101010101010101ULL) * 0x0102040810204080ULL) >> 56;
    hi = ((hi & 0x0101010101010101ULL) * 0x0102040810204080ULL) >> 56;
    return (uint32_t)lo | ((uint32_t)hi << 8);
}
#endif

/* Which slots in this group carry `tag`? */
static inline uint32_t _pl_match_mask(const uint8_t *c, uint8_t tag) {
#if defined(__AVX2__)
    __m256i v = _mm256_loadu_si256((const __m256i *)c);
    return (uint32_t)_mm256_movemask_epi8(_mm256_cmpeq_epi8(v, _mm256_set1_epi8((char)tag)));
#elif defined(__SSE2__)
    __m128i v = _mm_loadu_si128((const __m128i *)c);
    return (uint32_t)_mm_movemask_epi8(_mm_cmpeq_epi8(v, _mm_set1_epi8((char)tag)));
#elif defined(__ARM_NEON) || defined(__aarch64__)
    return _pl_neon_mask16(vceqq_u8(vld1q_u8(c), vdupq_n_u8(tag)));
#else
    uint32_t m = 0;
    for (uint32_t i = 0; i < PL_GROUP; i++) if (c[i] == tag) m |= 1u << i;
    return m;
#endif
}

/* Which slots in this group are still EMPTY? The chain ends at the first
 * one, so this is asked only after a group has failed to match. */
static inline uint32_t _pl_empty_mask(const uint8_t *c) {
#if defined(__AVX2__)
    __m256i v = _mm256_loadu_si256((const __m256i *)c);
    return (uint32_t)_mm256_movemask_epi8(_mm256_cmpeq_epi8(v, _mm256_setzero_si256()));
#elif defined(__SSE2__)
    __m128i v = _mm_loadu_si128((const __m128i *)c);
    return (uint32_t)_mm_movemask_epi8(_mm_cmpeq_epi8(v, _mm_setzero_si128()));
#elif defined(__ARM_NEON) || defined(__aarch64__)
    return _pl_neon_mask16(vceqq_u8(vld1q_u8(c), vdupq_n_u8(0)));
#else
    uint32_t e = 0;
    for (uint32_t i = 0; i < PL_GROUP; i++) if (c[i] == PL_CTRL_EMPTY) e |= 1u << i;
    return e;
#endif
}

static inline uint32_t _pl_deleted_mask(const uint8_t *c) {
#if defined(__AVX2__)
    __m256i v = _mm256_loadu_si256((const __m256i *)c);
    return (uint32_t)_mm256_movemask_epi8(_mm256_cmpeq_epi8(v, _mm256_set1_epi8((char)PL_CTRL_DELETED)));
#elif defined(__SSE2__)
    __m128i v = _mm_loadu_si128((const __m128i *)c);
    return (uint32_t)_mm_movemask_epi8(_mm_cmpeq_epi8(v, _mm_set1_epi8((char)PL_CTRL_DELETED)));
#elif defined(__ARM_NEON) || defined(__aarch64__)
    return _pl_neon_mask16(vceqq_u8(vld1q_u8(c), vdupq_n_u8((uint8_t)PL_CTRL_DELETED)));
#else
    uint32_t d = 0;
    for (uint32_t i = 0; i < PL_GROUP; i++) if (c[i] == PL_CTRL_DELETED) d |= 1u << i;
    return d;
#endif
}

/* The tag is the top 7 bits of the hash, skipping the two reserved values.
 * An empty slot's ctrl is 0, so a zero tag would make every empty slot look
 * like a candidate. */
static inline uint8_t _pl_tag(uint64_t h) {
    uint8_t t = (uint8_t)((h >> 57) & 0x7Fu);
    return t ? t : 1u;
}

#define PL_LOC_CHUNK(loc)  ((uint8_t)((loc) >> 20))
#define PL_LOC_OFFSET(loc) ((uint32_t)((loc) & 0xFFFFFu))
#define PL_LOC_MAKE(cid, off) \
    ((uint32_t)(((uint32_t)(cid) << 20) | ((off) & 0xFFFFFu)))

static inline const uint8_t *_pl_key_ptr(const PlMap *m, uint32_t loc) {
    return m->arena.chunks[PL_LOC_CHUNK(loc)]->data + PL_LOC_OFFSET(loc);
}

/* ----------------------------------------------------------------------
 * arena — append-only, retained until destroy. A grow never moves keys, so
 * a slot's `key_loc` stays valid for the life of the map.
 * ---------------------------------------------------------------------- */

static bool _pl_arena_alloc(PlMap *m, uint32_t len, uint32_t *loc_out) {
    if (len > PL_MAP_MAX_KEY) return false;
    uint32_t need = (len + 7u) & ~7u;
    if (!need) need = 8u;
    PlArena *a = &m->arena;
    PlChunk *c = a->chunks[a->cur];
    /* `bump` never exceeds `cap` (the reservation below keeps it inside), so
     * the remaining-room test needs no clamp of its own. */
    if (!c || c->bump > c->cap || need > c->cap - c->bump) {
        /* Append a chunk. The cap doubles to the size of the request, but a
         * key must fit ONE chunk because the slot names (chunk, offset). */
        if (a->n_chunks && a->n_chunks < PL_MAP_MAX_CHUNKS) {
            uint32_t cap = a->chunks[a->n_chunks - 1]->cap;
            uint64_t dbl = (uint64_t)cap * 2u;
            if (dbl > PL_MAP_CHUNK_MAX) dbl = PL_MAP_CHUNK_MAX;
            if (dbl < need) dbl = need;
            cap = (uint32_t)dbl;
            PlChunk *nc = (PlChunk *)malloc(sizeof(PlChunk) + cap);
            if (!nc) return false;
            nc->next = NULL; nc->cap = cap; nc->bump = 0;
            a->chunks[a->n_chunks++] = nc;
            a->cur = (uint8_t)(a->n_chunks - 1u);
            c = nc;
        } else {
            return false;   /* out of chunks, or no chunk yet */
        }
    }
    uint32_t off = c->bump;
    c->bump = off + need;
    *loc_out = PL_LOC_MAKE(a->cur, off);
    return true;
}

static void _pl_arena_free(PlArena *a) {
    for (uint8_t i = 0; i < a->n_chunks; i++) free(a->chunks[i]);
    a->n_chunks = 0;
    a->cur = 0;
}

/* ----------------------------------------------------------------------
 * table
 * ---------------------------------------------------------------------- */

/* h -> [0, m), uniformly: the 128-bit product's high half, which needs no
 * mask and therefore no power of two. */
static inline uint32_t _pl_mulhi(uint64_t h, uint32_t m) {
    return (uint32_t)(((unsigned __int128)h * (uint64_t)m) >> 64);
}

/* The rotation is load-bearing: _pl_mulhi(h, M) takes its bits from the TOP
 * of h, and _pl_tag() is the top 7 bits, so the bucket and the tag would be
 * the same bits — every key in a group would also carry the group's tag and
 * the tag check would stop rejecting anything. Rotating first puts the
 * bucket in the middle bits and keeps it independent of the fingerprint. */
static inline uint32_t _pl_home(uint64_t h, uint32_t m) {
    return _pl_mulhi((h << 32) | (h >> 32), m);
}

/* Slots to allocate for `keys` live entries at 8/5 (0.625 load), rounded up
 * to a whole group. The ratio is exact rather than a power of two: m/n is
 * the bitmap's cost, so rounding 1M keys up to 2M slots would spend 2 bits
 * per key where 1.6 is enough. */
static inline uint32_t _pl_cap_for(uint64_t keys) {
    uint64_t want = keys * PL_TABLE_SLACK_NUM / PL_TABLE_SLACK_DEN;
    uint64_t m = (want + PL_GROUP - 1u) / PL_GROUP * PL_GROUP;
    if (m < PL_GROUP) m = PL_GROUP;
    if (m > PL_MAP_MAX_SLOTS) m = PL_MAP_MAX_SLOTS;
    return (uint32_t)m;
}

static PlTable *_pl_table_new(uint32_t M) {
    size_t ctrl_bytes = ((size_t)M + 63u) & ~(size_t)63u;
    size_t slot_bytes = ((size_t)M * sizeof(PlSlot) + 63u) & ~(size_t)63u;
    PlTable *t = (PlTable *)calloc(1, sizeof(PlTable));
    if (!t) return NULL;
    t->ctrl  = (uint8_t *)aligned_alloc(64, ctrl_bytes);
    t->slots = (PlSlot *)aligned_alloc(64, slot_bytes);
    if (!t->ctrl || !t->slots) { free(t->ctrl); free(t->slots); free(t); return NULL; }
    t->M = M;
    memset(t->ctrl, 0, ctrl_bytes);
    return t;
}

static void _pl_table_free(PlTable *t) {
    if (!t) return;
    free(t->ctrl); free(t->slots); free(t);
}

/* One probe. Returns the matching slot, or the slot a new key should take.
 *
 * `want_insert` picks the variant: a get never looks for a tombstone, so
 * the tombstone scan stays off the read path. */
typedef struct {
    uint32_t slot;    /* match, or UINT32_MAX */
    uint32_t insert;  /* slot to claim, or UINT32_MAX */
} PlScan;

static PlScan _pl_scan(const PlMap *m, const PlTable *t, uint64_t h,
                       const char *key, uint32_t klen, int want_insert) {
    PlScan out = { UINT32_MAX, UINT32_MAX };
    const uint8_t *ctrl = t->ctrl;
    const PlSlot  *slots = t->slots;
    const uint32_t M = t->M;
    const uint32_t home = _pl_home(h, M);
    const uint8_t  tag = _pl_tag(h);
    const uint16_t fp = PL_HASH_FP(h);
    const uint32_t gmask = PL_GROUP - 1;
    const uint32_t groups = M / PL_GROUP;
    uint32_t group = home & ~gmask;
    uint32_t first_del = UINT32_MAX;

    for (uint32_t g = 0; g < groups; g++) {
        uint32_t mm = _pl_match_mask(ctrl + group, tag);
        if (g == 0 && (home & gmask))
            mm &= ~((1u << (home & gmask)) - 1u);   /* slots before home are another chain's */
        while (mm) {
            uint32_t i = _pl_ctz32(mm);
            mm &= mm - 1u;
            const PlSlot *s = &slots[group + i];
            const uint32_t lf = s->key_lf;
            if (PL_LF_LEN(lf) != klen || PL_LF_FP(lf) != fp) continue;
            if (memcmp(_pl_key_ptr(m, s->key_loc), key, klen) != 0) continue;
            out.slot = group + i;
            return out;
        }
        uint32_t em = _pl_empty_mask(ctrl + group);
        if (g == 0 && (home & gmask))
            em &= ~((1u << (home & gmask)) - 1u);
        if (want_insert && first_del == UINT32_MAX) {
            uint32_t dm = _pl_deleted_mask(ctrl + group);
            if (g == 0 && (home & gmask))
                dm &= ~((1u << (home & gmask)) - 1u);
            if (dm) first_del = group + _pl_ctz32(dm);
        }
        if (em) {
            if (want_insert)
                out.insert = (first_del != UINT32_MAX) ? first_del : (group + _pl_ctz32(em));
            return out;
        }
        group += PL_GROUP;
        if (group >= M) group = 0;
    }
    if (want_insert) out.insert = first_del;   /* walked it all: a tombstone, or none */
    return out;
}

/* Grow to 2M and re-place the live entries. The tombstones are not copied,
 * so a grow is also the compaction — and because a slot names its key by an
 * ARENA COORDINATE, the keys themselves do not move. */
static bool _pl_grow(PlMap *m) {
    const PlTable *old = m->table;
    if (old->M >= PL_MAP_MAX_SLOTS) return false;
    uint32_t M2 = old->M * 2u;
    if (M2 > PL_MAP_MAX_SLOTS) M2 = PL_MAP_MAX_SLOTS;
    PlTable *nt = _pl_table_new(M2);
    if (!nt) return false;

    for (uint32_t i = 0; i < old->M; i++) {
        if (old->ctrl[i] == PL_CTRL_EMPTY || old->ctrl[i] == PL_CTRL_DELETED) continue;
        const PlSlot s = old->slots[i];
        const char *kb = (const char *)_pl_key_ptr(m, s.key_loc);
        uint64_t h = plumshash(kb, PL_LF_LEN(s.key_lf), m->seed);
        /* The new table is empty, so the probe compares only against the
         * entries this rehash has already placed — it needs their BYTES,
         * not just the tag and the length. */
        PlScan sc = _pl_scan(m, nt, h, kb, PL_LF_LEN(s.key_lf), 1);
        if (sc.insert == UINT32_MAX) { _pl_table_free(nt); return false; }
        nt->ctrl[sc.insert] = _pl_tag(h);
        nt->slots[sc.insert] = s;
    }
    _pl_table_free(m->table);
    m->table = nt;
    m->n_tombs = 0;
    return true;
}

/* ----------------------------------------------------------------------
 * API
 * ---------------------------------------------------------------------- */

static PlMap *pl_map_new(uint32_t expected) {
    if (expected < 16) expected = 16;
    /* 3/4 load: one slot per (estimate * 4/3), rounded to a group. */
    const uint32_t M = _pl_cap_for(expected);

    PlMap *m = (PlMap *)calloc(1, sizeof(PlMap));
    if (!m) return NULL;
    m->table = _pl_table_new(M);
    if (!m->table) { free(m); return NULL; }
    /* A per-map seed keeps two processes (or two maps) from building the
     * same probe order for the same key set. */
    uint64_t s = (uint64_t)(uintptr_t)m ^ ((uint64_t)0x2545F4914F6CDD1DULL);
    m->seed = plumshash((const char *)&s, sizeof s, 0x9E3779B97F4A7C15ULL);

    uint32_t cap = (uint32_t)expected * 32u;
    if (cap < 4096u) cap = 4096u;
    if (cap > PL_MAP_CHUNK_MAX) cap = PL_MAP_CHUNK_MAX;
    PlChunk *c = (PlChunk *)malloc(sizeof(PlChunk) + cap);
    if (!c) { _pl_table_free(m->table); free(m); return NULL; }
    c->next = NULL; c->cap = cap; c->bump = 0;
    m->arena.chunks[0] = c;
    m->arena.n_chunks = 1;
    m->arena.cur = 0;
    return m;
}

__attribute__((unused)) static void pl_map_free(PlMap *m) {
    if (!m) return;
    _pl_table_free(m->table);
    _pl_arena_free(&m->arena);
    free(m);
}

__attribute__((unused)) static uint32_t pl_map_size(const PlMap *m) { return m ? m->n_entries : 0; }

/* put: returns false only when the key could not be stored (out of memory,
 * a key over 1 MB, or `m` NULL). `old`, when non-NULL, receives the value
 * the key had before — which makes put a get-and-set in one probe. */
__attribute__((unused)) static bool pl_map_put(PlMap *m, const char *key, uint32_t klen, uint64_t value,
                       uint64_t *old) {
    if (!m || (!key && klen) || klen > PL_MAP_MAX_KEY) return false;
    uint64_t h = plumshash(key, klen, m->seed);
    PlScan sc = _pl_scan(m, m->table, h, key, klen, 1);
    if (sc.slot != UINT32_MAX) {
        if (old) *old = m->table->slots[sc.slot].value;
        m->table->slots[sc.slot].value = value;
        return true;
    }
    if (sc.insert == UINT32_MAX) {
        if (!_pl_grow(m)) return false;
        sc = _pl_scan(m, m->table, h, key, klen, 1);
        if (sc.slot != UINT32_MAX) {
            if (old) *old = m->table->slots[sc.slot].value;
            m->table->slots[sc.slot].value = value;
            return true;
        }
        if (sc.insert == UINT32_MAX) return false;
    }

    /* A new key: copy it, then claim the slot. The ctrl byte is written
     * LAST, exactly as the pool publishes: a reader that is allowed to
     * observe this slot must see the copy and the coordinates before it
     * sees an occupied ctrl. (The map is documented single-threaded, but
     * computing the slot fields first costs nothing and removes the one
     * ordering rule a lock-free reader would need.) */
    uint32_t loc = 0;
    if (!_pl_arena_alloc(m, klen, &loc)) return false;
    if (klen) memcpy(m->arena.chunks[PL_LOC_CHUNK(loc)]->data + PL_LOC_OFFSET(loc), key, klen);

    if (old) *old = 0;
    uint8_t was = m->table->ctrl[sc.insert];
    m->table->slots[sc.insert].key_loc = loc;
    m->table->slots[sc.insert].key_lf = PL_LF_MAKE(klen, PL_HASH_FP(h));
    m->table->slots[sc.insert].value = value;
    m->table->ctrl[sc.insert] = _pl_tag(h);
    if (was == PL_CTRL_DELETED) {
        if (m->n_tombs) m->n_tombs--;
    }
    m->n_entries++;

    uint64_t load = (uint64_t)(m->n_entries + m->n_tombs) * PL_LOAD_DEN;
    if (load >= (uint64_t)m->table->M * PL_LOAD_NUM)
        (void)_pl_grow(m);
    return true;
}

__attribute__((unused)) static bool pl_map_get(const PlMap *m, const char *key, uint32_t klen, uint64_t *out) {
    if (!m || (!key && klen)) return false;
    uint64_t h = plumshash(key, klen, m->seed);
    PlScan sc = _pl_scan(m, m->table, h, key, klen, 0);
    if (sc.slot == UINT32_MAX) return false;
    if (out) *out = m->table->slots[sc.slot].value;
    return true;
}

/* Batch lookup: hash PL_MAP_BATCH keys, prefetch the ctrl group each one
 * lands in, then resolve them all. A single get is one dependent DRAM read
 * that nothing can overlap; K gets are K of those in flight, so the same
 * table is read at half the per-key cost once the caller has a key SET (a
 * dictionary pass, an index build, a scan filter) rather than one key at a
 * time. Not a different code path — every key still goes through _pl_scan;
 * the prefetch only means the ctrl line is already there when it does.
 *
 * Measured at n=1M, 16-byte keys, shuffled order: 81.7 ns/lookup scalar,
 * 42.6 ns/lookup at K=8.
 *
 * `vals[i]` is written only for a found key; `out[i]` (when non-NULL)
 * receives 1/0 so a caller can tell "absent" from "value 0". Returns the
 * number of keys found. */
#define PL_MAP_BATCH 8u
__attribute__((unused)) static size_t pl_map_get_batch(const PlMap *m,
                               const char *const *keys, const uint32_t *klens,
                               uint64_t *vals, uint8_t *out, size_t n) {
    if (!m || !keys || !klens) return 0;
    size_t found = 0;
    for (size_t base = 0; base < n; base += PL_MAP_BATCH) {
        const size_t lim = n - base < PL_MAP_BATCH ? n - base : PL_MAP_BATCH;
        uint64_t h[PL_MAP_BATCH];
        for (size_t j = 0; j < lim; j++) {
            h[j] = plumshash(keys[base + j], klens[base + j], m->seed);
            const uint32_t home = _pl_home(h[j], m->table->M);
            __builtin_prefetch(&m->table->ctrl[home & ~(PL_GROUP - 1u)], 0, 3);
        }
        for (size_t j = 0; j < lim; j++) {
            const size_t i = base + j;
            const PlScan sc = _pl_scan(m, m->table, h[j], keys[i], klens[i], 0);
            const int hit = sc.slot != UINT32_MAX;
            if (hit) {
                if (vals) vals[i] = m->table->slots[sc.slot].value;
                found++;
            }
            if (out) out[i] = (uint8_t)hit;
        }
    }
    return found;
}

__attribute__((unused)) static bool pl_map_del(PlMap *m, const char *key, uint32_t klen, uint64_t *old) {
    if (!m || (!key && klen)) return false;
    uint64_t h = plumshash(key, klen, m->seed);
    PlScan sc = _pl_scan(m, m->table, h, key, klen, 0);
    if (sc.slot == UINT32_MAX) return false;
    if (old) *old = m->table->slots[sc.slot].value;
    m->table->ctrl[sc.slot] = PL_CTRL_DELETED;
    m->n_entries--;
    m->n_tombs++;
    /* A map that is mostly tombstones pays a full probe for nothing: grow
     * (which rehashes live entries only) when they outnumber the live ones
     * and the table is small enough that a rewrite is cheap. */
    if (m->n_tombs > 64u && m->n_tombs > m->n_entries)
        (void)_pl_grow(m);
    return true;
}

/* Iteration: table order, which is neither insertion nor hash order — but
 * it is stable while the map is not modified, and it touches only the ctrl
 * array to skip gaps. */
typedef struct {
    const PlMap *m;
    uint32_t     i;
} PlMapIter;

__attribute__((unused)) static bool pl_map_next(PlMapIter *it, const char **key, uint32_t *klen,
                        uint64_t *value) {
    if (!it || !it->m) return false;
    const PlTable *t = it->m->table;
    for (; it->i < t->M; it->i++) {
        uint8_t c = t->ctrl[it->i];
        if (c == PL_CTRL_EMPTY || c == PL_CTRL_DELETED) continue;
        const PlSlot *s = &t->slots[it->i];
        it->i++;
        if (key)   *key = (const char *)_pl_key_ptr(it->m, s->key_loc);
        if (klen)  *klen = PL_LF_LEN(s->key_lf);
        if (value) *value = s->value;
        return true;
    }
    return false;
}

/* Diagnostics: the numbers a benchmark or a test wants to assert on. */
typedef struct {
    uint32_t entries;
    uint32_t tombstones;
    uint32_t slots;
    uint32_t chunks;
    uint64_t arena_bytes;   /* high-water mark of the key arena */
} PlMapStats;

__attribute__((unused)) static PlMapStats pl_map_stats(const PlMap *m) {
    PlMapStats st = {0};
    if (!m) return st;
    st.entries    = m->n_entries;
    st.tombstones = m->n_tombs;
    st.slots      = m->table->M;
    st.chunks     = m->arena.n_chunks;
    for (uint8_t i = 0; i < m->arena.n_chunks; i++)
        st.arena_bytes += m->arena.chunks[i]->bump;
    return st;
}

#ifdef __cplusplus
}
#endif

#endif /* PLUMMAP_H */
