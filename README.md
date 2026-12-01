# PlumsHash

Fast 64-bit non-cryptographic hash. Single-file C, header-only, zero
dependencies, MPL-2.0.

- **Fast** — 5 empirically-selected paths; best-in-class latency to ~256B,
  dominates throughput at 2KB+ (see [Benchmarks](#benchmarks-vs-the-field))
- **Clean** — one function, one header, unaligned-safe, works on any length
  including 0, no globals, no allocation, no platform-specific code
- **Verified** — SMHasher full battery (all 15 groups) + standalone quality
  gates (see [Testing](#testing))
- **Ships with** — two table structures on the same hash, in `structures/`:
  `hybrid_intern.h`, a string-intern pool (lock-free reads, zero-copy
  `str()`, stable + epoch-scratch tiers), and `plummap.h`, a key → value map
  (see [structures/hybrid_intern.h](#structureshybrid_internh--string-interning-on-plumshash) and
  [structures/plummap.h](#structuresplummaph--the-key--value-table))

  Repo layout: `plumshash.h` and `plumudp.h` at the root, every table
  structure in `structures/`, every benchmark in `bench/`.

## Quick start

```c
/* main.c */
#define PLUMSHASH_IMPLEMENTATION   /* compile the hash into this TU */
#include "plumshash.h"
#include <stdio.h>

int main(void) {
    const char *key = "hello, world";
    uint64_t h = plumshash(key, 13, 0);
    printf("plumshash v%s: %016llx\n", PLUMSHASH_VERSION,
           (unsigned long long)h);
    return 0;
}
```

```sh
cc -O3 -march=native -o main main.c   # or: clang
./main
```

That's the whole integration: copy `plumshash.h` into your project (or add
this repo to your include path) and define `PLUMSHASH_IMPLEMENTATION` in
exactly one translation unit.

## API

```c
uint64_t plumshash(const void *buf, size_t len, uint64_t seed);
```

| Parameter | Meaning |
|-----------|---------|
| `buf`     | key bytes; may be `NULL` when `len == 0`, may be unaligned |
| `len`     | key length in bytes; any value including 0 |
| `seed`    | 64-bit seed; `seed == 0` is fine (no all-zero fixed point) |

Returns a 64-bit hash. Same `(buf, len, seed)` always returns the same
value; different seeds or lengths produce unrelated hashes. Not
cryptographic — do not use for passwords, signatures, or MACs.

Version macros are defined in the header:
`PLUMSHASH_VERSION_MAJOR` / `_MINOR` / `_PATCH` and `PLUMSHASH_VERSION`
(`"1.3.0"`). `hybrid_intern.h` carries the same macro shape
(`HYBRID_INTERN_VERSION*`, currently `"2.0.0"` — it first shipped in
PlumsHash v1.2.0).

## Design (4 regions)

One hash function, four paths selected from measured crossover points on
the benchmark hardware (AArch64 Snapdragon, clang -O3 -march=native):

| len | Path | Rationale |
|-----|------|-----------|
| <= 3 | xxh3-style tiny | single-width mul, 2-mul chain, no seed premix |
| 4-16 | rapidhash-style mum tiny | 3-mul mum chain; passes the strict SMHasher BIC on 11-byte keys (the xxh3-style 9-16B fold fails it) |
| 17-112 | xxh3-style mid | independent mix16B pairs (ILP); wins 20-45% latency over serial mum chains |
| > 112 | mum 3-lane | wyhash >16B structure, 48B blocks, 3 parallel lanes. Since v1.4.0 this covers EVERY length above 112B: the rotr23 7-lane path that used to take over at 385B is removed — it mixed the data with rotations only, which is GF(2)-linear (see below) |

Provenance: the <=112B paths mirror xxh3's short-key functions
(BSD-2-Clause, Yann Collet) and rapidhash's tiny mum path (MIT, Nicoshev);
the >112B path mirrors wyhash's 3-lane >16B structure (Unlicense,
Wang Yi). All constants are plumshash-family. The xxh3-derived mid path
inherits xxh3's documented seed-dependent multicollision property
(17-112B, multiplication by zero).

### The bulk region: why the rotr23 path is gone (v1.4.0)

The `>384B` path used to be a plumshash fast-path port — a rotr23 7-lane
kernel (168B unroll) whose lane step was `L = rotr23(L ^ v)`: rotations
only, so **linear in the data over GF(2)**. The mum per lane ran *after*
the linear kernel, so it could not undo the linearity. The consequence,
measured on this device for every base key and every seed:

- two keys that differ in ONE flipped bit each — bit `b` of word `w` versus
  bit `(b+41) mod 64` of word `w+7` — hashed the **same**: 40320/40320
  pairs at 392B, 65280/65280 at 600B, 116160/116160 at 1024B;
- the 4.9M keys of a 392B buffer with <=2 set bits mapped onto **100,577**
  hashes (2.04%), the largest bucket holding 9,408 of them. The count was
  the same at 600B and 1024B: 7 lanes x 64 bit positions give only 448
  distinct columns, and C(449,2)+1 = 100,577 classes.

That is a hash-flooding primitive for any table holding keys over 384B
(`plummap.h` allows 1MB keys), and the repo's own gate could not see it:
`test_comb16` stops at 352B, below the old 384B boundary. `test_bulk`
(now in the gate) covers the region the old gate missed — it fails
against the v1.2.0 header (7 failures) and passes against this one.

The fix is not to patch the lane step but to hand the whole range to the
mum path, which is nonlinear by construction (one multiply per 16B). It is
also **faster** than the rot path was, because the rot path paid a fixed
per-call cost (7-lane init + 7-mum delinearization + compression tree +
4-round finalizer) that the mum path does not have. Measured here
(interleaved, min-of-10, same buffers):

| len | v1.2.0 rot | v1.4.0 mum | ratio |
|-----|-----------|-----------|-------|
| 392B | 41.3 ns | 38.2 ns | 0.93x (faster than before) |
| 512B | 45.7 ns | 48.6 ns | 1.06x |
| 1KB | 69.5 ns | 91.0 ns | 1.31x |
| 4KB | 208 ns | 356 ns | 1.71x |
| 64KB | 2985 ns | 5562 ns | 1.86x |
| 1MB | 47389 ns | 88945 ns | 1.88x |

What is given up: the rot path sustained ~22GB/s on long keys here, the
mum path ~11.8GB/s. The alternative — keeping rot and making its lane
step nonlinear with a position-keyed 32x32 multiply per word — fixes the
collapse too, but costs 2.2x-3.4x on long keys, so widening the mum region
is the better trade.

Boundary tuning (min-of-15, variants rotated per rep, core-pinned) is
unaffected by this change; only the region above 384B moved.

## structures/hybrid_intern.h — string interning on PlumsHash

The second header in the repo: an intern pool keyed by the same hash, built
around two tiers of **storage** and two tiers of **lifetime**.

| Tier | Call | Lifetime |
|------|------|----------|
| T1 stable (default) | `hybrid_intern(hp, s, len)` | until `hybrid_destroy` |
| T0 scratch | `hybrid_intern_scratch(hp, s, len)` | until the next `hybrid_epoch_end(hp)` — bulk-cleared: no per-entry work, no caller evict |

Strings are routed by size (`len <= SHORT_MAX_LEN`, default 48) into a short
or a long pool; each pool carries its own T0/T1 pair and its own arena. All
string bytes live in immutable bump arenas, so `hybrid_str()` is zero-copy —
it returns a pointer, valid until pool destroy (T1) or the epoch boundary
(T0). Reads are lock-free, writes are serialized by a per-pool spinlock (the
critical sections are a slot claim, an arena chunk append or a table rebuild,
so a futex round trip costs more than the work it protects; the string copy
itself runs *outside* the lock, into a range reserved with an atomic bump), and a
handle is an opaque 64-bit **location** — `{magic | pool | epoch | gen |
chunk | offset}` (`SF_Handle`, `SF_NULL`) — that names a spot in the arena, not
a slot in the table. A lookup therefore touches the arena only: the table is
never read, and a lookup is one memory access. An evicted, epoch-cleared, or
wrong-pool handle resolves to `NULL` — never to torn data. A handle is
opaque: do not read it as a float (it is not NaN-boxed any more).

### API

| Function | Notes |
|----------|-------|
| `HybridPool *hybrid_create(uint16_t base_pool_id, uint32_t expected_short, uint32_t expected_long)` | size hints, not limits; pool ids derive from `base_pool_id`; returns `NULL` when `base_pool_id > HYBRID_INTERN_MAX_POOL_ID` (4095) or when a hint exceeds `HYBRID_INTERN_MAX_ENTRIES` (1M entries per pool) |
| `SF_Handle hybrid_intern(HybridPool*, const char *s, uint32_t len)` | T1 stable — dedup, lives until destroy |
| `SF_Handle hybrid_intern_scratch(HybridPool*, const char *s, uint32_t len)` | T0 — dropped in bulk at the epoch boundary |
| `const char *hybrid_str(HybridPool*, SF_Handle, uint32_t *len_out)` | zero-copy; `len_out` may be `NULL`; `NULL` return = stale/invalid handle |
| `bool hybrid_copy(HybridPool*, SF_Handle, char *dst, uint32_t cap, uint32_t *len_out)` | copies, then re-validates: exact bytes or `false`, never another string's bytes |
| `uint32_t hybrid_epoch_end(HybridPool*)` | clears both scratch tiers, returns entries cleared |
| `void hybrid_evict(HybridPool*, SF_Handle)` | explicit single-entry drop |
| `void hybrid_destroy(HybridPool*)` | frees both tiers and their arenas |
| `HybridStats hybrid_stats(HybridPool*)`, `hybrid_print_stats(HybridPool*)` | entries/max/load per tier, long-pool collisions |
| `HYBRID_SCOPED(name, id, short_n, long_n)` | block-scoped pool via the `cleanup` attribute |

### Safety and lifetime limits

- Handles are validated before any access. A handle whose pool, epoch, tier or
  generation does not match resolves to `NULL`; eviction treats a stale handle
  as a no-op. The generation belongs to the *location* (an eviction bumps it),
  the epoch to the *tier* (an epoch boundary bumps it).
- Intern lengths are 32-bit, and a string must fit inside one arena chunk.
  Chunks are capped at 1 MB (`IP_CHUNK_MAX`) because the handle's offset is
  20 bits and is relative to the chunk, so the usable maximum is
  **1 MB - 8** (the 8-byte arena prefix). Longer strings, and null pointers
  with a non-zero length, are rejected with `SF_NULL`. The cap applies to the
  FIRST chunk too: it used to be sized from the pool's entry-count hint
  (3.2 MB for a 100k-entry pool), which overflowed the 20-bit offset and made
  every handle past the 1 MB mark resolve to the WRONG string.
- The size hints passed to `hybrid_create()` are bounded by
  `HYBRID_INTERN_MAX_ENTRIES` (1M entries per pool). A larger hint returns
  `NULL` instead of sizing a table from an overflowed product.
- `hybrid_epoch_end()` is a reclamation boundary for T0 storage, and the
  boundary takes the pool lock, so no scratch write can straddle it. It does
  not free memory: the chunks stay mapped and each bump returns to base,
  which is what makes a racing lock-free *read* sound instead of a
  use-after-free. What the boundary can still do is recycle the bytes under a
  pointer `hybrid_str()` already handed out, so that pointer must not be used
  across a boundary. Use `hybrid_copy()` when readers and boundaries
  overlap: it copies first and re-checks the epoch and generation afterwards,
  so the caller gets the exact interned bytes or a failure.
- Handle identity is exact for 1024 × 256 epoch boundaries: the epoch is 10
  bits in the handle and the wrap is carried by an 8-bit cycle generation
  stamped into the entry (`_pool_gen`). Past that, an old handle can alias a
  live one — a documented bound rather than a silent reset, which is what a
  12-bit counter compared against a 10-bit field used to give after 1024
  boundaries (every newly minted scratch handle failed its own check).
- An insert reserves its arena range **outside** the pool lock — that is what
  lets the string copy scale — and hands the range back with a
  compare-exchange when the string turns out to have been interned while it
  waited for the lock. The reclaim only ever cancels the chunk's *tail*, so a
  reservation with another one above it is left alone: the worst case is one
  wasted range per lost race, not one per attempt (`unreserve_phase` in
  `test_mt_chunk` pins all four cases: tail reclaimed, tail reused, non-tail
  left alone, double unreserve a no-op).
- Deleting a slot leaves a **tombstone**: the probe chain runs past it, so a
  string sitting further down the same chain is still found after a
  neighbouring entry is evicted or cleared at an epoch boundary (a plain
  "free" would cut the chain and the re-intern would create a duplicate). The
  next insert on that chain reuses the deleted slot, so evict/intern churn
  does not grow the table. `hybrid_stats()` reports live entries and
  tombstones separately, so the load figure is the truth.
- The table stays healthy on its own: it **doubles** when the live entries
  pass 75%, and it **compacts** (rebuilds at the same size, with only the
  live entries) when deleted slots outnumber the live ones and pass a
  quarter of the table. Both re-place every live entry, re-hashing each from
  its bytes. That is possible only because a handle names an arena location
  and never a table slot — no handle is invalidated when the table is
  rebuilt, so entries can move freely. The old table arrays are retired
  rather than freed (a lock-free probe may still be reading them) and
  released when the pool is destroyed, so a pool that has rebuilt holds up
  to twice its table in retired arrays. Deleted slots are reused by later
  inserts in the meantime.
- Every interned string carries an 8-byte arena prefix in front of its bytes:
  the length, the generation, and the table slot that holds it (the handle
  names the location, so the table needs the back-pointer for eviction).
  The arena therefore costs ~8–24 B more per string depending on the length;
  `IP_ARENA_ALIGN` (16) sets the granularity. The prefix shares a cache line
  with the start of the string, so a lookup reads the length and the data
  from one line.

### Quick start

```c
#define PLUMSHASH_IMPLEMENTATION
#include "structures/hybrid_intern.h"

HybridPool *hp = hybrid_create(1, 4096, 1024);   /* id, short/long size hints */
SF_Handle h    = hybrid_intern(hp, "user:42", 7); /* T1 — lives until destroy */

uint32_t    len;
const char *s = hybrid_str(hp, h, &len);          /* zero-copy */

SF_Handle tmp = hybrid_intern_scratch(hp, "req-17", 6);  /* T0 */
hybrid_epoch_end(hp);                             /* bulk-clears T0 */
assert(hybrid_str(hp, tmp, NULL) == NULL);        /* stale after the boundary */

hybrid_destroy(hp);
```

Compile: `-O3 -std=c11 -march=native` (no pthread needed — the pool's lock is
a spinlock). On AArch64, add `-mno-outline-atomics`: the compiler otherwise
outlines every atomic read-modify-write into a helper call, and the insert
path does three of them. Tuning knobs are `#ifndef`-
guarded at the top of the header: `SHORT_MAX_LEN` (48), `LONG_LOAD_NUM` /
`LONG_LOAD_DEN` (3/4), `IP_AVG_STRLEN` (32), `IP_CHUNK_MIN` (256 KB),
`LONG_MAX_CHUNKS` (256), `IP_ARENA_ALIGN` (8).

Gate: `test_hybrid` — single-thread roundtrip/dedup/boundary sizes, 8 threads
interning the same set concurrently (one handle per string, no duplicate
intern), evict/gen invalidation, and evict-during-resolve (TOCTOU) churn
against a small pool. `test_hybrid_security` adds malformed-handle,
full-width-length, oversized-length, pool-id, and AVX2 boundary regressions
under ASan/UBSan. `test_hybrid_lifecycle` covers the delete semantics:
tombstoned slots keep the probe chain intact (dedup survives an eviction),
the next insert reuses the deleted slot, evict/intern churn never exhausts
the table, and stale handles resolve `NULL`. `test_mt_chunk` is the one test
that must run on a plain (non-ASan) build: 8 threads intern 480k disjoint
strings into a pool whose first chunk is deliberately small, so the arena's
chunk boundary is crossed under contention; every handle is then resolved and
its bytes recomputed. It is the regression test for the insert path taking
any part of the arena's chunk bookkeeping outside the lock (see §4.5 of the
spec) — ASan serialises timing and hides that window. See [Testing](#testing).

### Intern pool vs a Swiss table

`bench_swiss` runs the pool and a hashbrown-style Swiss table in the same
process, on the same strings, with the same hash — so the comparison isolates
the *table*, not the hash function. The Swiss table is single-threaded and
unsafe: it has no lock, no atomics, and no handle. The pool has all three.

100k interned strings, 31 bytes each, AArch64 phone, `make bench_swiss`
(clang -O3 `-march=native -mno-outline-atomics` — see the Makefile note on why
the atomics are inlined), 14 interleaved runs; the ratio is measured *inside*
one process, so the phone's clock drift hits both halves equally (the ratio
still moves by about +/-0.03 between runs). The run is pinned to CPU 0 — a
silver core on a big.LITTLE phone, which is slower but reproducible;
`BS_CPU=7 ./bench_swiss` pins a prime core instead, and the printed
`bench pinned_cpu=` line says which one a result came from. Do not compare
absolute ns across cores or across device states, only the in-process ratio:

| path | pool | Swiss table | ratio (pool / swiss) |
|------|------|-------------|----------------------|
| intern (insert) | **25.5 ns** | 27.2 ns | **0.93** — the pool is faster |
| intern (lookup, by name) | 13.5 ns | 12.5 ns | 1.05 — the Swiss table is ahead |
| resolve a handle to its bytes | **1.6 ns** | 12.5 ns | 0.13 — the pool is 8x faster |

Before this work the same three rows measured 30.6 ns (1.08x), 14.6 ns (1.16x)
and 1.6 ns: the insert went from slower than the Swiss table to faster than
it, and the by-name lookup closed about half of its gap.

At 200k entries — past the cache cliff, where the pool's 3x smaller slot array
(8 B/slot against the Swiss table's 24) starts to pay — the by-name lookup is
**22% faster** than the Swiss table (15.2 ns against 20.7 ns, ratio 0.78),
while the insert is 6% slower (36.5 ns against 33.7 ns): at that size the
insert is dominated by the arena writes, and the pool writes a prefix and
pads to the alignment where the Swiss table writes a key pointer.

The by-name lookup at 100k is the one path where the Swiss table is still
ahead, and the reason is structural: the Swiss table keeps the key pointer *in
the slot*, so its chain is ctrl -> slot -> bytes, while the pool's slot is 8
bytes and carries the arena *coordinates* (offset, chunk, tier, fingerprint),
so it needs one more dependent load — ctrl -> slot -> chunk data -> bytes.
Storing the pointer in the slot instead would need a 16-byte slot (two stores
per insert, and a table twice the size), which measures faster on the lookup
and slower on the insert; the 8-byte slot is the better balance, and it is
also the only one that can be published with a single atomic store.

Bench: `bench_hybrid` (`make bench`) measures the pool itself, not the hash.
The single-threaded and the multi-threaded sections are kept apart on purpose —
the first is per-operation latency for one caller (insert path, dedup path,
lock-free read path), the second is aggregate throughput for T callers sharing
one pool (the pool mutex's cost). A mutex change barely shows up in a
single-threaded run, and cache-locality work is invisible in a contended one.
`./bench_hybrid st` and `./bench_hybrid mt` run one section at a time; each
case prints one machine-readable `bench section=… case=… ns=… ops_s=…` line.

The exact-or-fail copy is measured there too, since a contract nobody prices
becomes a hidden budget: `hybrid_copy` costs **6.9-7.1 ns** for a 31-byte
string against 4.9-5.1 ns for the bare `hybrid_str` resolve at 100k entries
on the pinned silver core, i.e. the four re-checks plus the `memcpy` are
about **2 ns** on a short string. The `resolve`, `copy_exact` and
`copy_overhead` rows carry the same handles in the same shuffled order, so
the delta is the contract, not a different cache behaviour.

## structures/plummap.h — the key → value table

The pool cannot be a map. It answers "these bytes are THIS string" — an
identity, deduped, resolvable back to the bytes, with epochs and tiers — and
attaching a value to that identity needs a side table, a lock and a lifetime
policy that a plain map does not want. `plummap.h` is the second table
structure: the same probe (one ctrl byte per slot, a vector compare per probe
group, the tag from the top of the hash, tombstones reused on the insert path
only), pointed at a different question.

```c
#define PLUMSHASH_IMPLEMENTATION
#include "plumshash.h"
#include "structures/plummap.h"

PlMap *m = pl_map_new(1024);              /* expected size; grows at 3/4 */
pl_map_put(m, "cid", 3, 42, NULL);        /* keys are bytes, may contain NUL */
uint64_t v;
if (pl_map_get(m, "cid", 3, &v)) { /* v == 42 */ }
/* many keys at once: prefetch the ctrl groups, then resolve */
size_t found = pl_map_get_batch(m, keys, klens, vals, NULL, n);
pl_map_del(m, "cid", 3, NULL);            /* tombstone, reused by the next put */

PlMapIter it = { m, 0 };
const char *k; uint32_t klen; uint64_t val;
while (pl_map_next(&it, &k, &klen, &val)) { /* table order */ }
pl_map_free(m);
```

| | intern pool | plummap |
|---|---|---|
| question | which string is this? | what value is on this key? |
| slot | 8 B (arena coordinates) | 16 B (`loc` + `len|fp` + `value`) |
| keys | deduped, one copy per distinct string | copied once per key, on first insert |
| read | handle → bytes, zero-copy, lock-free | key → `uint64` |
| lifetime | T0 scratch / T1 stable, epochs | until `pl_map_free` |
| threads | lock-free reads, serialized writes | none (caller owns it) |

Keys are copied into a bump arena the map owns; a grow re-places the *slots*
and never the keys, because a slot names its key by arena coordinate rather
than by pointer. The arena keeps its chunks until destroy — the pool learned
that the hard way (see the epoch-boundary commit), and the map has no reason
to relearn it.

`make bench_map` runs it against a Swiss-style key → value map in the same
process: same hash, same probe, 32-byte slots against plummap's 16. 100k
keys of 31 bytes, pinned, median of per-repetition ratios over 5–7 ABBA
repetitions:

| path | ratio (plummap / Swiss map) |
|------|------------------------------|
| get (hit) | **0.83** — plummap ahead |
| put (new key) | **0.83** — plummap ahead |
| put (update existing) | 0.85–1.00 — a tie, and it moves with device state |
| get (miss) | **0.73** — plummap ahead |

The miss column is the interesting one: a 16-byte slot with only a tag has to
follow the arena pointer before it can reject a candidate, while the 32-byte
slot compares a stored 64-bit hash in place. Sharing one word between the
length (20 bits) and a 12-bit fingerprint closed most of that gap — without it
the miss ratio was 1.41 — and the remaining difference is the price of the
half-size slot, which is what makes the hit path win. Recorded as measured,
not tuned until it looks good: the next change has to beat these numbers.

Two more things were measured rather than assumed. First, `M` is no longer a
mask: a slot is found with `mulhi(h, M)`, so a table of 1M keys allocates 1.6M
slots (25.6 MB) instead of the next power of two (2.1M slots, 33.6 MB), and the
padding a mask forces is gone at every size that is not 2^n. The bucket is
computed from the *rotated* hash, because `_pl_tag` is the top 7 bits and a
plain `mulhi` takes its own bits from the top — bucket and tag became the same
bits and the tag stopped rejecting anything; measured cost of that bug: put
1.9x, miss 1.6x against the baseline.

Second, `pl_map_get_batch` hashes `PL_MAP_BATCH` (8) keys, prefetches the ctrl
group each one lands in, and only then resolves them, so 8 independent DRAM
chains are in flight instead of one. Same `_pl_scan` per key — the prefetch
just means the ctrl line is already there. 1M 16-byte keys: **81.7 ns/lookup
one at a time, 42.6 ns in batches of 8** (−48%). It is additive, so a caller
holding a single key keeps calling `pl_map_get`.

The map is single-threaded on purpose. A lock on every `get` would make it
slower than the Swiss table it is measured against, and its callers usually
own their map; wrap the calls that are actually shared rather than paying for
a lock nobody needed.

## structures/plumperfect.h — the perfect hash, and plumindex.h on top of it

`plumperfect.h` is the third table structure, and the only one that answers
"where is this key" without a probe: the slot is computed, not searched.

```c
#define PLUMSHASH_IMPLEMENTATION
#include "plumshash.h"
#define PLUMPERFECT_IMPLEMENTATION
#include "structures/plumperfect.h"

plumperfect pf;
if (plumperfect_build(&pf, keys, lens, n) == PLUMPERFECT_OK)
    size_t rank = plumperfect_index(&pf, key, keylen);   /* one multiply, one popcount */
plumperfect_free(&pf);
```

The table is three pieces: a bitmap of the n occupied slots out of m
(`m = 1.35n`), one packed displacement per cell (6 cells per key, 7 bits each),
and a popcount rank index over the bitmap. One multiply picks the cell, one
`mulhi(h + d·step, m)` picks the slot, one popcount turns the slot into a
rank in `[0,n)`. The hash constant is the same golden-ratio multiply the bulk
path already uses, so a key that has been hashed is never hashed twice.

| n=1M | bits/key | promoted | levels | lookup |
|---|---|---|---|---|
| default: `m=1.35n`, `W=7`, 6 cells/key, rank block 1 | **3.39** | 4.3% | 17 | ~23 ns |
| `-DPLUMPERFECT_RANK_BLOCK=8` | **2.74** | 4.3% | 17 | ~55 ns |
| `-DPLUMPERFECT_M_NUM=200 -DPLUMPERFECT_W=5` (what it cost before) | 3.93 | 1.3% | 14 | ~21 ns |
| `-DPLUMPERFECT_W=2 -DPLUMPERFECT_CELLS=2` | 4.64 | 37.5% | 20 | ~40 ns |

Where the bits go, and which knob moves them: `m/n` is the bitmap (1.35 of
3.39), `32/(64·rank_block)` is the rank index (0.68 at block 1, 0.08 at 8), and
`W/6` is the displacement (1.17). Two of the three were a round number until
this was measured. `m` used to be the next power of two at or above 2n, which
rounds 1.0×–2.0× (1.33× on average) and threw away up to 0.9 bits/key; the slot
reduction is a mulhi now, so `m` is exact and the ratio itself is tunable.
Below 1.35n the cells fill up faster than the bitmap shrinks and promotions
cost back what the bitmap saved. The rank block is a straight trade of memory
for popcounts: 8 puts the whole rank window inside one 64-byte line and is
worth 0.65 bits/key here, but this device charges ~5 ns per extra word scanned.

Building at 1.35n is the slow part — 200 ns/key against 79 at 2n, because
fuller cells need more displacement tries before they give up.

The third row is a stress test, not a configuration: at `W=2` only two of
three displacements fit and a third of the keys have to leave stage 1, which
is the cheapest possible exercise of the escape path. The escape path is why
the displacement is capped at all — the top code of the field is a tag, a
tagged cell sets no bits, and its keys go to a BBHash-style ladder of levels
(claim-unique slots, ~e^−1 placed per level). Capping costs ~0.5 bits/key on
the median cell and buys a bounded build: a cell that cannot be placed after
30 tries is promoted instead of scanned to exhaustion.

`pf_has_dup` walks the hashes once and returns `ERR_DUPKEY` for an equal
64-bit hash rather than building a table with a hole: equal hashes cannot get
distinct ranks. Same-key-and-length pairs collide by definition, so the
contract is "distinct bytes, distinct hashes" — same as everywhere else here.

### Two designs that were built, measured, and rejected

**A tower of φ powers.** φ^k is a unit mod 2^64, so `x ↦ x·φ^k` is a
bijection and the collision relation on the low bits is *identical* on every
level: a ladder of φ powers places 0% at level 1 forever. The high word is no
better for the opposite reason — `mulhi` drops the low bits, and the keys a
tower promotes are exactly the clusters that differ only in those bits. A
ladder has to avalanche (splitmix), so φ belongs in the leaf hash, once per
key, and never in the level constants.

**A 3-D cell matrix.** Three shift axes from a golden-like constant (plastic,
x³=x+1, for two dimensions) fit *no better* than a 1-D cell array at the same
cell count: 4.75 bits/key either way at 1M keys, and 3 multiplies per lookup
instead of 1. Occupancy is Poisson, and Poisson does not care about geometry.
φ in 3-D does not degrade, it collapses exactly to p² live cells, which shows
up as a placer that cannot place 64² of them.

## structures/plumindex.h — the index

The perfect hash places a key; it cannot reject one, because an absent key
still hashes into `[0,n)`. `plumindex.h` adds exactly that:

```c
#define PLUMINDEX_IMPLEMENTATION
#include "structures/plumindex.h"

plumindex ix;
plumindex_build(&ix, keys, lens, values, n, PLUMINDEX_STORE_KEYS);
void *v = plumindex_get(&ix, key, keylen);     /* NULL if absent */
size_t rank;
if (plumindex_find(&ix, key, keylen, &rank)) { /* present, rank known */ }
```

| n=1M | hash | whole index | get |
|---|---|---|---|
| hash-only (8 B hash per rank) | 3.39 bits/key | 16.4 B/key | 76 ns |
| exact (key pointer + length per rank) | 3.39 bits/key | 24.4 B/key | 108 ns |

Verification is 400× the size of the hash and dominates the lookup: the hash
is ~5 ns, the 8 MB array it has to touch is 30–90 ns on a phone. That is the
honest price of an index that means anything — table size, not hash quality.
Exact mode drops the hash array entirely (memcmp decides), which is why it
costs 16 B/key rather than 24.

`test_collide` runs the index against key sets built to collide:

| set (n=200k) | cell var/mean | promoted | bits/key | get |
|---|---|---|---|---|
| control, ordinary strings | 1.02 | 0.10% | 4.78 | 34 ns |
| 150 identical bytes + 6 digits | 1.01 | 0.09% | 4.78 | 80 ns |
| 8-byte counters (1 byte entropy) | 1.04 | 0.14% | 4.78 | 33 ns |
| 6 of 8 bytes shared | 1.00 | 0.13% | 4.78 | 34 ns |
| **all keys chosen into one cell** | **15.78** | **29.7%** | 6.09 | 18–47 ns |

The first four are the shapes real data takes, and the hash does not notice
them: a uniform multiplier over a mixed input does not care that the keys
share 150 bytes. The last one is an adversary with the implementation in
hand, selecting 200k keys (out of 1.2M scanned) that all land in cell 0. It
still builds — a third of the keys are promoted to the ladder, which costs
1.3 bits/key — and every lookup stays one probe. What it does not do is
degrade gracefully to scanning: the cost is paid as promotion at build time,
not as probe count at query time.

Both headers refuse to leave a broken table behind: a failed build
(`ERR_DUPKEY`, `ERR_NOMEM`) leaves the index queryable and empty, because a
half-built table that answers `NULL` for everything is a bug report, while one
that dereferences a freed array is a crash in the caller's process.

## structures/plumkw.h — the static keyword map

`plumkw.h` is the other lookup problem: a tokenizer holds 50–1000 keywords
that never change and asks about every identifier it scans. `plummap.h` is
built for the opposite case (keys arrive and leave out of an arena),
`plumindex.h` for arbitrary keys with exact verification, and both pay for
that generality — a hash, a table probe, then a `memcmp` against an arena
pointer.

```c
plumkw m;
plumkw_init(&m, 512);                       /* capacity is rounded up to 2^k */
plumkw_add(&m, "return", 6, KW_RETURN);     /* 0 = ok, -2 = full, -3 = dup */
const plumkw_slot *s = plumkw_get(&m, tok, len);
int id = s ? s->id : 0;
```

A slot is 16 bytes — four to a cache line — and the probe reads one word of
it per step:

| field | width | what it does |
|---|---|---|
| `lenfp` | 32 | `(len << 8) \| top byte of the hash`. One compare covers the length *and* an 8-bit fingerprint, so a probe rejects 65535 of every 65536 slots it touches without touching the key |
| `id` | 16 | the caller's id, `1..65535`. `0` means empty, which ends the probe chain — no separate occupancy byte |
| `head` | 64 | the first `min(8, len)` bytes, little-endian. For an identifier of eight bytes or fewer this *is* the key, so a hit needs no second load and no `memcmp` |

Keys longer than eight bytes keep a pointer in a second array, allocated
lazily on the first such key so the common case never pays for it. `head` is
assembled only once `lenfp` matches, so a miss never computes it.

| 232 keywords, aarch64 | hit | miss | table |
|---|---|---|---|
| `plumkw.h` | 13.7 ns | 13.5 ns | 8 KiB |
| `plummap.h` | 25.0 ns | 19.0 ns | 16 KiB |

Both numbers move ±30% between runs on this device (thermal); the ratio is
what repeats — 1.8× faster than `plummap.h` on hits, level with a good
`fp`-per-slot table on hits and ~3 ns behind it on misses, where its second
load (`id`, then `lenfp`) is one load more than a single-byte fingerprint.

The design decisions that are not obvious:

- **no Bloom filter in front.** Two bits per key saturate one 64-bit word at
  about 30 keywords, which is the size a tokenizer actually has. Measured on
  such a filter: it rejects 98% of absent keys at n=4, 50% at n=32, and 0% at
  n=232, for four operations on every lookup. The `lenfp` word rejects at
  1/65536 for the price of the load that was going to happen anyway.
- **errors instead of silence.** The keyword maps this was measured against
  drop the key after a fixed number of probes while still reporting a full
  count, and one of them refuses every first byte below `'_'` — that is all
  uppercase letters and all digits, so `Error` and `7seg` can never be
  found. `plumkw_add` returns `PLUMKW_ERR_FULL`, `_DUP`, `_LEN` (over
  16 MiB), `_ID` (`id == 0` is the empty marker) or `_ARG`, and the count is
  only incremented for keys that were stored.
- **length is part of the key.** `"if"` and `"ifx"` differ, an embedded NUL
  is data, and a 300-byte identifier is legal; `test_kw` checks all three.
- **rebuild per machine, never persist.** The little-endian packing of
  `head` and the 8-byte reads in the hash make the table byte-order
  dependent.

## plumudp.h — one datagram in, one datagram out

A reliable-UDP protocol puts fields in front of a payload — magic, type,
sequence, ack, window, length — and the receiver has to believe none of them
until it has checked them. Every classic wire bug lives on that boundary: a
length read out of a twenty-byte datagram, a `uint8_t` length truncating a
300-byte payload, a `memcpy` of a packed struct that is only right because
both ends were built by the same compiler.

28 bytes of overhead, little-endian, byte-at-a-time accessors instead of
packed structs:

| off | size | field |
|---|---|---|
| 0 | 4 | magic `PLUD` |
| 4 | 1 | version 1 |
| 5 | 1 | type — `DATA` / `ACK` / `NACK` / `PARITY` |
| 6 | 2 | flags, caller-defined |
| 8 | 4 | seq |
| 12 | 4 | ack |
| 16 | 2 | wnd |
| 18 | 2 | payload length |
| 20 | *n* | payload |
| 20+*n* | 8 | tag: `plumshash` over bytes `[0, 20+n)` |

```c
plumudp_pkt p = { .type = PLUMUDP_DATA, .seq = 7, .payload = msg };
p.plen = (uint16_t)len;
int n = plumudp_encode(buf, sizeof buf, &p);
if (n < 0) return plumudp_strerror(n);

plumudp_pkt q;
if (plumudp_decode(&q, buf, (size_t)n) == PLUMUDP_OK) use(q.payload, q.plen);
```

**The tag is last, not in the header.** Put it in the header and the bytes it
covers stop being contiguous — the payload has to be copied, or the hash has
to continue into it, and `plumshash` has no streaming entry point by design.
At the end, the tag covers one contiguous range: one hash call, no scratch
buffer.

**What the tag is and is not.** It catches accidental corruption with
probability 1-2⁻⁶⁴ and costs one pass at hash speed — 126.6 ns to decode a
1400-byte datagram against roughly 10 µs for the loopback syscall that
carries it. It is not a CRC: crc32 catches *every* burst of 32 bits or less
with certainty, which a 64-bit hash cannot promise. It is not a MAC: the
seed is public and `plumshash` is not a cryptographic construction, so a peer
who wants to forge a datagram can compute the tag. The protocol this was
measured against (the RUDP in `~/hex`) seals each packet with a crc32 over
the header and payload *then* a siphash-2-4 over the same bytes, which is the
shape to keep when the peer is hostile: cheap filter first, authentication
second.

**Decode refuses rather than repairs**, and refuses in both directions: a
length field shorter than the datagram is a truncation, one longer is a
second packet hidden inside this one, and a receiver that accepts 1200 bytes
for a 40-byte payload will happily frame the next two packets into it. Every
field is validated before it is used to compute an address; `payload` points
into the caller's buffer, so an accepted decode costs no copy.

`test_udp.c`: 299 checks — every size and type round-trips, the encoder
refuses one byte short of the buffer and any payload past the MTU, every
truncation from zero to a full datagram is refused, every single-bit flip in
a datagram is refused, 200k random byte corruptions are refused, a refused
decode leaves its input untouched, and re-encoding the same fields produces
the same bytes. Measured cost: 171.9 ns to encode and 126.6 ns to decode a
1400-byte datagram.

## examples/rudp — the protocol claims as tests

`examples/rudp/` is a worked consumer of the hash on an unreliable wire: a
systematic + Reed-Solomon frame, per-packet residual coding, NACK-driven
recovery, a measured RTO and a congestion window. `make rudp-test` runs it
under ASan/UBSan and is part of `make test`.

It exists because the version it replaces described a protocol its code did
not implement, and each of those defects is now a test rather than a
comment:

| claim in the old file | what the test does |
|---|---|
| "checksummed packets" | flips every bit of the covered region (header tail + payload) and requires detection; the old sum covered its own field, so `pkt_intact` rejects 100% of well-formed packets |
| "100% 2-loss recovery" | drops every pair of data packets, rebuilds them, compares bytes; the queue was two slots short of `k + n` and silently discarded both parity packets |
| "NACK triggers recovery" | `recover()` had no caller and chained the delta across the whole superframe, which makes a single lost packet unsolvable; now it is per packet and the 2x2 GF solve runs |
| "retransmit after RTO" | no timer consulted `retransmit_timeout_ms`; now the RTO follows the measured RTT, and the test waits for it |
| "congestion control" | `in_flight` counted one frame but decremented per ACK, and the window never closed; now it counts frames, halves on loss, and every stat counter is asserted |

Four deliberate mutations of the new file are run by
`sh examples/rudp/mutate.sh`, which asserts the suite catches each one. That
is what makes the table above a test and not a claim — a suite that passes
under a mutated implementation is not testing anything — checksum covering itself, a 64-slot queue, cross-packet
residual chaining, and an unvalidated `len` — and each one fails the test
(the last one by faulting, which is the over-read the check prevents).

The integrity check is `plumshash64` truncated to 32 bits by default; a CRC
gives burst guarantees a hash does not, so `-DRUDP_USE_PLUMSHASH=0` selects
CRC32. Neither is a MAC — that is written at the top of `rudp.c`, not left
for the reader to assume.

## Benchmarks vs the field

Methodology (`bench_compete.c`): two harnesses, order-randomized (size,
variant) pairs, min-of-3 per cell over shuffled reps. The tables below are
min-of-7 runs of that binary — `python3 bench/bench_min7.py --runs 7`, wired as
`make bench`. They are **unpinned**: pinning to one core (`make bench PIN=0`)
measured 1.5-3x *slower* here (0B 10.2 vs 3.0ns; 16KB 798 vs 283ns), because
the device's own background work shares that core and the scheduler can no
longer dodge it — check that pinning helps before publishing pinned numbers.
- **LATENCY** — serial seed dependency (hash-table lookup model), fixed buffer.
- **THROUGHPUT** — independent seeds over a rotating 4 MB chunk pool (bulk/ILP model).

Device: AArch64 Snapdragon (8-core), clang -O3 -march=native, 2026-09-11.

> **Noise caveat:** this SoC's `walt` governor drifts DVFS on a 10-100 ms
> scale, so absolute ns/op are not reproducible run-to-run — a stray boost or
> drift bin lands inside single measurements. Treat the field *ratios within a
> row* as the signal, not the absolute values, and read only margins larger
> than ~10% as real. Two artifacts below: the 96B and 255B latency rows, and
> the 4KB throughput row, where xxh3 measured 114.0ns on 2026-09-09 and 92.7ns
> on 2026-09-11 while every other cell in that row moved by less than 1%. The
> v1.1.0 improvement quoted in the Reading section is from an in-process
> interleaved harness (min-of-15, variants rotated per rep, core-pinned) that
> cancels this drift.
>
> **v1.4.0 note:** the `plums` column above 384B is from the pre-v1.4.0 rot
> path — that path is gone (see "The bulk region" above). On those sizes the
> mum path is faster than the rot path was below ~512B and 1.3-1.9x slower
> above it; the tables below were published before the change and have not
> been re-measured since (the device was busy when this was written).

### Latency (ns/op, lower is better)

| Size | plums | rapidhash | wyhash | xxh3 | t1ha2 |
|------|-------|-----------|--------|------|-------|
| 0B | 3.0 | 4.7 | 7.1 | 6.2 | 5.0 |
| 1B | 6.2 | 7.1 | 7.1 | 4.8 | 7.3 |
| 3B | 5.9 | 7.1 | 7.1 | 6.7 | 5.2 |
| 4B | 5.7 | 9.1 | 7.2 | 9.2 | 5.0 |
| 8B | 6.7 | 7.5 | 7.2 | 9.7 | 5.2 |
| 12B | 6.7 | 9.1 | 7.2 | 5.6 | 7.6 |
| 16B | 6.7 | 7.5 | 7.2 | 6.6 | 8.9 |
| 17B | 7.5 | 6.8 | 6.7 | 7.4 | 8.3 |
| 24B | 6.3 | 9.5 | 9.5 | 5.3 | 11.6 |
| 32B | 7.5 | 6.8 | 9.3 | 5.6 | 11.9 |
| 47B | 6.7 | 8.4 | 11.8 | 8.9 | 16.1 |
| 48B | 9.0 | 11.7 | 11.0 | 8.9 | 10.1 |
| 64B | 6.5 | 15.3 | 10.9 | 6.9 | 12.9 |
| 96B | 10.4 | 13.3 | 13.4 | 10.4 | 14.8 |
| 112B | 12.0 | 21.8 | 10.1 | 12.1 | 18.8 |
| 128B | 19.1 | 13.6 | 15.5 | 10.3 | 12.3 |
| 160B | 18.6 | 13.2 | 11.1 | 26.8 | 19.2 |
| 192B | 20.0 | 23.0 | 13.1 | 19.0 | 21.4 |
| 224B | 20.6 | 27.2 | 17.6 | 20.8 | 23.6 |
| 255B | 26.5 | 19.2 | 20.7 | 37.0 | 31.9 |
| 256B | 15.0 | 13.6 | 27.1 | 31.9 | 30.5 |
| 320B | 25.5 | 28.3 | 25.4 | 22.2 | 30.1 |
| 384B | 39.2 | 18.9 | 28.1 | 31.3 | 34.5 |
| 512B | 32.1 | 31.0 | 35.3 | 33.2 | 43.2 |
| 768B | 38.5 | 31.0 | 48.2 | 30.4 | 75.0 |
| 1KB | 43.1 | 31.5 | 43.2 | 69.8 | 77.9 |
| 2KB | 64.6 | 80.4 | 113.0 | 52.6 | 185.4 |
| 4KB | 108.0 | 206.7 | 170.8 | 144.1 | 287.1 |
| 8KB | 195.6 | 386.7 | 422.9 | 218.6 | 565.6 |
| 16KB | 283.4 | 566.9 | 834.6 | 523.6 | 1121.9 |

### Throughput (ns/op, lower is better)

| Size | plums | rapidhash | wyhash | xxh3 | t1ha2 |
|------|-------|-----------|--------|------|-------|
| 0B | 1.5 | 1.8 | 1.9 | 1.7 | 2.2 |
| 1B | 2.8 | 3.0 | 3.1 | 2.1 | 3.8 |
| 3B | 2.0 | 3.0 | 3.1 | 3.0 | 2.7 |
| 4B | 2.9 | 2.0 | 3.4 | 3.1 | 2.7 |
| 8B | 2.9 | 2.9 | 3.4 | 3.1 | 3.8 |
| 12B | 2.1 | 2.5 | 2.9 | 4.3 | 4.1 |
| 16B | 2.2 | 2.9 | 3.4 | 3.0 | 4.6 |
| 17B | 4.1 | 3.9 | 3.0 | 4.2 | 5.5 |
| 24B | 3.9 | 2.6 | 3.5 | 4.2 | 3.9 |
| 32B | 3.5 | 5.8 | 3.5 | 4.2 | 6.0 |
| 47B | 6.5 | 3.4 | 5.1 | 6.7 | 8.5 |
| 48B | 6.3 | 4.5 | 5.1 | 4.9 | 8.0 |
| 64B | 6.3 | 3.7 | 5.1 | 4.6 | 8.2 |
| 96B | 8.2 | 6.7 | 6.8 | 7.3 | 7.3 |
| 112B | 10.3 | 8.2 | 4.9 | 10.8 | 12.2 |
| 128B | 6.6 | 6.2 | 6.5 | 10.8 | 8.8 |
| 160B | 6.3 | 10.1 | 8.6 | 9.9 | 14.1 |
| 192B | 10.6 | 9.6 | 10.5 | 12.1 | 11.4 |
| 224B | 11.7 | 13.1 | 8.2 | 13.8 | 17.8 |
| 255B | 9.5 | 12.5 | 9.3 | 29.5 | 22.4 |
| 256B | 12.6 | 12.9 | 12.3 | 25.8 | 14.1 |
| 320B | 15.3 | 16.2 | 10.8 | 18.1 | 23.5 |
| 384B | 18.4 | 17.3 | 18.1 | 20.8 | 27.3 |
| 512B | 16.3 | 21.9 | 23.1 | 26.5 | 25.3 |
| 768B | 21.1 | 32.0 | 36.0 | 37.8 | 37.5 |
| 1KB | 24.7 | 25.6 | 40.6 | 39.1 | 69.5 |
| 2KB | 56.2 | 100.8 | 100.2 | 96.3 | 139.1 |
| 4KB | 100.1 | 142.6 | 203.2 | 92.7 | 278.3 |
| 8KB | 134.1 | 279.7 | 410.3 | 188.6 | 560.9 |
| 16KB | 329.9 | 556.6 | 828.2 | 521.4 | 1049.2 |

Reading: no variant wins everywhere, and the middle of the range is a scrum
inside the drift — read margins, not ranks.

- **0-16B latency**: lowest or tied-lowest in every row (0B 3.0 vs 4.7-7.1;
  4B 5.7 vs 5.0-9.2; 8B 6.7 vs 7.2-9.7).
- **1-32B**: a three-way scrum — plums, xxh3 and rapidhash land within
  ~1.5ns and the order flips between runs (1B: xxh3 4.8 vs plums 6.2 here;
  plums 5.9 vs xxh3 6.7 on 2026-09-09).
- **47-112B latency**: leader in every row (47B 6.7 vs 8.4-16.1; 112B 12.0),
  the exception being wyhash's 10.1 at 112B.
- **bulk 8KB-16KB**: ahead of every other variant on *both* harnesses by
  1.3-3.4x (latency 16KB: 283.4 vs 523.6-1121.9ns; throughput 16KB: 329.9
  vs 521.4-1049.2ns).
- **2KB**: throughput leader (56.2 vs 96.3-139.1); latency second (64.6),
  with xxh3's 52.6 and plums' 64.9 trading places between the two runs.

Everything else (128-192B, 256B-1KB latency, 4KB throughput) sits inside the
noise: cells that differ by less than ~10% in this table have flipped
direction between runs.

The v1.0.0 → v1.1.0 change replaces the 113-384B 7-lane/112B mum path with a
3-lane/48B one. Measured on the drift-free interleaved harness, that closes a
20-50% latency/throughput gap to wyhash in that window (20-33% faster in
160-320B; e.g. 160B 29.5→20.3ns, 224B 39.3→26.3ns). The 255B latency row
above is a measurement artifact, not the 3-lane regressing (255 = 5×48+15, a
tail size the interleaved harness pins at ~28ns, on par with 256B).

Reproduce: `make bench` — writes these tables (min-of-7 `bench_compete` vs
the field, unpinned) to `bench_results.txt` and then prints raw bandwidth from
`bench_speed`. `make bench RUNS=5` shortens the sweep; `PIN=<cpu>` pins it (see
the pinning caveat above).

## Testing

`make test` builds everything and runs the quality gate (20 binaries). Every
binary's exit status is checked, not just the line it prints, so a failing
test fails the gate. Name the instruction set when you need a path the
building machine does not have: `make MARCH=x86-64-v3 test` builds the AVX2
path on a machine without AVX2 (it will not run there, but it will compile),
`MARCH=x86-64` builds the SSE2 path, `MARCH=armv8-a` the NEON path. Left
alone the build uses `-march=native`, which compiles only the paths the
building machine happens to have — and the machine measuring this table is
aarch64/NEON, so the x86 paths are never built here unless named.

| Gate | What it checks |
|------|----------------|
| `test_sanitize` (ASan/UBSan) | determinism, seed sensitivity, per-position flips, avalanche ~32/64 bits (ideal), no adjacent-length collisions |
| `test_quality` | 21/21 SMHasher-style checks (sanity, avalanche >= 25%, chi², sparse, seed independence, appended-zeroes, permutation) |
| `test_comb16` | SMHasher Combination 16-byte reproduction: all keys distinct at every block size 16-352B — no low-weight collapse. The gate asserts 66 data rows (3 variants x 22 sizes) with `maxgroup=1` on every one; a collapse fails it. (This caught the old linearity bug in the 16-352B window: the rotr23 lane mixes were linear in the data and a pure-XOR compression tree collapsed 100K keys to ~4K hashes.) Note the ceiling: 352B sits below the old 384B boundary, so this test never touched the bulk path — `test_bulk` covers that now |
| `test_security` | multicollision bound, seed recovery attempt, differential, whitening bypass, strict avalanche, hash-flooding, length extension |
| `test_edge` | path-boundary keys, pattern keys, tiny/long key extremes |
| `test_extensive` | broad sanity/chi²/avalanche matrix + throughput spot checks |
| `test_hybrid` | `hybrid_intern.h`: roundtrip/dedup/boundaries, 8-thread concurrent intern of one set, evict/gen invalidation, evict-during-resolve (TOCTOU), `hybrid_copy` exact-or-fail across evict and boundary |
| `test_hybrid_security` (ASan/UBSan) | forged handle OFFSETS past the chunk cap (read and evict), a forged prefix length at a valid location, malformed/out-of-range/tier-mismatched/free-slot handles, 65,536-byte length roundtrip/dedup, oversized-length rejection, invalid pool ids, AVX2 tail bounds |
| `test_hybrid_lifecycle` (ASan/UBSan) | delete semantics: evict/intern churn does not exhaust the table, dedup survives an eviction, deleted slots are reused, scratch tier survives epoch churn, stale handles resolve `NULL` |
| `test_mt_chunk` (plain build, no ASan) | 8 threads x 480k disjoint strings across an arena chunk boundary under contention; every handle resolved and its bytes recomputed. Fails on any build that takes the arena chunk bookkeeping outside the pool lock |
| `test_epoch_race` (ASan/UBSan) | 4 readers inside `hybrid_str`/`hybrid_copy`/`intern_scratch` against 400 epoch boundaries (paused every fourth, so readers sit inside a resolve when the next lands) and then 300 ms of back-to-back boundaries — ~34k boundaries and ~110k copies on this device, which also carries the epoch past the 10-bit wrap many times over; then 1100 more boundaries and a deterministic wrap check: the boundary must not free memory a reader can still name, every copy must be the exact bytes or 0, and the scratch tier must still resolve after the wrap. Fails on the old free-on-boundary reclaim (heap-use-after-free) and on an unmasked epoch compare. The summary line counts the checks that ran (`Results: 8 passed, 0 failed`) instead of printing a constant |
| `test_map` (ASan/UBSan) | `plummap.h` against a plain-array model: update across a grow without re-copying the key, tombstone reuse (proved by the slot count and the tombstone count after reinserting), delete keeping neighbours resolvable, iteration exactly once per live entry, 200k random ops, the 20-bit key limit |
| `test_perfect` | `plumperfect.h` at n = 0…8 (the empty/short tables), then the rank path at 1k/100k/1M: every key must map into `[0,n)`, the ranks must be a permutation (checked as a bitmap, not a sort), `plumperfect_index` and `plumperfect_index_hash` must agree, absence must still return a legal rank, and two builds over the same keys must produce the same ranks and the same bytes. Duplicate keys must return `ERR_DUPKEY` and the refused table must stay safe to query |
| `test_index` | `plumindex.h`: every key returns its own value, absent keys are refused over a 4096-probe sample, a key one byte longer than a present one is refused (where a length-blind check passes), a `NULL` value is still a present key (`find` versus `get`), `set` cannot create a key, the same keys give the same ranks, duplicate keys are refused. This suite caught the failed-build path that left `n` set over a freed table — a `get` after `ERR_DUPKEY` dereferenced NULL |
| `test_collide` | the index against key sets built to collide: 150 identical bytes plus six digits, 8-byte counters (one byte of entropy), six shared bytes of eight, and keys *selected by their hash* so that all of them land in cell 0 (1.2M scanned to collect 200k). Each must round-trip, be a permutation, and refuse absent keys in the same shape; a set that cannot be placed may fail, but it may never succeed and be wrong. The flood set is 15.78 var/mean and 29.7% promoted, and still builds |
| `test_kw` | `plumkw.h`: every keyword class a scanner meets (uppercase, digit-first, single byte, leading underscore, `C++`, 23-byte) finds its id; 200k absent keys produce no hit; a key plus one byte is not the key; duplicates return `_DUP` and keep the original id; a table too small returns `_FULL` and the count only includes keys actually stored; 300-byte, embedded-NUL and empty keys round-trip; `id 0` and over-long lengths are refused before any read; two builds over the same keys produce identical slot bytes; loads from 8 to 2048 keys all find every key |
| `test_udp` | `plumudp.h`: every size and type round-trips with the payload pointing into the datagram; the encoder refuses a buffer one byte short and any payload past the MTU; every field is refused on its own (magic, version, type, a length of 65535, a length of 0 with payload present, a length one past the datagram); every truncation and every single-bit flip is refused; 200k random corruptions are refused; a refused decode leaves the input byte-identical |
| `test_bulk` | the bulk region (>384B), the one the other gates could not see: one flipped bit vs one flipped bit (bit `b` of word `w` versus bit `(b+41) mod 64` of word `w+7`) must never collide — 0 collisions required at 392/600/1024/4096B across three seeds; sparse keys (<=2 set bits) must all hash differently at 392/1024/4096B (the v1.2.0 header collapsed 4.9M of them onto 100,577 hashes); the last byte and the last word must affect the hash; 64 neighbouring lengths must all differ. Fails against the v1.2.0 header (7 failures) |

`test_map` also has its own mutation gate — `make mutate-map` (or
`sh mutate_map.sh`) reintroduces seven defects one at a time (key bytes not
copied, a delete that writes EMPTY and cuts the probe chain, a delete that
leaves the count alone, a grow that re-places a slot at the wrong arena
coordinate, an insert that steps over a tombstone, an off-by-one stored
length, iteration that skips half the table) and asserts the suite FAILS on
each. The load threshold is left alone on purpose: growing at 100% instead
of 75% is slower, not wrong.

Standalone suite, built by `make all` and run by CI:

| File | What it checks |
|------|----------------|
| `smhasher_plums.c` | SMHasher-style suite (sanity, avalanche, differential, chi², sparse, permutation, appended-zeroes) — runs in `.github/workflows/smhasher.yml` |

Published benchmark tables come from `make bench`
(`bench/bench_min7.py --runs 7` over `bench_compete`, min per cell across runs,
unpinned). `make bench RUNS=n` shortens the sweep; `PIN=<cpu>` pins it —
slower on this device, see the Benchmarks pinning caveat.

### SMHasher (rurban fork)

Full battery, all 15 test groups:

```
Sanity, Avalanche, Sparse, Permutation, Window, Cyclic, TwoBytes,
Text, Zeroes, Seed, Diff, DiffDist, BIC, MomentChi2, Prng, BadSeeds
```

Result: **all PASS, zero failures**. BIC max bias 0.008660 (rapidhash
measures 0.008576 on the same build). Verification value 0x12455BFA.
BadSeeds 0x0 PASS. ~24 min runtime.

Run it yourself:

```sh
git clone https://github.com/rurban/smhasher
cd smhasher
cp ../plumshash.h .   # smhasher builds its own copy
cmake -B build && cmake --build build -j
./build/SMHasher --test=Sanity,Avalanche,Sparse,Permutation,Window,Cyclic,\
  TwoBytes,Text,Zeroes,Seed,Diff,DiffDist,BIC,MomentChi2,Prng,BadSeeds \
  plumshash
```

## Status

**v1.4.0** — three headers, all MPL-2.0: `plumshash.h` (the hash),
`hybrid_intern.h` (the intern pool) and `plummap.h` (the key → value map).

| Version | Change |
|---------|--------|
| v1.0.0 | one header, 5 measured paths (113-384B was 7-lane/112B) |
| v1.1.0 | 113-384B becomes 3-lane/48B mum — 20-33% faster in that window |
| v1.2.0 | `hybrid_intern.h`: two-tier intern pool on the same hash |
| v1.3.0 | `plummap.h`: the second table structure (key → value); the epoch boundary reclaimed by reset instead of free; handle offsets bounds-checked |
| v1.4.0 | `plumshash.h` v1.3.0: the rotr23 7-lane path (>384B) is removed — its lane mix was GF(2)-linear, so two keys differing in one flipped bit each collided for every base key and every seed, and the 4.9M <=2-set-bit keys of a 392B buffer collapsed onto 100,577 hashes (a hash-flooding primitive for long keys). The mum 3-lane path now covers every length above 112B: same quality, and faster than the rot path was below ~512B, 1.3-1.9x slower above it. **Breaking for len > 384** (hash values change; len <= 384 is bit-identical). `test_bulk` joins the gate and covers the region the old gate could not see |

Benchmarked on one SoC, one compiler, one input pattern. Verify on your
target hardware before trusting it in production.

## License

MPL-2.0. `plumshash.h` mirrors the structure of xxh3 (BSD-2-Clause),
rapidhash (MIT), and wyhash (Unlicense) with plumshash-family constants;
see the header for the full provenance note.
