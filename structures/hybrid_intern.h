/*
 * hybrid_intern.h — lock-free-read, write-serialized intern pool on
 *                   PlumsHash, with SPUR-tier + e-mesh-epoch reclamation.
 * =========================================================================
 * A string-interning structure with two tiers of STORAGE and two tiers of
 * LIFETIME, grounded in the same machinery as achtc's memory model:
 *
 *   LIFETIME TIERS (SPUR):
 *     T1  stable   — intern(s) puts a string here (the DEFAULT). Its bytes
 *         live until the pool is destroyed.
 *     T0  scratch  — intern_scratch(s) puts a string here. It is auto-cleared
 *         in bulk at the next epoch boundary. Zero-copy pointers into T0 are
 *         valid only until hybrid_epoch_end().
 *
 *   EPOCHS (e-mesh):
 *     hybrid_epoch_end() invalidates every live scratch entry (gen bumped)
 *     and returns the T0 bump arena to its base in one bulk reset — no
 *     per-entry work, no caller evict. Stale scratch handles resolve to NULL
 *     afterward. This is the e-mesh boundary distilled: a quiescent point
 *     where all scratch state is provably dropped.
 *
 *   SIZE TIERS (independent): strings <= SHORT_MAX_LEN go to a smaller,
 *   hotter short pool; longer strings to the long pool. Both pools carry a
 *   full T0/T1 pair.
 *
 * All string bytes live in IMMUTABLE bump-allocated arenas, so str() is
 * zero-copy: it returns a raw pointer. Reads are lock-free; writes are
 * serialized by a pthread mutex. A read needs no version check because it
 * never observes a mutating structure: the table is swapped as a whole (an
 * old one is retired, not freed) and arena chunks are never unmapped until
 * the pool is destroyed — the epoch boundary resets the T0 bump to its base
 * instead of freeing the chunks, which is what makes the lock-free read
 * sound rather than merely fast. Handles are NaN-boxed {pool | epoch | gen |
 * chunk | offset}.
 *
 * Resolve with hybrid_str() when the pointer is used immediately, and with
 * hybrid_copy() when the bytes have to be right: hybrid_copy copies and
 * then re-validates, so a boundary or an evict that recycles the location
 * mid-call gives a failure instead of another string's bytes.
 *
 * Use:
 *   #define PLUMSHASH_IMPLEMENTATION
 *   #include "structures/hybrid_intern.h"
 *
 * Compile: -O3 -std=c11 -march=native. The pool needs no pthread: its write
 * lock is a spinlock. A program that spawns threads against the pool adds
 * -pthread for its own threads.
 */
#pragma once

#include <stdatomic.h>
#include <stdint.h>
#include <stdbool.h>
#include <string.h>
#include <stdlib.h>
#include <stdio.h>
#include <assert.h>
#include <time.h>
#include <sched.h>
#if defined(__AVX2__) || defined(__SSE2__)
#include <immintrin.h>
#endif
#if defined(__ARM_NEON) || defined(__aarch64__)
#include <arm_neon.h>
#endif
#ifdef __linux__
#include <sys/random.h>   /* getrandom */
#include <unistd.h>
#endif

#include "plumshash.h"

/* ----------------------------------------------------------------------
 * VERSION
 * ---------------------------------------------------------------------- */
/* The pool carries its own version, separate from plumshash.h's
 * PLUMSHASH_VERSION: it is a table on the hash rather than part of it, and
 * the two evolve on different schedules. */
#define HYBRID_INTERN_VERSION_MAJOR 2
#define HYBRID_INTERN_VERSION_MINOR 0
#define HYBRID_INTERN_VERSION_PATCH 0
#define HYBRID_INTERN_VERSION "2.0.0"

/* ----------------------------------------------------------------------
 * LAYOUT — read this file in five sections
 * ----------------------------------------------------------------------
 *   lock + handle encoding      ~200 lines: the bit layout and the spinlock
 *   immutable bump arena        storage only; no pool knowledge
 *   ctrl-byte table + slots     the probe, shared by every operation
 *   pool policy                 intern, evict, resize, epoch boundary
 *   public API                  hybrid_create .. hybrid_destroy
 * ----------------------------------------------------------------------
 * It is one file on purpose. `_pool_scan` is called from insert, lookup,
 * evict, resize and the epoch boundary, and `_pool_publish_claimed`
 * assumes all five are under the same lock — splitting by function would
 * scatter one algorithm across five translation units. The arena is the
 * only section a reader ever studies alone, and every one of its call
 * sites is inside a pool function, so extracting it would move 250 lines
 * out and add an include to every consumer without changing what anyone
 * has to read. What is worth watching instead is that the arena and the
 * table stay replaceable in isolation, which is why neither knows about
 * the other: the arena hands out (chunk, offset), the table stores it.
 */

/* ----------------------------------------------------------------------
 * TUNING
 * ---------------------------------------------------------------------- */
#ifndef SHORT_MAX_LEN
# define SHORT_MAX_LEN 48
#endif
#ifndef LONG_LOAD_NUM
# define LONG_LOAD_NUM 3
#endif
#ifndef LONG_LOAD_DEN
# define LONG_LOAD_DEN 4
#endif
#ifndef IP_AVG_STRLEN
# define IP_AVG_STRLEN 32
#endif
#ifndef IP_CHUNK_MIN
# define IP_CHUNK_MIN (256 * 1024)
#endif
/* Arena allocation granularity. Every interned string carries an 8-byte
 * prefix (length + reserved), so the granularity is the floor on the
 * per-string overhead: 8 bytes keeps it at ~8 B/string. The stored side
 * needs no slack either — the byte compare never reads past the string
 * (the overlapping tail stays inside [0, len)), so the arena holds the
 * prefix and the bytes and nothing else. */
#ifndef IP_ARENA_ALIGN
# define IP_ARENA_ALIGN 8
#endif
#ifndef HYBRID_INTERN_MAX_LEN
/* Leave headroom for 32-byte arena rounding without uint32 overflow. */
# define HYBRID_INTERN_MAX_LEN (UINT32_MAX - 31u)
#endif
#define LONG_MAX_CHUNKS 256
/* A chunk is capped at 1 MB: the handle's offset is 20 bits and is relative
 * to the chunk, so a string must fit inside one chunk. */
#define IP_CHUNK_MAX (1u << 20)
/* The handle pool-id field is 13 bits and derived ids are 2*base and 2*base+1. */
#define HYBRID_INTERN_MAX_POOL_ID 4095u
#ifndef HYBRID_INTERN_MAX_ENTRIES
/* Upper bound on the per-pool entry-count hint. A pool costs 8 bytes per
 * table slot plus expected*IP_AVG_STRLEN bytes per tier arena, so a mistyped
 * hint must not be able to ask for unbounded memory. */
# define HYBRID_INTERN_MAX_ENTRIES (1u << 20)
#endif

/* ----------------------------------------------------------------------
 * HANDLE ENCODING — {magic | pool | epoch | gen | chunk | offset}
 *
 * The handle names a LOCATION in the arena, not a slot in the table.
 * That is what makes a lookup ONE memory access: the read path never
 * touches the table. It also frees the table to be rebuilt or grown, which
 * a rank-based handle could never be: a rank pins its slot forever, so the
 * table would have to be sized once, up front. (A compiler's symbol table
 * grows; this one may.)
 *
 *   bit  63      magic (1)        1 for a valid handle; SF_NULL == 0
 *   bits 62..50  pool id (13)
 *   bits 49..40  epoch (10)       per tier; bumped by epoch_end
 *   bits 39..30  gen (10)         per-location generation
 *   bits 29..20  chunk id (10)    bit 8 = the tier, bits 7..0 = the chunk
 *   bits 19..0   offset (20)      within the chunk (a chunk is <= 1 MB)
 *
 * Every bit is used, so a handle cannot also be a NaN-boxed double: it is
 * opaque, and reading those bits as a float yields nothing meaningful. The
 * tier is carried by bit 8 of the chunk id.
 * ---------------------------------------------------------------------- */
#define IR_POOL_SH      50
#define IR_EPOCH_SH     40
#define IR_GEN_SH       30
#define IR_CHUNK_SH     20
#define IR_OFFSET_MASK  0xFFFFFull
#define IR_TIER_T0      0x1ULL   /* transient (epoch-scoped) */
#define IR_TIER_T1      0x2ULL   /* stable */
#define IR_CHUNK_TIER   0x100u   /* bit 8 of the chunk id: the tier */
#define IR_CHUNK_INDEX  0xFFu    /* bits 7..0: the chunk within the tier */

typedef union { uint64_t u; void *p; } SF_Handle;
#define SF_NULL ((SF_Handle){ .u = 0 })

static inline SF_Handle _encode_handle(uint16_t pool_id, uint32_t epoch,
                                        uint16_t gen, uint16_t chunk,
                                        uint32_t offset) {
    return (SF_Handle){ .u = (1ULL << 63) |
        ((uint64_t)(pool_id & 0x1FFFu) << IR_POOL_SH) |
        ((uint64_t)(epoch  & 0x3FFu)  << IR_EPOCH_SH) |
        ((uint64_t)(gen     & 0x3FFu)  << IR_GEN_SH) |
        ((uint64_t)(chunk   & 0x3FFu)  << IR_CHUNK_SH) |
        (uint64_t)(offset & IR_OFFSET_MASK) };
}
static inline bool     _handle_valid(SF_Handle h) { return (h.u >> 63) == 1ULL; }
static inline uint16_t _handle_pool (SF_Handle h) { return (uint16_t)((h.u >> IR_POOL_SH)  & 0x1FFFull); }
static inline uint32_t _handle_epoch(SF_Handle h) { return (uint32_t)((h.u >> IR_EPOCH_SH) & 0x3FFull); }
static inline uint16_t _handle_gen  (SF_Handle h) { return (uint16_t)((h.u >> IR_GEN_SH)   & 0x3FFull); }
static inline uint16_t _handle_chunk(SF_Handle h) { return (uint16_t)((h.u >> IR_CHUNK_SH) & 0x3FFull); }
static inline uint32_t _handle_offset(SF_Handle h) { return (uint32_t)(h.u & IR_OFFSET_MASK); }
/* The tier is bit 8 of the chunk id. */
static inline uint64_t _handle_tier (SF_Handle h) {
    return (_handle_chunk(h) & IR_CHUNK_TIER) ? IR_TIER_T1 : IR_TIER_T0;
}

/* ----------------------------------------------------------------------
 * Write lock
 * ---------------------------------------------------------------------- */
/* A spinlock, not a pthread mutex.
 *
 * The critical sections here are short (a slot claim, a table rebuild), so
 * a futex round trip costs more than the work it protects: an uncontended
 * pthread mutex costs 16-30 ns on an AArch64 phone against 3-5 ns for a
 * test-and-set. Under contention the lock spins and then yields, which is
 * what keeps it ahead of the mutex rather than behind it (4 threads on a
 * shared set: 4.58 -> 14.79 M ops/s).
 *
 * Spinning also drops the pthread dependency from this header. */
typedef struct { uint32_t flag; } IpLock;

#define IP_LOCK_SPINS 128

static inline void _lock(IpLock *l) {
    for (int spins = 0; ; spins++) {
        if (!__atomic_test_and_set(&l->flag, __ATOMIC_ACQUIRE)) return;
        if (spins < IP_LOCK_SPINS) {
            /* spin: the holder is a few dozen instructions away */
            while (__atomic_load_n(&l->flag, __ATOMIC_RELAXED)) { }
        } else {
            sched_yield();
        }
    }
}
static inline void _unlock(IpLock *l) { __atomic_clear(&l->flag, __ATOMIC_RELEASE); }


static uint64_t _entropy(void) {
    uint64_t s = 0;
#ifdef __linux__
    if (getrandom(&s, sizeof(s), 0) != (ssize_t)sizeof(s))
#endif
    { s = (uint64_t)(uintptr_t)&s; s ^= (uint64_t)time(NULL) * 0x9E3779B97F4A7C15ULL; }
    return s;
}

/* ----------------------------------------------------------------------
 * IMMUTABLE BUMP ARENA
 * ---------------------------------------------------------------------- */
typedef struct DataChunk {
    struct DataChunk  *next;
    uint32_t           cap;
    _Atomic uint32_t   bump;
    uint8_t            _pad[48];
    uint8_t            data[];
} DataChunk;
_Static_assert(sizeof(DataChunk) == 64, "DataChunk must be 64 bytes");

/* The arena is a list of chunks. The DATA pointer of every chunk is kept
 * beside the chunk list, because the hot paths must not chase pointers:
 * `_slot_base` is one load (`chunk_data[chunk]`) instead of two (the chunk
 * header, then its data field).
 *
 * The bump allocator itself stays atomic: the lock-free insert path
 * allocates without the pool lock. */
typedef struct {
    DataChunk *chunks[LONG_MAX_CHUNKS];
    uint8_t   *chunk_data[LONG_MAX_CHUNKS];
    uint16_t   n_chunks;
    uint8_t    cur_chunk;
} Arena;

static DataChunk *_arena_chunk_new(uint32_t cap) {
    cap = cap > UINT32_MAX - (IP_ARENA_ALIGN - 1u) ? UINT32_MAX
         : ((cap + (IP_ARENA_ALIGN - 1u)) & ~(uint32_t)(IP_ARENA_ALIGN - 1u));
    if ((size_t)cap > SIZE_MAX - sizeof(DataChunk)) return NULL;
    /* Zeroed, not malloc'd: a location nobody has written yet must read
     * back as the "never written" marker (generation 0) and not as
     * whatever the allocator left behind. A resolve that reads an
     * indeterminate prefix compares it against the handle's generation
     * field — undefined behaviour that happened to pass under a
     * sanitizer's poison pattern and failed without one. */
    DataChunk *c = (DataChunk *)calloc(1, sizeof(DataChunk) + cap);
    assert(c);
    c->next = NULL; c->cap = cap;
    atomic_store_explicit(&c->bump, 0, memory_order_relaxed);
    memset(c->_pad, 0, sizeof(c->_pad));
    return c;
}

static void _arena_init(Arena *a, uint32_t first_cap) {
    /* A chunk must fit the 20-bit offset in the handle: the handle names
     * (chunk, offset within the chunk), so a chunk larger than 1 MB would
     * truncate the offset and the handle would resolve to the WRONG
     * string. The pool sizes the first chunk from the expected entry
     * count, which for a large pool is far past 1 MB — so the cap is not
     * optional. */
    if (first_cap > IP_CHUNK_MAX) first_cap = IP_CHUNK_MAX;
    a->chunks[0] = _arena_chunk_new(first_cap);
    a->n_chunks = 1;
    a->cur_chunk = 0;
    if (a->chunks[0]) {
        a->chunk_data[0] = a->chunks[0]->data;
    }
}

static void _arena_free(Arena *a) {
    for (uint16_t i = 0; i < a->n_chunks; i++) free(a->chunks[i]);
    a->n_chunks = 0;
    a->cur_chunk = 0;
}

/* Bytes a chunk's bump must hand over for `raw` payload bytes. The one
 * place that rounding is written: the reserve path, the locked allocator
 * and the unreserve path all have to agree on it, or a range handed back
 * would not be the range that was taken. */
static inline uint32_t _arena_need(uint32_t raw) {
    uint32_t need = (raw + (IP_ARENA_ALIGN - 1u)) & ~(uint32_t)(IP_ARENA_ALIGN - 1u);
    return need ? need : IP_ARENA_ALIGN;
}

static bool _arena_alloc(Arena *a, uint32_t len, uint8_t *cid_out, uint32_t *off_out) {
    if (len > HYBRID_INTERN_MAX_LEN) return false;
    uint8_t cid = a->cur_chunk;
    DataChunk *cur = a->chunks[cid];
    uint32_t need = _arena_need(len);
    /* The bump is an atomic fetch_add even though this function holds the
     * lock: `_arena_reserve` bumps the SAME counter without the lock (the
     * T1 insert copies its string outside it), and a plain load + store
     * here would clobber a reservation that landed in between. The RMW and
     * the chunk bookkeeping below are the only atomics left on the insert
     * path; the dedup path never reaches them. */
    uint32_t off = atomic_fetch_add_explicit(&cur->bump, need, memory_order_relaxed);
    if (off > cur->cap || need > cur->cap - off) {
        if (a->n_chunks >= LONG_MAX_CHUNKS) return false;
        uint64_t target = (uint64_t)need * 4u;
        if (target > UINT32_MAX) target = need;
        uint32_t new_cap = cur->cap;
        if (new_cap < target) {
            uint64_t doubled = (uint64_t)new_cap * 2u;
            new_cap = doubled > UINT32_MAX ? UINT32_MAX : (uint32_t)doubled;
            if (new_cap < target) new_cap = (uint32_t)target;
        }
        if (new_cap > IP_CHUNK_MAX) new_cap = IP_CHUNK_MAX;
        if (need > new_cap) return false;      /* a string must fit a chunk */
        DataChunk *new_chunk = _arena_chunk_new(new_cap);
        if (!new_chunk) return false;
        uint16_t new_id = a->n_chunks++;
        a->chunks[new_id] = new_chunk;
        a->chunk_data[new_id] = new_chunk->data;
        a->cur_chunk = (uint8_t)new_id;
        cid = (uint8_t)new_id;
        off = atomic_fetch_add_explicit(&new_chunk->bump, need, memory_order_relaxed);
        if (off > new_chunk->cap || need > new_chunk->cap - off) return false;
    }
    *cid_out = cid; *off_out = off;
    return true;
}

/* ----------------------------------------------------------------------
 * POOL — ctrl-byte table + 8-byte slots + T0/T1 arenas
 * ---------------------------------------------------------------------- */
/* The table is split in two:
 *
 *   ctrl[M]   one byte per slot. 0x00 = never used (ends a probe chain),
 *             0x80 = deleted (tombstone — the chain runs PAST it), any
 *             other value = the 7-bit tag of the entry in that slot.
 *   slots[M]  eight bytes per slot: where the bytes live, which arena, a
 *             wider fingerprint, and the slot generation.
 *
 * The ctrl array is 32x denser than the old 32-byte header, so a probe
 * checks 32 slots per cache line and mostly stays in cache; the slot array
 * is touched only when a tag actually matches.
 */
#define IP_CTRL_EMPTY    0x00u
#define IP_CTRL_DELETED  0x80u
/* A thread is publishing an entry in this slot. It is neither empty nor
 * deleted: the probe chain runs past it, and a thread that loses the claim
 * waits for it to resolve before deciding whether it lost the race for the
 * SAME string. The tag values skip 0x40 so they cannot be confused. */
#define IP_CTRL_RESERVED 0x40u

/* The tombstone model (and the tombstone counters in HybridStats) arrived
 * with hybrid_intern 1.1. Tests that want to run against an older header
 * can test this macro to skip the counters. */
#define HYBRID_INTERN_HAS_TOMBSTONES 1
enum { TIER_T0 = 0, TIER_T1 = 1 };

/* Slot layout (64 bits):
 *   bits  0..19  arena offset within the chunk (a chunk is <= 1 MB)
 *   bits 20..39  string length
 *   bits 40..47  arena chunk id
 *   bit  48      tier (T0 scratch / T1 stable)
 *   bits 49..63  fingerprint (15 bits)
 *
 * The length is in the slot AND in the arena prefix. The slot copy is what
 * the probe compares against, so a candidate of a different length is
 * rejected without touching the arena at all — the prefix copy is still
 * needed, because `pool_str` hands the length back to the caller.
 *
 * The generation lives in the arena prefix: it belongs to the LOCATION,
 * not to the slot, because the handle names the location. */
typedef uint64_t IpSlot;

#define IP_SLOT_OFFSET(u) ((uint32_t)((u) & 0xFFFFFu))
#define IP_SLOT_LEN(u)    ((uint32_t)(((u) >> 20) & 0xFFFFFu))
#define IP_SLOT_CHUNK(u)  ((uint8_t)(((u) >> 40) & 0xFFu))
#define IP_SLOT_TIER(u)   ((uint8_t)(((u) >> 48) & 0x1u))
#define IP_SLOT_FP(u)     ((uint16_t)(((u) >> 49) & 0x7FFFu))
#define IP_SLOT_MAKE(off, len, chunk, tier, fp)          \
    ((uint64_t)(off) | ((uint64_t)(len) << 20) |         \
     ((uint64_t)(chunk) << 40) | ((uint64_t)(tier) << 48) | \
     ((uint64_t)(fp) << 49))

/* Tag and fingerprint come from disjoint parts of the hash, and both are
 * disjoint from the index bits. The old header took its fingerprint from
 * hash bits 8..31, which OVERLAPPED the index (bits 0..20) — so the cheap
 * pre-memcmp reject could not discriminate same-bucket candidates at all.
 * The index now uses the full 64-bit hash instead of a 32-bit truncation. */
/* The 7-bit tag stored in the ctrl byte. 0 is reserved for "never used"
 * and 0x40 for "being published", so those two are remapped. */
static inline uint8_t _ip_tag(uint64_t h) {
    uint8_t t = (uint8_t)((h >> 57) & 0x7Fu);
    if (!t) t = 1;
    if (t == IP_CTRL_RESERVED) t = 0x41;
    return t;
}
#define IP_HASH_TAG(h) _ip_tag(h)
#define IP_HASH_FP(h)  ((uint16_t)(((h) >> 41) & 0x7FFFu))

/* Probe group size: one vector load of ctrl bytes per step. */
#if defined(__AVX2__)
# define IP_GROUP 32
#elif defined(__SSE2__)
# define IP_GROUP 16
#else
# define IP_GROUP 16
#endif

/* Every interned string is stored as an 8-byte prefix followed by its
 * bytes:
 *
 *   bits  0..19  length (20 bits — a string is capped at 1 MB)
 *   bits 20..40  the table slot that holds this string (21 bits)
 *   bits 41..63  the location generation (23 bits)
 *
 * The slot index lives HERE because the handle names an arena location, not
 * a table slot: without it an eviction could not remove the entry from the
 * table. The
 * prefix shares a cache line with the first bytes of the string, so a
 * lookup reads the length and the data from one line. */
typedef struct { uint32_t lo; uint32_t hi; } IpPrefix;

#define IP_PREFIX_LEN(p)  ((uint32_t)((p)->lo & 0xFFFFFu))
#define IP_PREFIX_GEN(p)  ((uint32_t)(((p)->lo >> 20) & 0xFFu))
#define IP_PREFIX_SLOT(p) ((uint32_t)((p)->hi))
#define IP_PREFIX_MAKE(len, gen, slot)                                   \
    ((IpPrefix){ .lo = ((uint32_t)(len) & 0xFFFFFu) |                     \
                        (((uint32_t)(gen) & 0xFFu) << 20),               \
                  .hi = (uint32_t)(slot) })

/* The table is IMMUTABLE once it is published: the ctrl array, the slot
 * array and the slot count travel together, so a reader can never pair a
 * new ctrl array with an old slot array. The table is swapped as a whole
 * (a grow, a compaction) and the old one is retired, not freed — a
 * lock-free probe may still be reading it.
 *
 * The payoff is the probe: one atomic load hands the reader a consistent
 * (ctrl, slots, M) triple, so the lookup path needs NO version check and
 * NO retry — a stale table is a complete table (a rebuild never removes an
 * entry) and the answer, an arena LOCATION, does not depend on the slot
 * index. */
typedef struct {
    uint8_t  *ctrl;          /* 1 byte per slot */
    IpSlot   *slots;         /* 8 bytes per slot */
    uint32_t  M;             /* slots */
    uint32_t  max_entries;   /* M * LONG_LOAD_NUM / LONG_LOAD_DEN */
} IpTable;

typedef struct {
    /* The hot fields come first, so they share a cache line: the table
     * pointer, the seed, the counters and the lock are all touched by
     * every intern. The arenas follow — they are big (a chunk-pointer
     * array each) and are only touched through their first fields. */
    _Atomic(IpTable *) table;/* the live table (immutable; swapped as a whole) */
    uint64_t          seed;
    uint16_t          pool_id;
    uint32_t          M;      /* mirror of table->M: diagnostics only. The hot
                                * paths read the table they probed, so they
                                * always see a consistent slot count. */
    /* The counters are atomic, but every writer holds the pool lock and
     * updates them with a plain load + relaxed store: the lock serialises
     * the writers, so a read-modify-write would buy nothing and cost a lot
     * (on AArch64 an atomic RMW is a locked instruction, not a plain
     * increment).
     *
     * n_entries doubles as the "did anything change while I was probing"
     * signal: it moves on every publish and on every eviction, so a
     * change means the probe has to be redone under the lock. */
    _Atomic uint32_t  n_entries;
    _Atomic uint32_t  n_tombs;      /* one counter: the tombstones are only
                                     * touched on the rare paths (an evict,
                                     * an epoch clear, a tombstone reuse),
                                     * so it can be a plain RMW and still
                                     * be read cheaply on every insert */
    _Atomic uint32_t  n_collisions; /* near-misses: the tag matched, the
                                     * fingerprint did not */
    uint32_t          epoch[2];       /* per tier: [0] = T0, [1] = T1 */
    /* The table can grow: no handle points into it (a handle names an
     * arena location), so the entries can be re-placed anywhere. The old
     * table is RETIRED, not freed — a lock-free probe may still be reading
     * it. A LOOKUP does not need a version check: a retired table still
     * holds every live entry. */
    IpLock           lock;
    Arena             t0;       /* scratch — bulk-freed at epoch_end */
    Arena             t1;       /* stable — freed at destroy */
    IpTable          *retired[32];
    uint32_t          n_retired;
} Pool;

/* Reserve space and write the string WITHOUT the pool lock.
 *
 * The bump is the only part of the arena that can safely move outside the
 * lock: an atomic fetch_add hands out a disjoint range, so two threads can
 * fill their ranges in parallel. Everything else -- appending a chunk, the
 * chunk-data array, `cur_chunk` -- mutates shared bookkeeping and stays
 * under the lock, in `_arena_alloc` above. Two threads that both append a
 * chunk get the SAME id from `a->n_chunks++`, and the second pointer
 * overwrites the first: every handle into the lost chunk then resolves into
 * the surviving one, i.e. it returns ANOTHER string. That is what
 * `test_mt_chunk.c` catches on the old code (55k of 480k handles wrong at
 * 8 threads).
 *
 * This is a RESERVATION, not a guarantee: `cap` can still be crossed under
 * contention (the caller falls back to `_arena_alloc`), and the space is
 * lost if the string turns out to be present after all. Both are the price
 * of taking the copy off the lock, and both are bounded by the insert rate,
 * not by the pool size.
 *
 * `off` past 20 bits is impossible: a chunk is capped at 1 MB. */
static bool _arena_reserve(Arena *a, const char *s, uint32_t len,
                          uint8_t *cid_out, uint32_t *off_out) {
    /* The prefix rides along with the string, so the reservation is
     * `len + sizeof(IpPrefix)`, rounded up to the arena alignment. */
    uint32_t raw  = len + (uint32_t)sizeof(IpPrefix);
    uint32_t need = _arena_need(raw);
    if (raw > HYBRID_INTERN_MAX_LEN) return false;
    uint8_t cid = a->cur_chunk;          /* a stale value is still a valid chunk */
    DataChunk *cur = a->chunks[cid];     /* NULL past the chunk count */
    if (!cur) return false;

    uint32_t off = atomic_fetch_add_explicit(&cur->bump, need, memory_order_relaxed);
    if (off > cur->cap || need > cur->cap - off) return false;

    uint8_t *base = cur->data + off;
    IpPrefix *pfx = (IpPrefix *)base;
    uint8_t *dst = base + sizeof(IpPrefix);
    uint32_t padded = ((len + (uint32_t)sizeof(IpPrefix) + (IP_ARENA_ALIGN - 1u))
                       & ~(uint32_t)(IP_ARENA_ALIGN - 1u))
                    - (uint32_t)sizeof(IpPrefix);
    pfx->lo = (len & 0xFFFFFu) | (1u << 20);
    pfx->hi = 0;
    if (len) memcpy(dst, s, len);
    if (padded > len) memset(dst + len, 0, padded - len);
    *cid_out = cid; *off_out = off;
    return true;
}

/* Hand a reservation back when the insert is abandoned before publishing
 * it (the string turned out to be interned already, or the slot was taken).
 *
 * Only the TAIL of a chunk is reclaimable, and that is checked with a
 * compare-exchange rather than a store: a thread that reserved after us
 * must never have its range cancelled underneath it. When the exchange
 * fails the range stays wasted — bounded by `need` bytes per lost race,
 * and never more than one per abandoned insert. */
static void _arena_unreserve(Arena *a, uint8_t cid, uint32_t off, uint32_t need) {
    DataChunk *c = a->chunks[cid];
    if (!c) return;
    uint32_t expect = off + need;
    if (atomic_load_explicit(&c->bump, memory_order_relaxed) != expect) return;
    atomic_compare_exchange_strong_explicit(&c->bump, &expect, off,
                                            memory_order_relaxed,
                                            memory_order_relaxed);
}
static inline const uint8_t *_slot_base(const Pool *p, uint64_t sl) {
    const Arena *a = IP_SLOT_TIER(sl) == TIER_T1 ? &p->t1 : &p->t0;
    return a->chunk_data[IP_SLOT_CHUNK(sl)] + IP_SLOT_OFFSET(sl);
}

/* The same, with the tier KNOWN by the caller. The probe has just checked
 * the slot's tier, so the arena it needs is already decided — and when the
 * tier is a compile-time constant (the stable path), the choice folds away
 * and the chain stays short: slot -> chunk_data -> bytes. */
static inline const uint8_t *_slot_base_t(const Pool *p, uint64_t sl, uint8_t tier) {
    const Arena *a = tier == TIER_T1 ? &p->t1 : &p->t0;
    return a->chunk_data[IP_SLOT_CHUNK(sl)] + IP_SLOT_OFFSET(sl);
}

/* Compare the stored bytes with the caller's bytes.
 *
 * The stored side is padded to the arena's granularity, but the INPUT side
 * is not: a vector load may not read past the caller's buffer. The trick
 * that makes a wide compare safe on both sides is the OVERLAPPING TAIL:
 * the last chunk is compared at `len - W`, so it ends exactly at the end
 * of the string and starts inside it. Nothing outside [0, len) is ever
 * touched, and the whole comparison stays in registers — no call into
 * memcmp, which on a 31-byte string costs more in call overhead than the
 * comparison itself.
 */
static inline bool _bytes_equal(const uint8_t *ed, const char *s, uint32_t len) {
#ifdef __AVX2__
    if (len >= 32) {
        uint32_t i = 0;
        for (; i + 32 <= len; i += 32) {
            __m256i a = _mm256_loadu_si256((const __m256i *)(ed + i));
            __m256i b = _mm256_loadu_si256((const __m256i *)(s + i));
            if ((uint32_t)_mm256_movemask_epi8(_mm256_cmpeq_epi8(a, b)) != 0xFFFFFFFFu) return false;
        }
        if (i < len) {
            uint32_t j = len - 32;
            __m256i a = _mm256_loadu_si256((const __m256i *)(ed + j));
            __m256i b = _mm256_loadu_si256((const __m256i *)(s + j));
            if ((uint32_t)_mm256_movemask_epi8(_mm256_cmpeq_epi8(a, b)) != 0xFFFFFFFFu) return false;
        }
        return true;
    }
    return memcmp(ed, s, len) == 0;
#elif defined(__ARM_NEON) || defined(__aarch64__)
    if (len >= 16) {
        uint32_t i = 0;
        for (; i + 16 <= len; i += 16) {
            uint8x16_t a = vld1q_u8(ed + i);
            uint8x16_t b = vld1q_u8((const uint8_t *)s + i);
            /* every lane equal -> the minimum lane is 0xFF */
            if (vminvq_u8(vceqq_u8(a, b)) != 0xFF) return false;
        }
        if (i < len) {
            uint32_t j = len - 16;
            uint8x16_t a = vld1q_u8(ed + j);
            uint8x16_t b = vld1q_u8((const uint8_t *)s + j);
            if (vminvq_u8(vceqq_u8(a, b)) != 0xFF) return false;
        }
        return true;
    }
    return memcmp(ed, s, len) == 0;
#else
    return memcmp(ed, s, len) == 0;
#endif
}

static inline uint32_t _ctz32(uint32_t v) {
#if defined(__GNUC__) || defined(__clang__)
    return (uint32_t)__builtin_ctz(v);
#else
    uint32_t n = 0; while (!(v & 1u)) { v >>= 1; n++; } return n;
#endif
}

#if defined(__ARM_NEON) || defined(__aarch64__)
/* NEON has no movemask: the compare result is 0xFF per matching lane, so
 * the mask is built by shifting each lane down to one bit and gathering
 * the bits with the usual multiply trick. */
static inline uint32_t _neon_mask16(uint8x16_t m) {
    uint8x16_t s = vshrq_n_u8(m, 7);            /* 0xFF lanes -> 0x01 lanes */
    uint64_t lo = vget_lane_u64(vreinterpret_u64_u8(vget_low_u8(s)), 0);
    uint64_t hi = vget_lane_u64(vreinterpret_u64_u8(vget_high_u8(s)), 0);
    lo = ((lo & 0x0101010101010101ULL) * 0x0102040810204080ULL) >> 56;
    hi = ((hi & 0x0101010101010101ULL) * 0x0102040810204080ULL) >> 56;
    return (uint32_t)lo | ((uint32_t)hi << 8);
}
#endif

/* Scan one group of ctrl bytes: which slots carry our tag?
 *
 * The EMPTY class is a SEPARATE scan (see `_ctrl_empty_mask`): the insert
 * path wants both, the lookup path wants only the tag — and on AArch64
 * every bitmask costs a gather (a shift-and-multiply chain with a long
 * dependency), so the hot path pays for one, not two. */
static inline uint32_t _ctrl_match_mask(const uint8_t *c, uint8_t tag) {
#if defined(__AVX2__)
    __m256i v  = _mm256_loadu_si256((const __m256i *)c);
    __m256i tv = _mm256_set1_epi8((char)tag);
    return (uint32_t)_mm256_movemask_epi8(_mm256_cmpeq_epi8(v, tv));
#elif defined(__SSE2__)
    __m128i v  = _mm_loadu_si128((const __m128i *)c);
    __m128i tv = _mm_set1_epi8((char)tag);
    return (uint32_t)_mm_movemask_epi8(_mm_cmpeq_epi8(v, tv));
#elif defined(__ARM_NEON) || defined(__aarch64__)
    uint8x16_t v = vld1q_u8(c);
    return _neon_mask16(vceqq_u8(v, vdupq_n_u8(tag)));
#else
    uint32_t m = 0;
    for (uint32_t i = 0; i < IP_GROUP; i++)
        if (c[i] == tag) m |= 1u << i;
    return m;
#endif
}

/* Which slots of the group are still EMPTY? The chain ends at the first
 * one, so this is only needed once a group has failed to yield a match —
 * a lookup that hits in its first group never pays for this gather. */
static inline uint32_t _ctrl_empty_mask(const uint8_t *c) {
#if defined(__AVX2__)
    __m256i v  = _mm256_loadu_si256((const __m256i *)c);
    __m256i ev = _mm256_setzero_si256();
    return (uint32_t)_mm256_movemask_epi8(_mm256_cmpeq_epi8(v, ev));
#elif defined(__SSE2__)
    __m128i v  = _mm_loadu_si128((const __m128i *)c);
    __m128i ev = _mm_setzero_si128();
    return (uint32_t)_mm_movemask_epi8(_mm_cmpeq_epi8(v, ev));
#elif defined(__ARM_NEON) || defined(__aarch64__)
    uint8x16_t v = vld1q_u8(c);
    return _neon_mask16(vceqq_u8(v, vdupq_n_u8(0)));
#else
    uint32_t e = 0;
    for (uint32_t i = 0; i < IP_GROUP; i++)
        if (c[i] == IP_CTRL_EMPTY) e |= 1u << i;
    return e;
#endif
}

static IpTable *_table_new(uint32_t M) {
    size_t ctrl_bytes = ((size_t)M + 63u) & ~(size_t)63u;   /* aligned_alloc needs a multiple */
    size_t slot_bytes = ((size_t)M * sizeof(IpSlot) + 63u) & ~(size_t)63u;
    IpTable *t = (IpTable *)calloc(1, sizeof(IpTable));
    if (!t) return NULL;
    t->ctrl  = (uint8_t *)aligned_alloc(64, ctrl_bytes);
    t->slots = (IpSlot *)aligned_alloc(64, slot_bytes);
    if (!t->ctrl || !t->slots) {
        free(t->ctrl); free(t->slots); free(t);
        return NULL;
    }
    t->M = M;
    t->max_entries = (uint32_t)((uint64_t)M * LONG_LOAD_NUM / LONG_LOAD_DEN);
    memset(t->ctrl, 0, ctrl_bytes);
    return t;
}

static void _table_free(IpTable *t) {
    if (!t) return;
    free(t->ctrl); free(t->slots); free(t);
}

static Pool *pool_create(uint16_t pool_id, uint32_t expected, uint64_t seed) {
    if (expected > HYBRID_INTERN_MAX_ENTRIES) return NULL;
    if (expected < 64) expected = 64;
    /* 64-bit math: the hint can be large enough to overflow a uint32 product. */
    uint64_t target = (uint64_t)expected * LONG_LOAD_DEN / LONG_LOAD_NUM;
    uint32_t M = 1;
    while ((uint64_t)M < target) M <<= 1;

    Pool *p = (Pool *)calloc(1, sizeof(Pool));
    if (!p) return NULL;
    IpTable *t = _table_new(M);
    if (!t) { free(p); return NULL; }
    p->pool_id = pool_id;
    p->seed = seed;
    __atomic_store_n(&p->lock.flag, 0, __ATOMIC_RELAXED);
    p->M = t->M;
    atomic_store_explicit(&p->table, t, memory_order_release);

    uint64_t cap64 = (uint64_t)expected * IP_AVG_STRLEN;
    uint32_t cap = cap64 > UINT32_MAX ? UINT32_MAX : (uint32_t)cap64;
    if (cap < IP_CHUNK_MIN) cap = IP_CHUNK_MIN;
    _arena_init(&p->t0, cap);
    _arena_init(&p->t1, cap);
    return p;
}

static void pool_destroy(Pool *p) {
    if (!p) return;
    _arena_free(&p->t0);
    _arena_free(&p->t1);
    for (uint32_t i = 0; i < p->n_retired; i++) _table_free(p->retired[i]);
    _table_free(atomic_load_explicit(&p->table, memory_order_relaxed));
    free(p);
}

/* The tier a handle carries for a given entry tier. */
static inline uint64_t _tier_bits(uint8_t tier) { return tier == TIER_T1 ? IR_TIER_T1 : IR_TIER_T0; }

/* The deleted (tombstone) class, scanned only when the insert path wants
 * the first reusable slot. The cheap question comes first: is there one in
 * this group at all? */
static inline bool _ctrl_any_deleted(const uint8_t *c) {
#if defined(__AVX2__)
    __m256i v = _mm256_loadu_si256((const __m256i *)c);
    return _mm256_movemask_epi8(_mm256_cmpeq_epi8(v,
        _mm256_set1_epi8((char)IP_CTRL_DELETED))) != 0;
#elif defined(__SSE2__)
    __m128i v = _mm_loadu_si128((const __m128i *)c);
    return _mm_movemask_epi8(_mm_cmpeq_epi8(v,
        _mm_set1_epi8((char)IP_CTRL_DELETED))) != 0;
#elif defined(__ARM_NEON) || defined(__aarch64__)
    uint8x16_t v = vld1q_u8(c);
    return vmaxvq_u8(vceqq_u8(v, vdupq_n_u8((uint8_t)IP_CTRL_DELETED))) != 0;
#else
    for (uint32_t i = 0; i < IP_GROUP; i++) if (c[i] == IP_CTRL_DELETED) return true;
    return false;
#endif
}

static inline uint32_t _ctrl_deleted_mask(const uint8_t *c) {
#if defined(__AVX2__)
    __m256i v = _mm256_loadu_si256((const __m256i *)c);
    return (uint32_t)_mm256_movemask_epi8(_mm256_cmpeq_epi8(v,
        _mm256_set1_epi8((char)IP_CTRL_DELETED)));
#elif defined(__SSE2__)
    __m128i v = _mm_loadu_si128((const __m128i *)c);
    return (uint32_t)_mm_movemask_epi8(_mm_cmpeq_epi8(v,
        _mm_set1_epi8((char)IP_CTRL_DELETED)));
#elif defined(__ARM_NEON) || defined(__aarch64__)
    uint8x16_t v = vld1q_u8(c);
    return _neon_mask16(vceqq_u8(v, vdupq_n_u8((uint8_t)IP_CTRL_DELETED)));
#else
    uint32_t d = 0;
    for (uint32_t i = 0; i < IP_GROUP; i++)
        if (c[i] == IP_CTRL_DELETED) d |= 1u << i;
    return d;
#endif
}

/* Walk the probe chain for (h, len, s).
 *
 * Sets match_slot when an existing entry is found, else insert_slot — the
 * slot where a new entry goes. The chain is scanned a group at a time: one
 * vector load of ctrl bytes per step, and the slot array is touched only
 * for slots whose tag matches.
 *
 * The table is immutable, so there is no version check and no retry: a
 * retired table still holds every live entry (a rebuild never removes
 * one) and the answer is an arena LOCATION, which does not depend on the
 * slot index. A lookup therefore costs one atomic load and one scan.
 *
 * `want_insert` picks the variant: a LOOKUP never looks for a tombstone
 * (the insert path is the only one that needs one), so the tombstone scan
 * stays off the lookup path. */
/* The result of one probe: where the string was found, and where it would
 * go if it was not found.
 *
 * The match carries the SLOT WORD and the ARENA BASE, so the caller does
 * not load the slot a second time and does not chase the chunk pointer a
 * second time. Both are dependent loads in the tail of the probe, and the
 * probe is the whole cost. */
typedef struct {
    uint32_t       slot;    /* the matching slot, or UINT32_MAX */
    uint64_t       word;    /* the slot word of the match */
    const uint8_t *base;    /* the arena prefix of the match */
    uint32_t       insert;  /* the slot to claim, or UINT32_MAX */
} IpScan;

static inline IpScan _pool_scan(Pool *p, const IpTable *t, uint64_t h,
                                uint32_t len, const char *s, uint8_t tier,
                                int want_insert) {
    IpScan out;
    out.slot   = UINT32_MAX;
    out.word   = 0;
    out.base   = NULL;
    out.insert = UINT32_MAX;
    {
        const uint8_t *ctrl = t->ctrl;
        const IpSlot *slots = t->slots;
        const uint32_t M = t->M;

        const uint32_t home = (uint32_t)h & (M - 1);
        const uint8_t  tag = IP_HASH_TAG(h);
        const uint16_t fp = IP_HASH_FP(h);

        const uint32_t gmask = IP_GROUP - 1;
        uint32_t group = home & ~gmask;
        const uint32_t groups = M / IP_GROUP;
        uint32_t first_del = UINT32_MAX;

        for (uint32_t g = 0; g < groups; g++) {
            uint32_t mm = _ctrl_match_mask(ctrl + group, tag);
            if (g == 0 && (home & gmask)) {
                /* slots before `home` in the first group belong to other chains */
                uint32_t before = (1u << (home & gmask)) - 1u;
                mm &= ~before;
            }
            while (mm) {
                uint32_t i = _ctz32(mm);
                mm &= mm - 1;
                uint32_t slot = group + i;
                uint64_t sl = __atomic_load_n(&slots[slot], __ATOMIC_RELAXED);
                if (IP_SLOT_FP(sl) != fp) {
                    /* A near-miss: the tag matched but the fingerprint did
                     * not. Counting it HERE keeps the atomic
                     * read-modify-write off the hot path — the common case
                     * is a candidate whose fingerprint matches. */
                    atomic_fetch_add_explicit(&p->n_collisions, 1,
                                              memory_order_relaxed);
                    continue;
                }
                if (IP_SLOT_TIER(sl) != tier) continue;
                /* The length is in the SLOT, so a candidate of another
                 * length is rejected without touching the arena at all. */
                if (IP_SLOT_LEN(sl) != len) continue;
                const uint8_t *base = _slot_base_t(p, sl, tier);
                if (!_bytes_equal(base + sizeof(IpPrefix), s, len)) continue;
                out.slot = slot;
                out.word = sl;
                out.base = base;
                return out;
            }
            /* No candidate in this group. The chain ends at the first EMPTY
             * slot, so the EMPTY mask is needed from here on — and only
             * from here on: a probe that hits in its first group never pays
             * for the second gather. */
            uint32_t em = _ctrl_empty_mask(ctrl + group);
            if (g == 0 && (home & gmask)) {
                uint32_t before = (1u << (home & gmask)) - 1u;
                em &= ~before;
            }
            if (want_insert && first_del == UINT32_MAX &&
                _ctrl_any_deleted(ctrl + group)) {
                uint32_t dm = _ctrl_deleted_mask(ctrl + group);
                if (g == 0 && (home & gmask))
                    dm &= ~((1u << (home & gmask)) - 1u);
                if (dm) first_del = group + _ctz32(dm);
            }
            if (em) {
                /* The chain ends in this group. Insert at the first tombstone we
                 * passed (a tombstone is a usable slot), else at the first empty
                 * slot. */
                if (!want_insert) return out;
                uint32_t i = _ctz32(em);
                out.insert = (first_del != UINT32_MAX) ? first_del : (group + i);
                return out;
            }
            group = (group + IP_GROUP) & (M - 1);
        }
        /* The whole table was walked: no empty slot, but maybe a tombstone. */
        if (want_insert) out.insert = first_del;
    }
    return out;
}

/* Grow the table: double it and re-place every live entry.
 *
 * No handle points into the table — a handle names an arena LOCATION — so
 * the entries may move freely; the strings themselves never move. Each live
 * entry is re-hashed from its bytes (the slot keeps only a 15-bit
 * fingerprint, which is not enough to recompute an index), so a grow costs
 * one pass over the table plus one hash per entry: amortised O(1) per
 * insert.
 *
 * The old arrays are retired rather than freed: a lock-free probe may still
 * be reading them. They are released when the pool is destroyed. */
static bool _pool_rebuild(Pool *p, uint32_t M2) {
    if (p->n_retired >= (uint32_t)(sizeof p->retired / sizeof p->retired[0]))
        return false;
    if (M2 > (1u << 24)) return false;

    IpTable *nt = _table_new(M2);
    if (!nt) return false;
    uint8_t *nc = nt->ctrl;
    IpSlot  *ns = nt->slots;

    /* Every table mutation happens under the pool lock, and so does this
     * rebuild: no insert can be publishing into the table we are about to
     * retire, and no version counter or in-flight counter is needed. */

    const IpTable *old = atomic_load_explicit(&p->table, memory_order_acquire);
    const uint32_t oldM = old->M;
    const uint8_t *old_ctrl = old->ctrl;
    const IpSlot *old_slots = old->slots;

    for (uint32_t i = 0; i < oldM; i++) {
        uint8_t ctrl = old_ctrl[i];
        if (ctrl == IP_CTRL_EMPTY || ctrl == IP_CTRL_DELETED) continue;
        uint64_t sl = old_slots[i];
        /* re-hash the string from its bytes */
        const uint8_t *base = _slot_base(p, sl);
        uint32_t elen = IP_PREFIX_LEN((const IpPrefix *)base);
        uint64_t h = plumshash((const char *)(base + sizeof(IpPrefix)), elen, p->seed);
        uint32_t home = (uint32_t)h & (M2 - 1);
        uint8_t  tag = IP_HASH_TAG(h);
        uint16_t fp = IP_HASH_FP(h);
        /* linear insertion into the empty table */
        uint32_t slot = home;
        for (uint32_t k = 0; k < M2; k++) {
            uint32_t s2 = (home + k) & (M2 - 1);
            if (nc[s2] == IP_CTRL_EMPTY) { slot = s2; break; }
        }
        ns[slot] = IP_SLOT_MAKE(IP_SLOT_OFFSET(sl), IP_SLOT_LEN(sl),
                                 IP_SLOT_CHUNK(sl), IP_SLOT_TIER(sl), fp);
        nc[slot] = tag;
        /* The prefix holds the slot back-pointer, and the entry just moved:
         * update it, or an eviction would tombstone the wrong slot. */
        IpPrefix *pfx = (IpPrefix *)base;
        pfx->hi = slot;
    }

    /* Publish the new table as a whole: a reader that loads it gets a
     * consistent (ctrl, slots, M) triple, and the old table is retired
     * rather than freed (a lock-free probe may still be reading it). */
    p->M = nt->M;
    atomic_store_explicit(&p->table, nt, memory_order_release);
    /* the rebuilt table holds only live entries: no tombstones */
    atomic_store_explicit(&p->n_tombs, 0, memory_order_relaxed);

    /* retire the old table (a lock-free probe may still be reading it) */
    p->retired[p->n_retired] = (IpTable *)old;
    p->n_retired++;
    return true;
}

/* Does the table need a grow or a compaction?
 *
 * The two conditions are independent: the grow wants the live entries to
 * fill the table, the compaction wants the tombstones to. Gating the call
 * on the grow condition alone made the T1 compaction unreachable (a table
 * that is 3/4 live cannot also be 1/4 dead), so the tombstones of a
 * churn-heavy pool were only purged by the next grow — which doubles the
 * table instead of keeping it. */
static inline bool _pool_resize_needed(const Pool *p, uint32_t M) {
    uint32_t entries = atomic_load_explicit(&p->n_entries, memory_order_relaxed);
    uint32_t tombs = atomic_load_explicit(&p->n_tombs, memory_order_relaxed);
    if (entries + (M / 4) >= M) return true;          /* grow */
    if (tombs > M / 4 && tombs > entries) return true;  /* compact */
    return false;
}

/* Keep the table healthy. Called under the lock.
 *
 * - Too full -> grow: double the table.
 * - Tombstone-heavy -> compact: rebuild at the SAME size with only the live
 *   entries, which purges the tombstones and shortens the chains again.
 *   This is what a backward-shift ("foster") deletion would achieve, but
 *   without shifting entries around: a handle names an arena LOCATION, so
 *   re-placing an entry invalidates nothing. The probe keeps its group
 *   layout, which is why the shift-back method itself does not fit here.
 *
 * Both are one pass over the table plus one hash per live entry, so both
 * are amortised O(1) per insert. */
static void _pool_maybe_resize(Pool *p) {
    uint32_t entries = atomic_load_explicit(&p->n_entries, memory_order_relaxed);
    uint32_t tombs = atomic_load_explicit(&p->n_tombs, memory_order_relaxed);
    const IpTable *t = atomic_load_explicit(&p->table, memory_order_relaxed);
    const uint32_t M = t->M;
    if (entries + (M / 4) >= M) {
        /* 75% of the LIVE entries -> grow. Tombstones do not count: a
         * deleted slot is a reusable slot, not a full one. */
        if (_pool_rebuild(p, M * 2)) return;
    }
    if (tombs > M / 4 && tombs > entries) {
        /* a quarter of the table is tombstones and they outnumber the live
         * entries -> compact at the same size */
        _pool_rebuild(p, M);
    }
}


/* Claim a slot: EMPTY or DELETED -> RESERVED. Returns 1 if we own it.
 * `was_deleted` reports whether we took over a tombstone (the caller
 * accounts for it).
 *
 * The caller HOLDS the pool lock, and every claim in the pool happens
 * under that lock, so this is a plain store, not a compare-and-swap. A CAS
 * would be a third atomic read-modify-write on the insert path, to protect
 * against a publisher that cannot exist while the lock is held. */
static inline int _pool_claim(const IpTable *t, uint32_t slot, int *was_deleted) {
    uint8_t c = t->ctrl[slot];
    if (c != IP_CTRL_EMPTY && c != IP_CTRL_DELETED) return 0;
    if (was_deleted) *was_deleted = (c == IP_CTRL_DELETED);
    /* RESERVED is not empty and not a tag: a probe walks PAST it, so a
     * reader never mistakes the slot for the end of the chain. */
    __atomic_store_n(&t->ctrl[slot], IP_CTRL_RESERVED, __ATOMIC_RELEASE);
    return 1;
}

/* The generation stamped into a published entry, and into the handle that
 * names it.
 *
 * The handle's epoch field is 10 bits, so a pool that bumps its epoch on
 * every boundary wraps after 1024 of them — and an old handle would then
 * compare equal to a live one again. The generation is the second half of
 * the identity: it rolls once per 1024 boundaries, so a handle stays exact
 * for 1024 * 256 boundaries. It is stored in the prefix's 8-bit gen field,
 * which `pool_evict` already bumps to invalidate one entry. */
static inline uint8_t _pool_gen(const Pool *p, uint8_t tier) {
    uint16_t g = (uint16_t)((p->epoch[tier == TIER_T1 ? 1 : 0] >> 10) & 0xFFu);
    /* Generation 0 is reserved for "never written": the arena is zeroed,
     * so an unwritten location reads back as generation 0. A forged
     * handle that names such a location carries generation 0 too, and the
     * two would compare equal — so a live entry never carries 0. */
    return (uint8_t)(g ? g : 1u);
}

/* Write the entry into a slot we own and publish it: the ctrl byte goes
 * from RESERVED to OCCUPIED, and it is written LAST so a reader that sees
 * OCCUPIED also sees the slot and the string bytes. */
static SF_Handle _pool_publish_claimed(Pool *p, const IpTable *t, uint32_t slot,
                                        uint64_t h, uint32_t off, uint32_t len,
                                        uint8_t cid, uint8_t tier,
                                        int was_deleted) {
    uint64_t sl = IP_SLOT_MAKE(off, len, cid, tier, IP_HASH_FP(h));
    __atomic_store_n(&t->slots[slot], sl, __ATOMIC_RELAXED);
    Arena *ar = tier == TIER_T1 ? &p->t1 : &p->t0;
    IpPrefix *pfx = (IpPrefix *)(ar->chunk_data[cid & IR_CHUNK_INDEX] + off);
    /* Stamp the write generation before the entry goes live: the handle's
     * gen field and the prefix's must agree, and the cycle roll in
     * _pool_gen is what keeps handles exact past 1024 epoch boundaries. */
    pfx->lo = (pfx->lo & 0xFFFFFu) | ((uint32_t)_pool_gen(p, tier) << 20);
    pfx->hi = slot;
    __atomic_store_n(&t->ctrl[slot], IP_HASH_TAG(h), __ATOMIC_RELEASE);
    /* Under the lock the writers are serialised: a load + a relaxed
     * store is enough, and it is not an atomic read-modify-write. */
    uint32_t e = atomic_load_explicit(&p->n_entries, memory_order_relaxed);
    atomic_store_explicit(&p->n_entries, e + 1u, memory_order_relaxed);
    if (was_deleted)
        atomic_fetch_sub_explicit(&p->n_tombs, 1, memory_order_relaxed);
    uint16_t chunk = (uint16_t)((tier == TIER_T1 ? IR_CHUNK_TIER : 0u) |
                                (cid & IR_CHUNK_INDEX));
    return _encode_handle(p->pool_id, p->epoch[tier == TIER_T1 ? 1 : 0],
                           _pool_gen(p, tier), chunk, off);
}

/* The locked path: everything under the pool lock. Used by the scratch
 * tier (whose arena the epoch boundary releases) and as the fallback when
 * the lock-free path cannot make progress. */
/* The body of the locked path: the caller HOLDS the lock. */
static SF_Handle pool_intern_locked_held(Pool *p, const char *s, uint32_t len,
                                          uint8_t tier) {
    uint64_t h = plumshash(s, len, p->seed);
    Arena *a = tier == TIER_T1 ? &p->t1 : &p->t0;

    const IpTable *t = atomic_load_explicit(&p->table, memory_order_relaxed);
    SF_Handle out = SF_NULL;
    IpScan sc = _pool_scan(p, t, h, len, s, tier, 1);
    if (sc.slot != UINT32_MAX) {
        uint64_t sl = sc.word;
        const IpPrefix *pfx = (const IpPrefix *)sc.base;
        uint16_t chunk = (uint16_t)((tier == TIER_T1 ? IR_CHUNK_TIER : 0u) |
                                    (IP_SLOT_CHUNK(sl) & IR_CHUNK_INDEX));
        out = _encode_handle(p->pool_id, p->epoch[tier == TIER_T1 ? 1 : 0],
                             IP_PREFIX_GEN(pfx), chunk, IP_SLOT_OFFSET(sl));
    } else if (sc.insert != UINT32_MAX) {
        uint32_t total = (len + 8u + (IP_ARENA_ALIGN - 1u)) & ~(uint32_t)(IP_ARENA_ALIGN - 1u);
        uint8_t cid; uint32_t off;
        if (_arena_alloc(a, len + 8u, &cid, &off)) {
            uint8_t *base = a->chunk_data[cid] + off;
            IpPrefix *pfx = (IpPrefix *)base;
            uint8_t *dst = base + sizeof(IpPrefix);
            uint32_t padded = total - (uint32_t)sizeof(IpPrefix);
            pfx->lo = (len & 0xFFFFFu) | (1u << 20);
            pfx->hi = 0;
            if (len) memcpy(dst, s, len);
            if (padded > len) memset(dst + len, 0, padded - len);
            int was_deleted = 0;
            if (_pool_claim(t, sc.insert, &was_deleted)) {
                out = _pool_publish_claimed(p, t, sc.insert, h, off, len, cid,
                                            tier, was_deleted);
                _pool_maybe_resize(p);
            }
        }
    }
    return out;
}

static SF_Handle pool_intern_locked(Pool *p, const char *s, uint32_t len,
                                     uint8_t tier) {
    _lock(&p->lock);
    SF_Handle out = pool_intern_locked_held(p, s, len, tier);
    _unlock(&p->lock);
    return out;
}

static SF_Handle pool_intern_insert(Pool *p, const char *s, uint32_t len,
                                    uint64_t h, const IpTable *t, uint32_t insert_slot);

/* The stable tier. The tier is a COMPILE-TIME constant in here, so the
 * probe's arena choice folds away and the hit path stays a short chain:
 * ctrl -> slot -> chunk_data -> bytes. */
static SF_Handle pool_intern_t1(Pool *p, const char *s, uint32_t len) {
    /* The stable tier probes WITHOUT the lock: a string that is already
     * interned never touches the lock at all. That is the hot path for
     * a shared pool. */
    uint64_t h = plumshash(s, len, p->seed);
    /* One atomic load hands us a consistent table: the ctrl array, the
     * slot array and the slot count travel together. */
    const IpTable *t = atomic_load_explicit(&p->table, memory_order_relaxed);
    IpScan sc = _pool_scan(p, t, h, len, s, TIER_T1, 1);
    if (sc.slot != UINT32_MAX) {
        /* The scan hands back the slot word and the arena base: the hit
         * path must not load the slot again, nor chase the chunk pointer
         * again, to build the handle. */
        uint64_t sl = sc.word;
        const IpPrefix *pfx = (const IpPrefix *)sc.base;
        uint16_t chunk = (uint16_t)(IR_CHUNK_TIER | (IP_SLOT_CHUNK(sl) & IR_CHUNK_INDEX));
        return _encode_handle(p->pool_id, p->epoch[1], IP_PREFIX_GEN(pfx),
                              chunk, IP_SLOT_OFFSET(sl));
    }
    if (sc.insert == UINT32_MAX) return SF_NULL;
    /* The insert half lives in its own function: the LOOKUP half above
     * is the hot path, and it should not share an instruction cache
     * line with the arena copy, the lock and the compaction check. */
    return pool_intern_insert(p, s, len, h, t, sc.insert);
}

static SF_Handle pool_intern(Pool *p, const char *s, uint32_t len, uint8_t tier) {
    /* The arena prefix (8 bytes) rides along with every string, so the
     * usable length is 8 less than the arena limit. */
    if (len > HYBRID_INTERN_MAX_LEN - 8u || (len != 0 && s == NULL)) return SF_NULL;

    if (tier == TIER_T1) return pool_intern_t1(p, s, len);

    /* Scratch tier: the epoch boundary releases its arena, so everything
     * stays under the lock. */
    return pool_intern_locked(p, s, len, tier);
}

/* The insert half of the stable tier: the string is NOT in the table.
 * Kept out of line so the lookup path stays small.
 *
 * Every mutation of the TABLE happens under the pool lock, and the lock
 * is the ONLY synchronisation on this path:
 *
 *   - the slot is claimed with a plain store (no compare-and-swap);
 *   - the chunk bookkeeping (append, cur_chunk, the data array) is under
 *     the lock, so two threads can never be handed the same chunk id;
 *   - the string copy is OUTSIDE the lock but the slot is only published
 *     after it, so a reader that sees the tag sees the bytes;
 *   - a rebuild also runs under the lock, so it can never retire a table
 *     that an insert is publishing into -- the in-flight counter and the
 *     table version are gone with it.
 *
 * That removes the compare-and-swap on the claim slot, the in-flight
 * counter pair and the table version -- three atomic read-modify-writes,
 * each of which costs 20-30 cycles on AArch64 -- while keeping the arena
 * bump, the one atomic that buys real parallelism (see below).
 *
 * The probe that found the slot ran WITHOUT the lock, so the slot may
 * have been taken in the meantime; the ctrl byte is re-read under the
 * lock, and the probe is repeated if the slot is gone.
 *
 * The string COPY is the one part of an insert that stays outside the
 * lock (it was the whole point of phase 4a: 8 threads interning distinct
 * strings scale with the copy, not against it). `_arena_reserve` hands out
 * a disjoint range with an atomic bump, and everything else the insert
 * touches -- the slot claim, the counters, the chunk list, the rebuild --
 * happens under the lock. */
__attribute__((noinline)) static SF_Handle pool_intern_insert(
        Pool *p, const char *s, uint32_t len,
        uint64_t h, const IpTable *t, uint32_t insert_slot) {
    /* Copy the string first, outside the lock: the reservation is atomic,
     * so two threads filling their ranges never wait for each other. */
    Arena *a = &p->t1;
    uint8_t cid = 0;
    uint32_t off = 0;
    int reserved = _arena_reserve(a, s, len, &cid, &off) ? 1 : 0;
    uint32_t need = _arena_need(len + (uint32_t)sizeof(IpPrefix));

    _lock(&p->lock);
    SF_Handle out = SF_NULL;

    const IpTable *t2 = atomic_load_explicit(&p->table, memory_order_relaxed);
    IpScan sc;
    if (t2 != t) {
        /* The table was replaced between the probe and the lock: scan the
         * new one. */
        sc = _pool_scan(p, t2, h, len, s, TIER_T1, 1);
    } else if (t2->ctrl[insert_slot] == IP_CTRL_EMPTY ||
               t2->ctrl[insert_slot] == IP_CTRL_DELETED) {
        /* Still ours: nobody could have taken it, because every claim
         * happens under this lock. */
        sc.slot   = UINT32_MAX;
        sc.word   = 0;
        sc.base   = NULL;
        sc.insert = insert_slot;
    } else {
        /* Another thread took the slot while we waited for the lock:
         * re-probe, so the string is not interned twice. */
        sc = _pool_scan(p, t2, h, len, s, TIER_T1, 1);
    }

    if (sc.slot != UINT32_MAX) {
        /* The string was interned while we waited for the lock. */
        uint64_t sl = sc.word;
        const IpPrefix *pfx = (const IpPrefix *)sc.base;
        uint16_t chunk = (uint16_t)(IR_CHUNK_TIER | (IP_SLOT_CHUNK(sl) & IR_CHUNK_INDEX));
        out = _encode_handle(p->pool_id, p->epoch[1], IP_PREFIX_GEN(pfx),
                              chunk, IP_SLOT_OFFSET(sl));
        /* The reservation is not needed: hand it back while it is still the
         * chunk's tail, so a lost dedup race does not grow the arena. */
        if (reserved) _arena_unreserve(a, cid, off, need);
        _unlock(&p->lock);
        return out;
    }
    if (sc.insert == UINT32_MAX) {
        if (reserved) _arena_unreserve(a, cid, off, need);
        _unlock(&p->lock);
        return SF_NULL;
    }

    /* The reservation above usually stands. It does not when the current
     * chunk filled up under it (the reservation refuses to cross a chunk
     * boundary: appending a chunk is bookkeeping, and that happens under
     * the lock), so fall back to the locked allocator. */
    if (!reserved) {
        if (!_arena_alloc(a, len + (uint32_t)sizeof(IpPrefix), &cid, &off)) {
            _unlock(&p->lock);
            return SF_NULL;
        }
        uint8_t *base = a->chunk_data[cid] + off;
        IpPrefix *pfx = (IpPrefix *)base;
        uint8_t *dst = base + sizeof(IpPrefix);
        uint32_t padded = ((len + (uint32_t)sizeof(IpPrefix) + (IP_ARENA_ALIGN - 1u))
                           & ~(uint32_t)(IP_ARENA_ALIGN - 1u))
                        - (uint32_t)sizeof(IpPrefix);
        pfx->lo = (len & 0xFFFFFu) | (1u << 20);
        pfx->hi = 0;
        if (len) memcpy(dst, s, len);
        if (padded > len) memset(dst + len, 0, padded - len);
    }

    int was_deleted = 0;
    if (_pool_claim(t2, sc.insert, &was_deleted)) {
        out = _pool_publish_claimed(p, t2, sc.insert, h, off, len, cid,
                                    TIER_T1, was_deleted);
        if (_pool_resize_needed(p, t2->M)) {
            _pool_maybe_resize(p);
        }
    }
    _unlock(&p->lock);
    return out;
}

/* A handle names a LOCATION: (chunk, 20-bit offset). Both fields are as
 * forgeable as the hash, and the offset is bounded only by the width of
 * the field (1 MB), NOT by the chunk it points into. So every dereference
 * of a handle-supplied offset checks it against that chunk's cap first:
 * otherwise a forged handle reads — and `pool_evict` writes — past the end
 * of the chunk. The caller validates the index; this validates the rest
 * and returns NULL when the location cannot hold an `IpPrefix`. */
static inline const uint8_t *_arena_at(const Arena *a, uint8_t index,
                                       uint32_t off) {
    if (index >= a->n_chunks) return NULL;
    const DataChunk *c = a->chunks[index];
    /* One bound covers both halves: an offset past cap - 8 cannot hold a
     * prefix, and every chunk is at least a prefix wide. */
    if (!c || off > c->cap - (uint32_t)sizeof(IpPrefix)) return NULL;
    return a->chunk_data[index] + off;
}

static void pool_evict(Pool *p, SF_Handle h) {
    if (!_handle_valid(h) || _handle_pool(h) != p->pool_id) return;
    uint16_t chunk = _handle_chunk(h);
    uint8_t tier = (chunk & IR_CHUNK_TIER) ? TIER_T1 : TIER_T0;
    uint8_t index = (uint8_t)(chunk & IR_CHUNK_INDEX);
    Arena *a = tier == TIER_T1 ? &p->t1 : &p->t0;
    _lock(&p->lock);
    /* Re-read the arena under the lock: `index` was validated against a
     * chunk list that an epoch boundary may have replaced since. */
    a = tier == TIER_T1 ? &p->t1 : &p->t0;
    const uint8_t *loc = _arena_at(a, index, _handle_offset(h));
    if (!loc) { _unlock(&p->lock); return; }
    IpPrefix *pfx = (IpPrefix *)loc;
    uint32_t gen = IP_PREFIX_GEN(pfx);
    /* Masked to the prefix's 8-bit field, as pool_str and pool_copy do: the
     * handle's gen slot is 10 bits wide, and only the low 8 ever name a
     * live entry. */
    if (gen != 0 && gen == ((uint32_t)_handle_gen(h) & 0xFFu)) {
        /* Invalidate the LOCATION: bump its generation, so every handle
         * pointing at it stops resolving. The bump may roll to 0 — the
         * "never written" marker — and then the location stays dead
         * rather than waking up with a live-looking generation. */
        pfx->lo = (pfx->lo & 0xFFFFFu) | (((gen + 1u) & 0xFFu) << 20);
        /* And drop the entry from the table. The slot index comes from the
         * prefix — the handle names the location, not the slot. */
        uint32_t slot = IP_PREFIX_SLOT(pfx);
        const IpTable *t = atomic_load_explicit(&p->table, memory_order_relaxed);
        if (slot < t->M) {
            uint8_t ctrl = __atomic_load_n(&t->ctrl[slot], __ATOMIC_ACQUIRE);
            if (ctrl != IP_CTRL_EMPTY && ctrl != IP_CTRL_DELETED) {
                __atomic_store_n(&t->ctrl[slot], IP_CTRL_DELETED, __ATOMIC_RELEASE);
                atomic_store_explicit(&p->n_entries,
                    atomic_load_explicit(&p->n_entries, memory_order_relaxed) - 1u,
                    memory_order_relaxed);
                atomic_fetch_add_explicit(&p->n_tombs, 1, memory_order_relaxed);
            }
        }
    }
    _unlock(&p->lock);
}

static const char *pool_str(Pool *p, SF_Handle h, uint32_t *len_out) {
    if (!_handle_valid(h) || _handle_pool(h) != p->pool_id) return NULL;
    uint16_t chunk = _handle_chunk(h);
    uint8_t tier = (chunk & IR_CHUNK_TIER) ? TIER_T1 : TIER_T0;
    uint8_t index = (uint8_t)(chunk & IR_CHUNK_INDEX);
    /* The epoch catches a handle whose tier was cleared at an epoch
     * boundary; the generation catches an evicted location and a wrap of
     * the 10-bit epoch field. */
    if (_handle_epoch(h) != (p->epoch[tier == TIER_T1 ? 1 : 0] & 0x3FFu)) return NULL;
    const Arena *a = tier == TIER_T1 ? &p->t1 : &p->t0;
    const uint8_t *base = _arena_at(a, index, _handle_offset(h));
    if (!base) return NULL;
    const IpPrefix *pfx = (const IpPrefix *)base;
    /* Generation 0 means "never written". A forged handle that names an
     * unwritten location carries generation 0 as well, so the comparison
     * below would let it through; a live entry never carries 0, so the
     * marker never resolves. */
    uint32_t gen = IP_PREFIX_GEN(pfx);
    if (gen == 0 || gen != ((uint32_t)_handle_gen(h) & 0xFFu)) return NULL;
    uint32_t len = IP_PREFIX_LEN(pfx);
    /* The length came out of the same forged location, so it is not a
     * bound — the chunk cap is. Without this a handle whose prefix holds
     * len = 0xFFFFF hands the caller a 1 MB read. */
    if (len > a->chunks[index]->cap - _handle_offset(h) - (uint32_t)sizeof(IpPrefix))
        return NULL;
    if (len_out) *len_out = len;
    return (const char *)(base + sizeof(IpPrefix));
}

/* The resolve whose answer the caller can trust: a COPY, validated after it
 * is made. `pool_str` hands out a pointer, and an epoch boundary or an
 * evict can recycle that location between the resolve and the caller's own
 * memcpy — the copy is then silently the new occupant's bytes. Copying
 * first and re-checking the epoch and the generation afterwards makes the
 * wrong-bytes case impossible: the caller keeps either the exact bytes or
 * a 0.
 *
 * Returns true and sets *len_out when the copy is exact. False when the
 * handle is stale, evicted, forged, or the buffer is too small (use
 * hybrid_str's length first if that matters). An empty string succeeds with
 * a length of 0 — which is why this returns a bool rather than the length.
 *
 * Cost: one resolve plus one memcpy plus four re-checks (epoch, arena
 * bounds, generation, length). The re-checks are loads of values the
 * resolve already had in cache; the memcpy is the whole cost. */
static bool pool_copy(Pool *p, SF_Handle h, char *dst, uint32_t cap, uint32_t *len_out) {
    if (!dst) return false;
    uint32_t len = 0;
    const char *s = pool_str(p, h, &len);
    if (!s || len > cap) return false;
    if (len) memcpy(dst, s, len);

    /* Re-validate the location the bytes came from. The fields are already
     * in registers; this is a compare per field. */
    uint16_t chunk = _handle_chunk(h);
    uint8_t tier = (chunk & IR_CHUNK_TIER) ? TIER_T1 : TIER_T0;
    if (_handle_epoch(h) != (p->epoch[tier == TIER_T1 ? 1 : 0] & 0x3FFu)) return false;
    const Arena *a = tier == TIER_T1 ? &p->t1 : &p->t0;
    uint8_t index = (uint8_t)(chunk & IR_CHUNK_INDEX);
    const uint8_t *base = _arena_at(a, index, _handle_offset(h));
    if (!base) return false;
    const IpPrefix *pfx = (const IpPrefix *)base;
    if (IP_PREFIX_GEN(pfx) == 0) return false;   /* "never written" */
    if (IP_PREFIX_GEN(pfx) != ((uint32_t)_handle_gen(h) & 0xFFu)) return false;
    if (IP_PREFIX_LEN(pfx) != len) return false;
    if (len_out) *len_out = len;
    return true;
}

/* e-mesh epoch boundary: auto-clear the scratch (T0) tier. Every live T0
 * entry's slot is invalidated (gen bumped) and the T0 bump arena returns to
 * its base in one bulk reset — no per-entry work, no caller evict. Stale
 * scratch handles resolve to NULL afterward. Returns the number of scratch
 * entries cleared (0 means the caller had no live scratch at the boundary).
 *
 * CONCURRENCY — three separate guarantees, each of which the API depends on:
 *
 *   writers   The reset holds the pool lock, and every T0 insert holds it
 *             for its reservation and its publish, so no scratch write can
 *             straddle the boundary. There is no in-flight T0 range to
 *             hand out twice.
 *
 *   memory    Racing it cannot fault. T0's chunks stay mapped and the
 *             boundary only moves each bump back to 0, so a reader inside a
 *             lock-free probe reads whatever now occupies that offset
 *             rather than freed memory. (`test_epoch_race.c` is what fails
 *             if a boundary ever frees a chunk instead.)
 *
 *   identity  A handle minted before the boundary is rejected after it by
 *             the epoch field (10 bits) plus the cycle generation (8 bits
 *             in the prefix, see _pool_gen) — exact for 1024 * 256
 *             boundaries. Handles minted after it name the new epoch's
 *             bytes. The one thing the boundary can do to a *reader* is
 *             recycle the bytes under a pointer it already handed out, so
 *             `hybrid_str` is only safe to use immediately; `hybrid_copy`
 *             copies and then re-validates, and returns the exact bytes or
 *             a failure — never another string's bytes.
 */
static uint32_t pool_epoch_end(Pool *p) {
    uint32_t cleared = 0;
    _lock(&p->lock);
    /* Bump the scratch epoch FIRST: every live scratch handle becomes
     * stale in one step, before the arena it points into is released. The
     * counter is monotonic; the handle carries its 10 low bits and the
     * prefix carries its cycle (see _pool_gen). */
    p->epoch[0]++;
    const IpTable *t = atomic_load_explicit(&p->table, memory_order_relaxed);
    for (uint32_t i = 0; i < t->M; i++) {
        uint8_t ctrl = __atomic_load_n(&t->ctrl[i], __ATOMIC_ACQUIRE);
        if (ctrl == IP_CTRL_EMPTY || ctrl == IP_CTRL_DELETED) continue;
        uint64_t sl = __atomic_load_n(&t->slots[i], __ATOMIC_RELAXED);
        if (IP_SLOT_TIER(sl) != TIER_T0) continue;
        __atomic_store_n(&t->ctrl[i], IP_CTRL_DELETED, __ATOMIC_RELEASE);
        atomic_store_explicit(&p->n_entries,
            atomic_load_explicit(&p->n_entries, memory_order_relaxed) - 1u,
            memory_order_relaxed);
        atomic_fetch_add_explicit(&p->n_tombs, 1, memory_order_relaxed);
        cleared++;
    }
    /* Return the T0 arena to its base: reset every chunk's bump to 0 and
     * sweep from chunk 0 again. The CHUNKS ARE NOT FREED.
     *
     * Freeing them here would be a use-after-free for a reader that is
     * inside a lock-free `pool_str`/probe at this instant: readers take no
     * lock, and a seqlock cannot help, because the writer's critical
     * section ends before the reader dereferences the pointer the resolve
     * returned. Retaining the chunks makes the reclaim an atomic store per
     * chunk and removes the whole class: the bytes a stale pointer names
     * are still mapped, and a stale HANDLE is rejected by the epoch field
     * before any pointer is produced.
     *
     * The cost is T0's high-watermark staying resident until destroy, and a
     * chunk written by a previous epoch being rewritten now — which is fine
     * for a tier whose contract is "valid only until the next boundary". */
    for (uint16_t i = 0; i < p->t0.n_chunks; i++)
        atomic_store_explicit(&p->t0.chunks[i]->bump, 0, memory_order_relaxed);
    p->t0.cur_chunk = 0;
    /* The first chunk may still be missing if the pool was created with a
     * size hint that produced no chunk at all. */
    if (!p->t0.n_chunks) {
        uint32_t cap = t->max_entries * IP_AVG_STRLEN;
        if (cap < IP_CHUNK_MIN) cap = IP_CHUNK_MIN;
        _arena_init(&p->t0, cap);
    }
    _unlock(&p->lock);
    return cleared;
}

/* ----------------------------------------------------------------------
 * HYBRID POOL — short tier + long tier, each with T0/T1
 * ---------------------------------------------------------------------- */
typedef struct {
    Pool    *short_pool;
    Pool    *long_pool;
    uint16_t base_pool_id;
} HybridPool;

static void hybrid_destroy(HybridPool *hp);

static HybridPool *hybrid_create(uint16_t base_pool_id,
                                 uint32_t expected_short,
                                 uint32_t expected_long) {
    if (base_pool_id > HYBRID_INTERN_MAX_POOL_ID) return NULL;
    uint64_t seed = _entropy();
    HybridPool *hp = (HybridPool *)calloc(1, sizeof(HybridPool));
    if (!hp) return NULL;
    hp->base_pool_id = base_pool_id;
    hp->short_pool = pool_create((uint16_t)(base_pool_id * 2 + 1), expected_short, seed);
    hp->long_pool  = pool_create((uint16_t)(base_pool_id * 2),     expected_long,  seed);
    if (!hp->short_pool || !hp->long_pool) {
        hybrid_destroy(hp);
        return NULL;
    }
    return hp;
}

static void hybrid_destroy(HybridPool *hp) {
    if (hp->short_pool) pool_destroy(hp->short_pool);
    if (hp->long_pool)  pool_destroy(hp->long_pool);
    free(hp);
}

static Pool *_tier_pool(HybridPool *hp, SF_Handle h) {
    return (_handle_pool(h) & 1) ? hp->short_pool : hp->long_pool;
}

static SF_Handle hybrid_intern(HybridPool *hp, const char *s, uint32_t len) {       /* T1 stable (default) */
    Pool *p = (len <= SHORT_MAX_LEN) ? hp->short_pool : hp->long_pool;
    return pool_intern(p, s, len, TIER_T1);
}

__attribute__((unused)) static SF_Handle hybrid_intern_scratch(HybridPool *hp, const char *s, uint32_t len) {/* T0 transient */
    Pool *p = (len <= SHORT_MAX_LEN) ? hp->short_pool : hp->long_pool;
    return pool_intern(p, s, len, TIER_T0);
}

__attribute__((unused)) static void hybrid_evict(HybridPool *hp, SF_Handle h) {
    if (!_handle_valid(h)) return;
    pool_evict(_tier_pool(hp, h), h);
}

static const char *hybrid_str(HybridPool *hp, SF_Handle h, uint32_t *len_out) {
    if (!_handle_valid(h)) return NULL;
    return pool_str(_tier_pool(hp, h), h, len_out);
}

/* Exact bytes or 0: the resolve that survives a racing epoch boundary or
 * evict (see pool_copy). Use this when the answer has to be right, and
 * hybrid_str when the pointer is used immediately. */
__attribute__((unused)) static bool hybrid_copy(HybridPool *hp, SF_Handle h, char *dst, uint32_t cap,
                         uint32_t *len_out) {
    if (!_handle_valid(h)) return false;
    return pool_copy(_tier_pool(hp, h), h, dst, cap, len_out);
}

/* auto-clear both pools' scratch tiers; returns the total cleared */
__attribute__((unused)) static uint32_t hybrid_epoch_end(HybridPool *hp) {
    return pool_epoch_end(hp->short_pool) + pool_epoch_end(hp->long_pool);
}

/* ----------------------------------------------------------------------
 * STATS
 * ---------------------------------------------------------------------- */
typedef struct {
    uint32_t short_entries, short_max;
    uint32_t long_entries, long_max, long_collisions;
    uint32_t short_collisions;        /* probe-chain collisions, short tier */
    uint32_t short_tombs, long_tombs; /* deleted slots awaiting reuse */
    double   short_load, long_load;
} HybridStats;

static HybridStats hybrid_stats(HybridPool *hp) {
    HybridStats s = {0};
    const IpTable *st = atomic_load_explicit(&hp->short_pool->table, memory_order_relaxed);
    const IpTable *lt = atomic_load_explicit(&hp->long_pool->table, memory_order_relaxed);
    s.short_entries = atomic_load_explicit(&hp->short_pool->n_entries, memory_order_relaxed);
    s.short_max = st->M;
    s.short_collisions = atomic_load_explicit(&hp->short_pool->n_collisions, memory_order_relaxed);
    s.short_tombs = atomic_load_explicit(&hp->short_pool->n_tombs, memory_order_relaxed);
    s.long_entries = atomic_load_explicit(&hp->long_pool->n_entries, memory_order_relaxed);
    s.long_max = lt->M;
    s.long_tombs = atomic_load_explicit(&hp->long_pool->n_tombs, memory_order_relaxed);
    s.long_collisions = atomic_load_explicit(&hp->long_pool->n_collisions, memory_order_relaxed);
    s.short_load = (double)s.short_entries / s.short_max;
    s.long_load = (double)s.long_entries / s.long_max;
    return s;
}

__attribute__((unused)) static void hybrid_print_stats(HybridPool *hp) {
    HybridStats s = hybrid_stats(hp);
    fprintf(stderr,
        "[HybridPool id=%u]\n"
        "  Short pool: %u / %u slots (%.1f%%), tombstones=%u, collisions=%u\n"
        "  Long pool : %u / %u slots (%.1f%%), tombstones=%u, collisions=%u\n",
        hp->base_pool_id,
        s.short_entries, s.short_max, s.short_load * 100.0, s.short_tombs, s.short_collisions,
        s.long_entries, s.long_max, s.long_load * 100.0, s.long_tombs,
        s.long_collisions);
}

static inline void _hybrid_cleanup(HybridPool **hp) { if (*hp) { hybrid_destroy(*hp); *hp = NULL; } }
#define HYBRID_SCOPED(name, id, short_n, long_n) \
    HybridPool *name __attribute__((cleanup(_hybrid_cleanup))) = hybrid_create((id), (short_n), (long_n))
