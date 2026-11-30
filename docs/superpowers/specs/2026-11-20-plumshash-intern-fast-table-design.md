# PlumsHash intern pool — fast table design

**Date:** 2026-11-20
**Status:** draft for review
**Scope:** `hybrid_intern.h` (the intern pool), its gate tests, and a new benchmark.
**Trigger:** request for "the fastest theoretically possible" intern table, targeting
both single-threaded lookup latency and multi-threaded intern throughput.

---

## 1. Goals

1. **Lookup latency.** `hybrid_str()` should cost one DRAM round trip, not two or more.
2. **Intern throughput.** The per-pool `pthread_mutex` currently serializes every
   intern; the target is a path that scales across cores.
3. **Index stability.** A string's slot index must be a pure function of
   `(bytes, length)` — no dependence on insertion order, probe history, or
   wall-clock entropy — so the table layout is reproducible and cache behaviour
   is predictable.
4. **Correctness first.** Two live bugs in the shipped code (§2.1) are fixed
   before any performance work lands.

**Non-goals**

- No change to `plumshash.h` — the hash function itself is not up for redesign.
- No change to the public API signatures (`hybrid_create`, `hybrid_intern`,
  `hybrid_intern_scratch`, `hybrid_str`, `hybrid_epoch_end`, `hybrid_evict`,
  `hybrid_destroy`, `hybrid_stats`, `hybrid_print_stats`, `HYBRID_SCOPED`).
  The *encoding* of `SF_Handle` is internal and may change (it is opaque to
  callers and never persisted).
- No multi-process / shared-memory pool.

---

## 2. Findings in the current implementation

All line references are `hybrid_intern.h` at commit `59a09c8`.

### 2.1 P0 — eviction and epoch clear free the wrong byte

`Entry` is two 64-bit words; word 0 packs `hash_gen` (bytes 0–3), `kind`
(byte 4), `chunk_id` (byte 5), `tier` (byte 6). On a little-endian load,
`kind` is therefore bits 32–39 and `tier` is bits 48–55.

Both free paths clear the **tier** byte instead of the **kind** byte:

```c
nhdr &= ~(0xFFull << 48);   /* comment says "kind = LK_FREE" — it clears tier */
```

(`pool_evict`, `pool_epoch_end`).

Consequences, reproduced on-device:

| symptom | evidence |
|---|---|
| the slot is never freed (`kind` stays `LK_OWNED`) | raw header before `000100015bbf0201` → after `000000015bbf0202`: kind byte `1 → 1`, tier byte `1 → 0` |
| the table fills up and interning starts failing | evict+intern loop: intern returned `SF_NULL` after exactly 128 iterations (M = 128) |
| the stats under-report | `hybrid_stats` reported `short_entries=0` while the table was 100 % full |
| the scratch tier dies after M scratch interns | `pool_epoch_end` has the same mask; T0 slots are never reclaimed across epochs |

Fixing only the mask is **not** sufficient: with the kind byte genuinely
cleared, the probe stops at the hole and a re-intern of a string that lives
later in the same probe chain would insert a **duplicate** instead of finding
the existing entry. Deletion therefore needs real tombstone semantics
(§4.1), not a one-byte patch.

### 2.2 The index derivation is already optimal

```c
uint64_t h  = plumshash(s, len, p->seed);
uint32_t h32 = (uint32_t)h;          /* 64-bit hash truncated to 32 */
uint32_t pos = h32 & (p->M - 1);     /* M is a power of two, fixed at create */
```

`M` is set once in `pool_create` and there is **no rehash path anywhere in the
file**, so a string's slot index is already stable for the pool's lifetime and
the extraction is already a single AND — the fastest form possible.

Consequences for the original idea (length-derived shift, odd/even shift
direction): PlumsHash's output is uniformly mixed in all 64 bits
(`ph_final_plums`, four-round finalizer, length folded into the final
multiply), so *any* window of it is uniform. A length-derived shift amount
costs one extra instruction on the address-dependency chain and changes the
distribution not at all. Length parity is worse than free: in ASCII text,
length parity **is** last-byte parity, so it is correlated with content rather
than an independent bit.

> Update (PlumsHash v1.4.0): the `>384B` path no longer exists — the linear
> rotr23 path was removed, so `ph_final_plums` is gone and lengths above 112B
> are finalised by the mum path (length folded into the final multiply). The
> conclusion above still holds: the output remains uniformly mixed in all 64
> bits, and the intern pool's slot index stays a pure function of
> `(bytes, length)`.

The length-derived shift is therefore retained only as a compile-time
experiment switch, default **off**, and is documented as distribution-neutral.

Two real defects do exist in the same area:

- the index uses only the **low 32 bits** of a 64-bit hash;
- the stored fingerprint (`hash_gen` bits 31–8) is taken from hash bits 8–31,
  which **overlap** the index bits (0–20 at `M = 2^21`) by 13 bits — so the
  cheap pre-`memcmp` reject cannot discriminate candidates that share a bucket.

### 2.3 Where the time actually goes

`Entry` is 32 bytes, so the table holds **2 slots per cache line** and every
step of the linear probe is a separate DRAM miss. At the maximum table size
(`M = 2^21`) the header array is **64 MB**. A hit costs: header miss + arena
miss = 2 round trips; a probe chain costs *N* round trips.

| cost | today | target |
|---|---|---|
| probe | N DRAM misses | ctrl-array scan, mostly L2 hits |
| hit | 2 DRAM misses (entry + data) | 1 DRAM miss (the data) |
| insert | one mutex per intern | no global serialization |

### 2.4 There is no intern benchmark

`bench_compete.c` and `test_speed.c` benchmark the *hash*. Nothing measures
the intern pool. "Fastest" is currently unmeasurable, and the cache cliff
(table larger than L2) has never been observed.

---

## 3. Design overview

Four phases, each independently shippable and gated.

| phase | what | risk |
|---|---|---|
| **0** | correct delete semantics (tombstones) + regression tests | low |
| **1** | `bench_hybrid.c` — the measurement harness | none |
| **2** | table redesign: ctrl array + SIMD group probe + 8-byte slots | medium |
| **3** | location-carrying handle → 1-miss lookups, table rehashable | medium |
| **4** | insert path: probe without the lock, string copy outside it (`_arena_alloc`'s chunk bookkeeping stays inside — see §4.5) | high |

Phase 0 is a prerequisite for the rest: phases 2–4 all rewrite the probe, and
the tombstone model has to be right before it is moved.

---

## 4. Design

### 4.1 Phase 0 — correct delete semantics (P0)

Model the slot state machine explicitly instead of overloading one byte. In this
phase the state lives in the existing `kind` byte of `Entry` (bits 32–39); the
dedicated ctrl array with an embedded tag arrives in phase 2.

```
kind byte:  LK_FREE  (0)    EMPTY    — probe stops here
            LK_TOMB  (2)    DELETED  — tombstone, probe continues past it
            LK_OWNED (1)    OCCUPIED
```

- Probe continues past `LK_TOMB` slots; it stops only at `LK_FREE`.
- Insert reuses the **first** `LK_TOMB` slot found on the chain (so tombstones
  do not accumulate faster than necessary); otherwise the first `LK_FREE`.
- A tombstone is a usable slot **even when the chain holds no free slot**: the
  probe walks the whole chain, finds no duplicate, and then claims the first
  deleted slot. Without this the pool reports "full" while a perfectly good
  slot sits deleted on the chain — the failure is seed-dependent, so it shows
  up intermittently, not on every run.
- **No rehash in this phase.** A rehash re-inserts live entries at new
  positions, and the handle encodes the slot index — so rehashing would
  invalidate every live handle. Reclaiming the table therefore waits for
  phase 3, where the handle names an arena location instead of a slot and the
  table becomes free to rebuild at any time. Until then the table size is
  fixed at `pool_create`, tombstones are reused by later inserts, and a pool
  that runs out of slots reports `SF_NULL` from `hybrid_intern()` rather than
  silently misbehaving.
- `pool_evict` clears the **kind** byte (bits 32–39) and marks the slot
  `LK_TOMB`; `pool_epoch_end` does the same for every T0 slot it clears.
- `n_entries` counts live entries; a separate counter tracks tombstones so
  `hybrid_stats` can report load honestly.

Regression tests (new file `test_hybrid_lifecycle.c`, added to the gate):

1. evict + intern loop of `4 × M` iterations → no intern returns `SF_NULL`,
   and `hybrid_stats` reports the true live count.
2. dedup survives eviction: intern A and B that share a probe chain, evict A,
   re-intern B → the **same** handle comes back, no duplicate entry.
3. scratch churn: `epoch_end` × `M` cycles with scratch interns in between →
   the scratch tier keeps working and live counts stay correct.
4. stale handles after eviction and after `epoch_end` resolve to `NULL`.

### 4.2 Phase 1 — measurement harness

New `bench_hybrid.c`, wired into `make bench` (not `make test`). It reports:

- **intern miss-heavy**: N unique strings, ns/intern, entries/s.
- **intern hit-heavy**: re-intern the same N strings, ns/intern.
- **lookup**: `hybrid_str` over random live handles, ns/lookup.
- **long string**: 1 KB and 64 KB strings (hash + copy dominated).
- **multi-threaded**: T threads interning disjoint string sets, aggregate
  throughput, plus the same test with one shared pool (the mutex's cost).
- **table size sweep**: 10^4 → 10^6 entries, so the cache cliff is visible.

**The single-threaded and the multi-threaded measurements stay in separate
sections and are never mixed into one figure.** They answer different
questions — per-operation latency for one caller, aggregate throughput for T
callers — and each hides the other's regressions: a mutex change barely shows
up in a single-threaded run, and cache-locality work is invisible in a
contended one. `./bench_hybrid st` and `./bench_hybrid mt` run one section at
a time; every case prints one stable machine-readable line:

```
bench section=st case=intern_miss n=100000 ns=... ops_s=... entries=... slots=... collisions=...
bench section=mt case=threads_intern threads=4 ns=... ops_s=... entries=...
```

The baseline is captured on the current code before phase 2 starts.

### 4.3 Phase 2 — table redesign  *(landed: measured results below)*

Per pool:

```
ctrl[M]      1 byte per slot   tag(7) | state(1)      -> 2 MB at M = 2^21
slots[M]     8 bytes per slot  offset(32) | chunk(8) | tier(1) | fp(15) | gen(8)
```

- **Index** from the **full 64-bit** hash: `idx = (uint32_t)h & (M - 1)`.
- **Fingerprint** from hash bits 41..55 and the **tag** from bits 57..63, both
  disjoint from the index bits — the old header took its fingerprint from
  hash bits 8..31, which overlapped the index and made the cheap
  pre-`memcmp` reject useless for same-bucket candidates.
- **Probe** in groups of 16 (NEON/SSE2) or 32 (AVX2): one vector load of the
  ctrl bytes, `cmpeq` against the broadcast tag, `movemask` → a candidate
  bitmask; only candidate slots are touched. A group of 16 ctrl bytes is half
  a cache line — the scan stays in cache while the slots live in DRAM.
  AArch64 has no `movemask`, so the NEON path builds the mask by shifting each
  compare lane down to one bit and gathering the bits with the usual multiply
  trick.
- **Slot array** replaces the 32-byte `Entry` header: 8 B/slot instead of
  32 B/slot, so the table shrinks **4x** (64 MB → 16 MB at max size) and the
  ctrl array is 32x denser than the old header array.
- **Delete** semantics as in phase 0; the ctrl byte keeps the tombstone state.
- The string's **length** moved out of the slot into an 8-byte arena prefix
  (`[len:32][reserved:32]`) that shares a cache line with the first bytes of
  the string. The slot has no room for a 32-bit length next to the offset,
  chunk, tier, fingerprint and generation.

**Measured on this device** (AArch64 phone, warm CPU, min of 5 repetitions,
100k short strings):

| case | before | after | |
|---|---|---|---|
| intern (miss) | 69 ns | 43–65 ns | -6% .. -38% |
| intern (hit) | 34 ns | 24–36 ns | -10% .. -30% |
| lookup | 5.4 ns | 3.3–5.0 ns | -8% .. -39% |
| probe collisions | 30 547 | 1 362 | **-96%** |
| table bytes / slot | 32 B | 9 B | **-72%** |

At 10k strings the insert path is ~12% *slower*: the ctrl array and the slot
array are two cache lines where the old design had one, and that split only
pays off once the table outgrows the cache. The honest verdict: **a win at
scale, roughly neutral at small sizes, with a 4x smaller table and 22x fewer
wasted comparisons.** The phase-2 acceptance targets (1.5x on intern, 2x on
lookup) are NOT met by this phase alone — the lookup target belongs to phase
3, where the handle carries the arena location and the table is never touched
on the read path.

Benchmarking note: this phone downclocks to 384 MHz when idle, and a single
pass was noisy enough to invent a 30% regression in either direction. The
bench now warms the CPU for 2 s and reports the best of `REPS` repetitions
(default 5).

### 4.4 Phase 3 — location-carrying handle  *(landed: measured results below)*

`SF_Handle` stops naming a table slot and names a **location in the arena**:

```
bit 63      magic (1)         1 for a valid handle; SF_NULL == 0
bits 62..50 pool id (13)
bits 49..38 epoch (12)        per tier; bumped by epoch_end
bits 37..30 gen (10)          per-location generation
bits 29..20 chunk id (10)     bit 8 = the tier, bits 7..0 = the chunk
bits 19..0  byte offset (20)  within the chunk (a chunk is <= 1 MB)
```

- The **length, generation and owning slot** live in an 8-byte arena prefix
  in front of the bytes: `[len:20][gen:8][slot:32]`. The prefix shares a
  cache line with the start of the string, so a lookup reads the length and
  the data from one line. The slot index lives there because the handle no
  longer names a slot — without it an eviction could not remove the entry
  from the table.
- `hybrid_str(handle)`: validate the pool and the tier's epoch, then read the
  prefix and the bytes at `chunk.base + offset`. **One memory access, and the
  table is never touched on the read path.**
- Staleness is caught by two independent fields: the **epoch** (per tier, so
  a scratch handle dies at the epoch boundary) and the **gen** (per location,
  so an eviction kills every handle pointing at it).
- The NaN box is dropped: a 64-bit location handle needs every bit, and the
  tier now comes from the chunk id. A handle is opaque and must not be read
  as a float.

**Measured** (AArch64 phone, warm CPU, best of 5):

| case | before (phase 2) | after (phase 3) | |
|---|---|---|---|
| lookup, 100k | 5.0 ns | 3.1 ns | **-38%** |
| lookup, 1M | 11.4 ns | 7.6 ns | **-33%** |
| intern miss, 100k | 72.5 ns | 65.9 ns | -9% |
| intern hit, 100k | 26.5 ns | 28.7 ns | +8% |

The lookup win is the point: the read path went from two memory accesses
(the slot, then the arena) to one (the arena). The intern hit costs a little
more because the prefix carries three fields instead of one.

**Costs, as predicted in §7.1**

- A string must fit inside one chunk, and a chunk is capped at 1 MB
  (`IP_CHUNK_MAX`) because the offset is 20 bits and chunk-relative: **the
  usable maximum length is 1 MB - 8** (the 8-byte prefix). Longer strings are
  rejected with `SF_NULL`. This is the one API-visible restriction.
- The prefix grew to 8 bytes and carries the slot back-pointer.

**What this unblocks for a compiler:** a rank-based handle pins its slot
forever, so the table could never be rebuilt or grown — the pool's table size
was fixed at `hybrid_create()`. A location handle has no such constraint:
the table is now free to be rehashed or resized at any time, because no
handle points into it.

### 4.5 Phase 4 — insert path  *(landed: one-gather probe, copy outside the lock, chunk bookkeeping under it)*

The mutex is the throughput ceiling: every intern used to take the pool lock
for the whole probe, the arena allocation and the string copy.

**Landed (phase 4a):** for the **stable tier** (T1) the probe now runs
*without* the mutex and the string copy happens *outside* it — the arena
bump allocator is atomic, and the copy is the expensive part of an insert.
Only the slot claim stays under the lock, and the claim re-probes so that a
string inserted concurrently by another thread still resolves to ONE entry
(the loser's arena copy is wasted space, not a duplicate).

The **scratch tier** (T0) keeps everything under the lock: the epoch boundary
bulk-frees that arena, so a copy outside the lock could write into an arena
that the epoch just released.

Measured (AArch64 phone, warm CPU, best of 3, one shared pool):

| case | before | after | |
|---|---|---|---|
| shared set, 2 threads | 7.24 M ops/s | 11.17 M ops/s | +54% |
| shared set, 4 threads | 4.58 M ops/s | 14.79 M ops/s | **+223%** |
| shared set, 8 threads | 6.66 M ops/s | 18.26 M ops/s | **+174%** |
| unique sets, 4 threads | 2.41 M ops/s | 3.10 M ops/s | +28% |

(The shared-set rows are the dedup path: every thread interns the same
strings, so the lock-free probe is what the measurement isolates. The
single-threaded shared case is *slower* than before — with a cold cache the
ctrl line, the slot line and the arena line are three misses where the old
fat header was two. That is the price of the split table, and phase 3 is
what removes it: a handle that carries the arena location never touches the
table at all.)

**Phase 4b landed and was then removed — it was corrupt.** The CAS insert
(`RESERVED` ctrl state, no mutex at all on the T1 insert path) was
committed and passed every test in the suite. It then failed a new
multi-threaded test at once: 8 threads x 60 k distinct strings, 11 326
handles resolved to `NULL` and 55 636 to the **wrong string**.

The cause: `_arena_alloc` was called outside the lock with the comment "the
bump allocator is atomic", and the bump *is* atomic — but the allocator also
appends chunks, which is not:

```
thread A: id = a->n_chunks++   (0)
thread B: id = a->n_chunks++   (still 0 — A's increment is not visible yet)
thread A: a->chunks[0] = chunk_A
thread B: a->chunks[0] = chunk_B      <- chunk_A is unreachable
```

Every handle naming a location in chunk A now resolves through chunk B: the
offset is out of range (a `NULL`) or lands on a different string. Not a
leak — silent wrong data, and only at a chunk boundary, which is why the
single-threaded suite never saw it.

**The design that landed instead** keeps the copy outside the lock (it is
what makes unique-set insertion scale) and moves everything else inside:

| piece | where | why |
|---|---|---|
| string copy + arena range | outside the lock, via `_arena_reserve` (atomic bump, refuses to cross a chunk) | the copy is the expensive part; disjoint ranges mean no two threads wait for each other |
| chunk append, `cur_chunk`, `chunks[]`, `n_chunks` | under the lock | the P0 above: that is bookkeeping, and it cannot be atomic-bumped |
| slot claim, counters, table rebuild | under the lock | a rebuild must not retire a table an insert is publishing into |

`_arena_alloc` keeps an `atomic_fetch_add` for the bump even though it holds
the lock: `_arena_reserve` bumps the same counter without the lock, so a
plain load + store there would clobber a concurrent reservation.

Measured (same phone, `bench_hybrid mt`, 8 threads, median of 5 interleaved
runs, unique strings): copy outside the lock **134.9 ns/op** against the
locked-copy variant's **163.3 ns/op** — **+17%**. The reservation costs a
single extra atomic on the single-threaded insert path, which is why it is
worth keeping them.

`test_mt_chunk` is the regression test, and it is in `make test`: 8 threads
intern 480 k disjoint strings into a pool whose first chunk is deliberately
small (`hybrid_create(1, n*64, n*64)`), so the boundary is crossed early and
often; every handle is then resolved and its bytes recomputed from
`(thread, index)`, so a corrupted entry cannot agree with a corrupted
expectation. It runs on the plain `-O2` build — ASan serialises timing and
hides the window.

### 4.6 Phase 5 — the table against a Swiss table  *(landed)*

Phase 2 made the pool a Swiss table; phase 5 asks how it compares, by name,
with a hashbrown-style table in the same process on the same strings with the
same hash (`bench_swiss.c`). The Swiss table is single-threaded and unsafe: no
lock, no atomics, no handle. The pool has all three, so the comparison is
between a safe intern pool and an unsafe map.

**What landed:**

| change | why |
|---|---|
| the table is **immutable** and published as one atomic pointer | the ctrl array, the slot array and the slot count travel together, so a reader never pairs a new ctrl array with an old slot array, and a LOOKUP needs no version check and no retry — a retired table still holds every live entry |
| the probe is **split** into a lookup and an insert variant | a lookup never looks for a tombstone, and the collision counter moved off the hot path (it now counts near-misses: the tag matched, the fingerprint did not) |
| the slot carries the **length** | a candidate of another length is rejected without touching the arena |
| the arena keeps a **chunk-data array** | `_slot_base` is one load instead of two (chunk header, then its data field) |
| the counters are atomic but the locked path updates them with a **load + relaxed store** | the lock serialises the writers, so a read-modify-write buys nothing and costs a call on AArch64; `n_inserts` is gone, `n_entries` doubles as the "did anything change" signal |
| the byte compare is **vectorised with an overlapping tail** | 16-byte chunks from the front, the last chunk at `len-16`: nothing outside `[0, len)` is touched, and a 31-byte string costs no call into `memcmp` |
| the insert half is **out of line** | the lookup half is the hot path; it should not share an instruction cache line with the arena copy, the lock and the compaction check |
| the arena is **8-byte aligned** with no padding fill | the prefix is 8 bytes and the compare never reads past the string: 40 B per 31-byte string, against the Swiss table's 39 |
| `-mno-outline-atomics` on AArch64 | the compiler otherwise outlines every atomic RMW into a helper call; the insert path does three of them, and the call and the return cost more than the atomic |
| the benchmarks align their hot loops | the pool's code size moved the Swiss table's baseline by up to 15% between two builds of the same source |

**P0 found on the way (pre-existing, not introduced here):** the first arena
chunk was sized from the pool's entry-count hint — 3.2 MB for a 100k-entry
pool — while the handle's offset is 20 bits *relative to the chunk*. Every
string past the 1 MB mark got a truncated offset, so **45% of the handles
resolved to the wrong string**. `hybrid_str()` on a 100k-entry pool returned
another entry's bytes. The chunk cap now applies to the first chunk too.

**Measured** (100k strings, 31 bytes, AArch64 phone, the project's own
`make bench_swiss`, 14 interleaved runs; the ratio is measured inside one
process, so the clock drift hits both halves equally):

| path | before | after | Swiss table |
|---|---|---|---|
| intern (insert) | 30.6 ns (1.08x) | **25.5 ns (0.93x)** | 27.2 ns |
| intern (lookup, by name) | 14.6 ns (1.16x) | 13.5 ns (1.05x) | 12.5 ns |
| resolve a handle | 1.6 ns | 1.6 ns | — |

The by-name lookup is the one path where the Swiss table is still ahead, and
the reason is structural: the Swiss table keeps the key pointer *in the slot*
(ctrl -> slot -> bytes), while the pool's 8-byte slot carries the arena
*coordinates* and needs one more dependent load (ctrl -> slot -> chunk data ->
bytes). A 16-byte slot with the pointer in it removes that load and measures
faster on the lookup (0.92x) and slower on the insert (1.14x — two stores
per slot, and a table twice the size); the 8-byte slot is the better
balance, and it is also the only one that can be published with a single
atomic store (a 16-byte slot cannot be updated atomically on ARMv8.2, and a
torn read of it would pair a new data pointer with an old location).

At 200k entries — past the cache cliff, where the pool's 3x smaller slot
array (8 B/slot against 24) starts to pay — the by-name lookup is **22%
faster** than the Swiss table (15.2 ns against 20.7 ns), and the insert is 6%
slower (36.5 ns against 33.7 ns): at that size the insert is dominated by the
arena writes, and the pool writes a prefix where the Swiss table writes a key
pointer.

**Open:** the T1 tier's tombstone compaction is unreachable: `_pool_maybe_resize`
is only called when the *grow* condition holds (live entries >= 3/4 of the
table), and the compaction condition (tombstones > a quarter of the table AND
more than the live entries) cannot hold at the same time — the two are
mutually exclusive. The grow purges the tombstones anyway, so the table does
not leak; the compaction only runs for the T0 tier, which calls
`_pool_maybe_resize` unconditionally. `test_hybrid_lifecycle`'s
`compaction_purged_tombstones` check therefore passes only when the trigger
insert happens to land on a tombstone, and flakes at the same rate (4/30
runs) before and after this work.

---

## 5. Data formats

| structure | layout | size |
|---|---|---|
| ctrl | `state(1) | tag(7)` | 1 B/slot |
| slot | `offset(20) | len(20) | chunk(8) | tier(1) | fp(15)` | 8 B/slot |
| arena prefix | `gen(8) | len(20) | spare(4)` + `slot(32)` | 8 B/string |
| handle | magic(1) | pool(13) | epoch(12) | gen(8) | chunk(10) | offset(20) | 64 bits |

The slot grew a length field (phase 5) so that a probe can reject a
candidate of another length without touching the arena; the fingerprint lost
three bits to make room (12 bits in the current layout's spare space is
enough: the 7-bit tag already rejects 127 of 128 candidates).

---

## 6. Testing and acceptance

**Correctness** (all part of `make test`)

- The existing 9 gate binaries stay green, including the ASan/UBSan gate.
- New `test_hybrid_lifecycle.c` (§4.1) — 4 scenarios, run under ASan/UBSan.
- New `test_hybrid_table.c` — ctrl/slot/tag layout, group-probe equivalence
  against a scalar reference probe, tombstone reuse, and index stability (the
  same string always lands on the same index for a fixed table size and
  seed). The table-rehash case moves to phase 3, where the handle survives a
  rebuild.
- The existing `test_hybrid_security.c` keeps covering handle forgery.

**Performance** (in `make bench`, reported in the commit message; the
single-threaded and multi-threaded sections are read separately)

- single-threaded `lookup`: ≥ 2× lower ns/lookup at 10^6 entries (the
  miss-dominated regime).
- single-threaded `intern_miss`: ≥ 1.5× lower ns/intern.
- multi-threaded `threads_intern`: ≥ 3× aggregate throughput at 4 threads
  versus the mutex baseline, measured in the `mt` section only.
- memory: table bytes per slot must fall from 32 B to ≤ 9 B; the arena
  overhead from the prefix must stay ≤ 32 B/string.

**Behaviour**

- `hybrid_stats` must report live entries, tombstone count and load honestly.
- The public API signatures and semantics are unchanged.

---

## 7. Open decisions

1. **Max interned length.** Phase 3 caps it at 1 MB. Accept the cap, or keep
   4 GB with an oversize path (extra complexity in the handle and the arena)?
   *Recommendation:* accept 1 MB — a string intern pool holding 4 GB strings is
   not a real use case, and the cap keeps the handle at 64 bits.
2. **Seed.** The pool seed is random (`_entropy()`), so indices are not
   reproducible across runs even though the derivation is deterministic. Add an
   optional caller-supplied seed (`hybrid_create_ex`) for reproducible layouts?
   *Recommendation:* yes, additive, default remains random.
3. **Arena alignment granularity.** 32 bytes (today, +25 B/string average) or
   16 bytes (+12 B)? *Recommendation:* 16, once phase 2 has removed the
   32-byte-slack requirement.
4. **Pool id width.** The handle keeps 13 bits, so `HYBRID_INTERN_MAX_POOL_ID`
   stays 4095. Fine as is.

---

## 8. Migration

- `HYBRID_INTERN_VERSION` → `2.0.0` when the handle format changes (phase 3).
- The header-only, source-compatible contract is preserved: callers recompile,
  nothing on disk is persisted, no API call changes.
- Phase 0, 1 and 2 can ship independently; each lands with its own tests and a
  benchmark delta in the commit message.

---

## 9. Risks

| risk | mitigation |
|---|---|
| tombstone logic breaks dedup | phase 0 lands first, with its own stress test; phase 2 keeps a scalar reference probe to differential-test against |
| +25 B/string arena overhead | alignment granularity reduction (§7.3); make it configurable and measure |
| lock-free insert creates duplicate entries | the phase-4 stress test asserts exactly one entry per string under contention; phase 4 is the only phase that may be descoped |
| lock-free insert corrupts the arena | **hit, and it is why phase 4b was removed (§4.5)**: the chunk bookkeeping was outside the lock, so two threads crossing a chunk boundary were handed the same chunk id and every handle into the lost chunk resolved into the surviving one. `test_mt_chunk` is in `make test` and fails on any build that takes the arena bump/append outside the lock |
| SIMD path diverges from the scalar path | differential test: same input, both probes, identical handles |
| 1 MB length cap breaks a caller | documented in the README; the cap is a compile-time constant that can be raised if the handle gains a bit |
