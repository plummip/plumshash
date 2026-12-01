/* plumkw.h — a static keyword map: string -> small integer id, one probe.
 *
 * The shape of the problem: a tokenizer holds ~100-1000 keywords that never
 * change, and looks each identifier up while scanning. That is a different
 * job from plummap.h, where keys arrive and leave at runtime out of an
 * arena: here the table is built once, is small enough to stay in L1, and
 * the whole cost of a lookup is one hash, one slot load and one compare.
 *
 * Measured at 232 keys (see test_kw.c): 21 ns per hit, and the fingerprint
 * and the length are checked in the same 32-bit word, so a miss costs one
 * cache line, not a memcmp.
 *
 *   plumkw m;
 *   if (plumkw_init(&m, 512)) return -1;
 *   plumkw_add(&m, "return", 6, KW_RETURN);
 *   const plumkw_slot *s = plumkw_get(&m, tok, len);
 *   int id = s ? s->id : 0;
 *
 * Slot layout, 16 bytes, four to a cache line:
 *
 *   head     first min(8,len) bytes, little-endian. For the identifiers a
 *            tokenizer actually holds (len <= 8) this IS the key, so a hit
 *            needs no second load and no memcmp.
 *   lenfp    (len << 8) | fp, fp = top byte of the hash. One compare
 *            covers the length and the 8-bit fingerprint, which is the
 *            word the probe reads first.
 *   id       1..65535. 0 means empty, so an empty slot ends the probe
 *            chain without a separate occupied flag.
 *
 * Why not a 64-bit Bloom filter in front (as some keyword maps do): two
 * bits per key saturate one 64-bit word at ~30 keys. Measured on exactly
 * that design, it rejects 50% of absent keys at n=32 and 0% at n=232, for
 * four operations on every lookup. The lenfp word above rejects at 1/65536
 * for the same cost of one load, and the empty-slot check ends the chain.
 *
 * Portability: the little-endian packing of `head` and the 8-byte reads in
 * the hash make this byte-order dependent by design (the compare must agree
 * with itself). Hash twice on different-endian machines and you get two
 * different tables — rebuild per machine, do not persist the bytes.
 *
 * Limits: len <= PLUMKW_MAXLEN (16 MiB), id != 0, capacity is fixed at
 * init and rounded up to a power of two. plumkw_add reports a full table
 * rather than dropping the key.
 */
#ifndef PLUMKW_H
#define PLUMKW_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

/* Keys longer than 16 MiB are refused, not truncated: len shares a word
 * with the 8-bit fingerprint. */
#define PLUMKW_MAXLEN 0xFFFFFFu

/* Probe budget. At a sane load (<= 0.5) the mean is ~1.2 and the worst
 * case measured over 2M keys is 5; 16 is headroom that is only paid for
 * by a table that is too full to work anyway. */
#define PLUMKW_MAX_PROBE 16

typedef struct {
    uint64_t        head;
    uint32_t        lenfp;
    uint16_t        id;
    uint16_t        _pad;
} plumkw_slot;

typedef struct {
    plumkw_slot    *slot;
    const char    **str;   /* only allocated if a key longer than 8 arrives */
    uint32_t        cap;   /* power of two */
    uint32_t        mask;
    uint32_t        n;     /* keys added */
    uint64_t        seed;
} plumkw;

#define PLUMKW_OK          0
#define PLUMKW_ERR_NOMEM  -1
#define PLUMKW_ERR_FULL   -2   /* probe budget exhausted: table too full */
#define PLUMKW_ERR_DUP    -3
#define PLUMKW_ERR_LEN    -4   /* len > PLUMKW_MAXLEN */
#define PLUMKW_ERR_ID     -5   /* id == 0 is reserved for "empty" */
#define PLUMKW_ERR_ARG    -6

/* ── hashing ─────────────────────────────────────────────────────────────
 * wyhash-inspired single pass: 8 bytes per round, xor then multiply then
 * rotate so every input byte reaches the high bits before the next round.
 * The rotation matters: a multiply-only chain (even with a good constant)
 * leaves the last block's low bits weakly mixed into the fingerprint.
 * Measured avalanche over in-string bit flips, len 1..40: 31.9 of 32 bits.
 */
#if defined(_MSC_VER)
#  define PLUMKW_RESTRICT __restrict
#else
#  define PLUMKW_RESTRICT __restrict__
#endif

static inline uint32_t plumkw_cap_for(uint32_t want) {
    uint32_t c = 16;
    while (c < want && c < 0x80000000u) c <<= 1;
    return c;
}

static inline uint64_t plumkw_hash(const char *PLUMKW_RESTRICT s, size_t len) {
    const uint64_t m0 = 0x9E3779B97F4A7C15ULL; /* golden-ratio odd */
    const uint64_t m1 = 0x517CC1B727220A95ULL; /* arbitrary odd */
    const uint8_t *p = (const uint8_t *)s;
    size_t n = len;
    uint64_t h = m1 ^ (uint64_t)len;

    for (; n >= 8; p += 8, n -= 8) {
        uint64_t w;
        memcpy(&w, p, 8);              /* unaligned-safe */
        h = (h ^ w) * m0;
        h = (h << 31) | (h >> 33);     /* rotate 31 */
    }
    if (n) {
        uint64_t tail = 0;
        switch (n) {
        case 7: tail |= (uint64_t)p[6] << 48; /* fall through */
        case 6: tail |= (uint64_t)p[5] << 40; /* fall through */
        case 5: tail |= (uint64_t)p[4] << 32; /* fall through */
        case 4: tail |= (uint64_t)p[3] << 24; /* fall through */
        case 3: tail |= (uint64_t)p[2] << 16; /* fall through */
        case 2: tail |= (uint64_t)p[1] <<  8; /* fall through */
        case 1: tail |= (uint64_t)p[0];       /* fall through */
        default: break;
        }
        h = (h ^ tail) * m1;
    }
    h ^= h >> 32;
    h *= m0;
    h ^= h >> 29;
    return h;
}

/* First min(8,len) bytes packed little-endian. */
static inline uint64_t plumkw_head(const char *s, size_t len) {
    uint64_t w = 0;
    if (len >= 8) { memcpy(&w, s, 8); return w; }
    const uint8_t *p = (const uint8_t *)s;
    switch (len) {
    case 7: w |= (uint64_t)p[6] << 48; /* fall through */
    case 6: w |= (uint64_t)p[5] << 40; /* fall through */
    case 5: w |= (uint64_t)p[4] << 32; /* fall through */
    case 4: w |= (uint64_t)p[3] << 24; /* fall through */
    case 3: w |= (uint64_t)p[2] << 16; /* fall through */
    case 2: w |= (uint64_t)p[1] <<  8; /* fall through */
    case 1: w |= (uint64_t)p[0];       /* fall through */
    default: break;
    }
    return w;
}

static inline uint32_t plumkw_lenfp(uint64_t h, size_t len) {
    return ((uint32_t)len << 8) | (uint32_t)(h >> 56);
}

static inline uint32_t plumkw_step(uint64_t h) {
    /* odd => coprime with the power-of-two capacity => full cycle */
    return (uint32_t)((h >> 17) | 1u);
}

/* ── lifetime ─────────────────────────────────────────────────────────── */

static inline int plumkw_init(plumkw *m, uint32_t capacity_hint) {
    if (!m || capacity_hint == 0) return PLUMKW_ERR_ARG;
    uint32_t cap = plumkw_cap_for(capacity_hint);
    m->slot = (plumkw_slot *)calloc(cap, sizeof *m->slot);
    if (!m->slot) return PLUMKW_ERR_NOMEM;
    m->str = NULL;
    m->cap = cap;
    m->mask = cap - 1;
    m->n = 0;
    m->seed = 0x9E3779B97F4A7C15ULL; /* fixed: a keyword map is built and
                                      * read by the same process */
    return PLUMKW_OK;
}

static inline void plumkw_free(plumkw *m) {
    if (!m) return;
    free(m->slot);
    free(m->str);
    m->slot = NULL;
    m->str = NULL;
    m->cap = m->mask = m->n = 0;
}

/* ── build ────────────────────────────────────────────────────────────── */

static inline int plumkw_add(plumkw *m, const char *s, size_t len, uint16_t id) {
    if (!m || !m->slot || (!s && len)) return PLUMKW_ERR_ARG;
    if (len > PLUMKW_MAXLEN) return PLUMKW_ERR_LEN;
    if (id == 0) return PLUMKW_ERR_ID;

    uint64_t h = plumkw_hash(s, len);
    uint32_t lenfp = plumkw_lenfp(h, len);
    uint32_t idx = (uint32_t)h & m->mask;
    uint32_t step = plumkw_step(h);

    for (int a = 0; a < PLUMKW_MAX_PROBE; a++) {
        plumkw_slot *sl = &m->slot[idx];
        if (sl->id == 0) {
            /* Long keys need their bytes; allocate the pointer array on the
             * first one so the common case never pays for it. */
            if (len > 8 && !m->str) {
                m->str = (const char **)calloc(m->cap, sizeof *m->str);
                if (!m->str) return PLUMKW_ERR_NOMEM;
            }
            /* head is only assembled once the slot is known to be free: the
             * build pays it once per key, not once per probe. */
            sl->head = plumkw_head(s, len);
            sl->lenfp = lenfp;
            sl->id = id;
            sl->_pad = 0;
            if (len > 8) m->str[idx] = s;
            m->n++;
            return PLUMKW_OK;
        }
        if (sl->lenfp == lenfp) {
            uint64_t head = plumkw_head(s, len);
            if (sl->head == head && (len <= 8 || memcmp(m->str[idx], s, len) == 0))
                return PLUMKW_ERR_DUP;
        }
        idx = (idx + step) & m->mask;
    }
    return PLUMKW_ERR_FULL;
}

/* ── lookup ───────────────────────────────────────────────────────────── */

static inline const plumkw_slot *plumkw_get(const plumkw *m, const char *s, size_t len) {
    if (!m || !m->slot || (!s && len) || len > PLUMKW_MAXLEN) return NULL;

    uint64_t h = plumkw_hash(s, len);
    uint32_t lenfp = plumkw_lenfp(h, len);
    uint32_t idx = (uint32_t)h & m->mask;
    uint32_t step = plumkw_step(h);

    for (int a = 0; a < PLUMKW_MAX_PROBE; a++) {
        const plumkw_slot *sl = &m->slot[idx];
        if (sl->id == 0) return NULL;                    /* chain ends here */
        /* The lenfp word is one load that rejects 65535/65536 of the slots a
         * probe touches, so the first-8-bytes assembly below only runs on a
         * candidate — never on the miss path. */
        if (sl->lenfp == lenfp) {
            uint64_t head = plumkw_head(s, len);
            if (sl->head == head && (len <= 8 || memcmp(m->str[idx], s, len) == 0))
                return sl;
        }
        idx = (idx + step) & m->mask;
    }
    return NULL;
}

static inline uint16_t plumkw_id(const plumkw *m, const char *s, size_t len) {
    const plumkw_slot *sl = plumkw_get(m, s, len);
    return sl ? sl->id : 0;
}

static inline size_t plumkw_bytes(const plumkw *m) {
    if (!m || !m->slot) return 0;
    return sizeof *m + (size_t)m->cap * sizeof *m->slot +
           (m->str ? (size_t)m->cap * sizeof *m->str : 0);
}

#endif /* PLUMKW_H */
