# PlumsHash v1.4.0 — build, test, and benchmark
# Test/bench sources need a C11 compiler; the instruction set is MARCH
# (default: native, see below).

# `CC ?= clang` never fires: make predefines CC=cc, so ?= sees it as set and the
# documented clang default is silently ignored. This idiom replaces only make's
# built-in default — `CC=gcc make` and `make CC=gcc` both still win.
ifeq ($(origin CC),default)
CC       = clang
endif

# MARCH names the instruction set the code is compiled for. "native" is the
# default: the fastest thing for the machine you build on. The CI overrides
# it, because the code has a different path per instruction set (SSE2,
# AVX2, NEON) and "whatever the runner's CPU happens to be" is not a plan.
# The knobs that are not the default build: MARCH=x86-64 (SSE2),
# MARCH=x86-64-v3 (AVX2), MARCH=armv8-a (NEON).
MARCH    ?= native
CFLAGS   ?= -O3 -march=$(MARCH) -Wall -Wextra $(INC)
# The structures live in structures/ and the benchmarks in bench/; the
# binaries stay at the top level so `./test_map` is still the command. -I.
# keeps `#include "plumshash.h"` resolving from the headers in structures/.
INC      := -I. -Istructures
REF      := -Irefs -Irefs/t1ha $(INC)

# On AArch64 the compiler outlines every atomic read-modify-write into a
# helper call (`__aarch64_ldadd4_relax` and friends). The call and the
# return cost more than the atomic itself, and the intern pool does three
# of them per insert. `-mno-outline-atomics` puts the load/store-exclusive
# sequence inline, where the call was.
ARCH     := $(shell uname -m)
ifneq ($(filter aarch64 arm64,$(ARCH)),)
CFLAGS   += -mno-outline-atomics
endif

# The benchmarks align their hot loops: the pool's code size moves the
# code around, and an unaligned loop moved the swiss baseline by up to 15%
# between two builds of the SAME source — which is noise in any A/B
# comparison of two implementations.
BENCHFLAGS := -falign-functions=64 -falign-loops=32

TESTS    := test_sanitize test_quality test_comb16 test_security test_headers \
            smhasher_plums test_edge test_extensive test_hybrid test_hybrid_security \
            test_hybrid_lifecycle test_mt_chunk test_epoch_race test_map test_bulk \
            test_perfect test_index test_collide test_kw test_udp
BENCHES  := bench_compete bench_speed bench_hybrid bench_swiss bench_map
BINS     := $(TESTS) $(BENCHES)

.PHONY: all test bench rudp rudp-test mutate-map clean

all: $(BINS)

# ── tests ────────────────────────────────────────────────────────────────
test_sanitize: test_sanitize.c plumshash.h
	$(CC) -O1 -g -fsanitize=address,undefined -fno-sanitize-recover=all -o $@ test_sanitize.c

test_quality: test_quality.c plumshash.h
	$(CC) $(CFLAGS) -o $@ test_quality.c -lm

test_comb16: test_comb16.c plumshash.h refs/rapidhash.h refs/xxhash.h
	$(CC) $(CFLAGS) $(REF) -o $@ test_comb16.c

test_security: test_security.c plumshash.h
	$(CC) -O2 $(REF) -o $@ test_security.c

# Both headers in one TU — the v1.2.0 integration path (see test_headers.c).
test_headers: test_headers.c plumshash.h structures/hybrid_intern.h
	$(CC) $(CFLAGS) -pthread -o $@ test_headers.c

smhasher_plums: smhasher_plums.c plumshash.h
	$(CC) $(CFLAGS) -o $@ smhasher_plums.c -lm

# The second table structure: key -> value, same probe as the intern pool.
test_bulk: test_bulk.c plumshash.h
	$(CC) $(CFLAGS) -o $@ test_bulk.c

test_map: test_map.c plumshash.h structures/plummap.h
	$(CC) $(INC) -O1 -g -march=$(MARCH) -Wall -Wextra -pthread \
		-fsanitize=address,undefined -fno-sanitize-recover=all -o $@ test_map.c

# The perfect hash: 4.04 bits/key at 1M keys, one probe per lookup, and a
# displacement cap deep enough that the 1.3% it cannot place go to a ladder.
test_perfect: test_perfect.c plumshash.h structures/plumperfect.h
	$(CC) $(CFLAGS) -o $@ test_perfect.c

# The index layer. A perfect hash can place a key but cannot reject one, so
# this suite is about the rejection path: absent keys, one-byte near misses,
# and a build that failed leaving nothing behind to dereference.
test_index: test_index.c plumshash.h structures/plumperfect.h structures/plumindex.h
	$(CC) $(CFLAGS) -o $@ test_index.c

# Adversarial key sets: 150 shared bytes, one-byte-different counters, and
# keys chosen by hash to flood a single cell with every key in the set.
test_collide: test_collide.c plumshash.h structures/plumperfect.h structures/plumindex.h
	$(CC) $(CFLAGS) -o $@ test_collide.c

# The static keyword map. A tokenizer's keywords never change, so the
# interesting checks are the keys a smarter map would refuse (uppercase,
# digits, one byte) and the table admitting when it is full.
test_kw: test_kw.c structures/plumkw.h
	$(CC) $(CFLAGS) -o $@ test_kw.c

# The datagram boundary. The interesting cases are all refusals: a length
# field that disagrees with the datagram in either direction, a truncation,
# and a bit flipped inside the tag itself.
test_udp: test_udp.c plumudp.h plumshash.h
	$(CC) $(CFLAGS) -o $@ test_udp.c

# The epoch boundary against concurrent readers: ASan is the test (the old
# free-on-boundary reclaim aborts here, the reset-to-base reclaim cannot).
test_epoch_race: test_epoch_race.c plumshash.h structures/hybrid_intern.h
	$(CC) $(INC) -O1 -g -pthread -fsanitize=address,undefined \
		-fno-sanitize-recover=all -o $@ test_epoch_race.c

test_edge: test_edge.c plumshash.h
	$(CC) $(CFLAGS) $(REF) -o $@ test_edge.c

test_extensive: test_extensive.c plumshash.h
	$(CC) $(CFLAGS) $(REF) -o $@ test_extensive.c

test_hybrid: test_hybrid.c plumshash.h structures/hybrid_intern.h
	$(CC) $(CFLAGS) -pthread -o $@ test_hybrid.c

test_hybrid_security: test_hybrid_security.c plumshash.h structures/hybrid_intern.h
	$(CC) $(INC) -O1 -g -march=$(MARCH) -pthread -fsanitize=address,undefined \
		-fno-sanitize-recover=all -o $@ test_hybrid_security.c

# Concurrent inserts ACROSS an arena chunk boundary: the chunk bookkeeping
# (n_chunks, chunks[], cur_chunk) must be under the pool lock, or two threads
# are handed the same chunk id and one chunk's strings resolve into the
# other's. This is the one test that fails on a plain `clang -O2` build, so
# it runs there (ASan serialises timing and hides the window).
test_mt_chunk: test_mt_chunk.c plumshash.h structures/hybrid_intern.h
	$(CC) $(CFLAGS) -pthread -o $@ test_mt_chunk.c

# Slot lifecycle: evict/epoch delete semantics (tombstones), dedup across a
# deleted slot, and churn that must not exhaust the table.
test_hybrid_lifecycle: test_hybrid_lifecycle.c plumshash.h structures/hybrid_intern.h
	$(CC) $(INC) -O1 -g -march=$(MARCH) -pthread -fsanitize=address,undefined \
		-fno-sanitize-recover=all -o $@ test_hybrid_lifecycle.c

# ── benchmarks ───────────────────────────────────────────────────────────
bench_compete: bench/bench_compete.c plumshash.h refs/rapidhash.h refs/wyhash.h refs/xxhash.h refs/t1ha/t1ha2.c
	# -Wno-unused-function: refs/t1ha is a vendored third-party reference
	# implementation, and its helpers are unused in the translation unit
	# that includes them. The flag is for that file, not for ours.
	$(CC) $(CFLAGS) $(BENCHFLAGS) $(REF) -Wno-unused-function -o $@ bench/bench_compete.c refs/t1ha/t1ha2.c

bench_speed: bench/bench_speed.c plumshash.h
	$(CC) $(CFLAGS) $(BENCHFLAGS) $(REF) -o $@ bench/bench_speed.c

# Intern-pool bench. The single-threaded (latency) and multi-threaded
# (throughput) sections are kept apart on purpose; `./bench_hybrid st` and
# `./bench_hybrid mt` run them one at a time.
bench_hybrid: bench/bench_hybrid.c plumshash.h structures/hybrid_intern.h
	$(CC) $(CFLAGS) $(BENCHFLAGS) -pthread -o $@ bench/bench_hybrid.c

# The intern pool against a Swiss table (hashbrown-style), same process.
bench_swiss: bench/bench_swiss.c plumshash.h structures/hybrid_intern.h
	$(CC) $(CFLAGS) $(BENCHFLAGS) -pthread -o $@ bench/bench_swiss.c

bench_map: bench/bench_map.c plumshash.h structures/plummap.h
	$(CC) $(CFLAGS) $(BENCHFLAGS) -o $@ bench/bench_map.c

# ── gates ────────────────────────────────────────────────────────────────
# Quality gate: ASan/UBSan edge checks + quality suite + combination
# reproduction + security audit + intern-pool stress. Run after any change.
# comb16 is checked explicitly: 3 variants x 22 sizes = 66 data rows, and each
# must be fully distinct (maxgroup=1). The old `grep -vcE` form also counted
# the three "-- variant --" headers, so it printed 3 on success and could not
# fail on an empty/errored run.
# The RUDP example: its protocol claims as tests — it really drops packets,
# really rebuilds them, and dies if the checksum covers its own field.
#
# run_test runs one test binary, prints its summary line, keeps its stderr
# in the log, and FAILS the recipe when the binary fails.
#
# `cmd | tail -1` could not do the last part: in a POSIX shell the pipeline's
# exit status is the LAST command's, so `tail` swallowed every failure and
# `make test` exited 0 over a broken binary. Measured: a test_edge that exits
# 1 still gave `make test` exit 0 — the gate reported success over a failing
# test, and CI would have been green over the same hole. `set -o pipefail` is
# not the fix either: the CI runner's /bin/sh is dash, which has no pipefail.
# So the status is captured here instead, and the summary line is unchanged.
#
# Usage:   $(call run_test,./test_binary)
#          $(call run_test,ASAN_OPTIONS=detect_leaks=0 ./test_binary)
#          $(call run_test,./test_binary,RESULTS)   # pick the summary line
define run_test
@mkdir -p build; echo "  > $(1)"; $(1) > build/.test.$$$$.out 2> build/.test.$$$$.err; rc=$$?; cat build/.test.$$$$.err >&2; if [ -n "$(2)" ]; then grep -E "$(2)" build/.test.$$$$.out | tail -1; else tail -1 build/.test.$$$$.out; fi; rm -f build/.test.$$$$.out build/.test.$$$$.err; if [ $$rc -ne 0 ]; then echo "FAILED: $(1) (exit $$rc)" >&2; exit $$rc; fi
endef

rudp-prereq: examples/rudp/rudp.c examples/rudp/test_rudp.c plumshash.h

rudp-test: rudp-prereq
	$(CC) -O1 -g -std=gnu11 -Wall -Wextra -I. -fsanitize=address,undefined \
		-fno-sanitize-recover=all -o examples/rudp/test_rudp examples/rudp/test_rudp.c
	$(call run_test,ASAN_OPTIONS=detect_leaks=0 ./examples/rudp/test_rudp)

rudp: examples/rudp/rudp.c plumshash.h
	$(CC) $(CFLAGS) -std=gnu11 -I. -o examples/rudp/rudp examples/rudp/rudp.c

# The gate itself: 20 binaries, one run each. The RUDP suite runs here via
# the rudp-test prerequisite, not a second time in this recipe.
test: all rudp-test
	$(call run_test,ASAN_OPTIONS=detect_leaks=0 ./test_sanitize)
	$(call run_test,./test_quality)
	@out=$$(./test_comb16); rc=$$?; \
	 rows=$$(printf '%s\n' "$$out" | grep -c 'maxgroup='); \
	 bad=$$(printf '%s\n' "$$out" | grep 'maxgroup=' | grep -vc 'distinct, maxgroup=1' || true); \
	 if [ "$$rc" -ne 0 ]; then echo "  FAIL: test_comb16 exited $$rc"; exit $$rc; \
	 elif [ "$$rows" -eq 66 ] && [ "$$bad" -eq 0 ]; then echo "  comb16: $$rows rows, 0 not fully distinct"; \
	 else { echo "  FAIL: comb16 rows=$$rows (want 66) bad=$$bad (want 0)"; printf '%s\n' "$$out" | grep -v 'distinct, maxgroup=1'; exit 1; }; fi
	$(call run_test,./test_security)
	$(call run_test,./test_headers)
	$(call run_test,./test_edge)
	$(call run_test,./test_extensive,RESULTS)
	$(call run_test,./test_hybrid)
	$(call run_test,ASAN_OPTIONS=detect_leaks=0 ./test_hybrid_security)
	$(call run_test,ASAN_OPTIONS=detect_leaks=0 ./test_hybrid_lifecycle)
	$(call run_test,./test_mt_chunk)
	$(call run_test,ASAN_OPTIONS=detect_leaks=0 ./test_epoch_race)
	$(call run_test,ASAN_OPTIONS=detect_leaks=0 ./test_map)
	$(call run_test,./test_bulk)
	$(call run_test,./test_perfect,RESULTS)
	$(call run_test,./test_index,RESULTS)
	$(call run_test,./test_collide,RESULTS)
	$(call run_test,./test_kw,RESULTS)
	$(call run_test,./test_udp,RESULTS)

# Benchmarks. `bench` writes the published min-of-7 tables to bench_results.txt
# (gitignored) and then raw bandwidth from bench_speed. Override the run count
# or pin to a core: make bench RUNS=5 PIN=0
RUNS ?=
PIN  ?=
bench: bench_compete bench_speed bench_hybrid bench_swiss
	python3 bench/bench_min7.py $(if $(RUNS),--runs $(RUNS),) $(if $(PIN),--pin $(PIN),) > bench_results.txt
	@echo "  -> bench_results.txt (tables)"
	./bench_speed
	@echo "  -> intern pool (single-threaded and multi-threaded sections kept separate)"
	./bench_hybrid
	@echo "  -> intern pool vs a Swiss table (same process, same hash)"
	./bench_swiss

# Mutation gates: reintroduce a known defect and require the suite to fail.
# The map's suite is the one with a script so far (see also
# examples/rudp/mutate.sh for the reliable-UDP model).
mutate-map: structures/plummap.h test_map.c plumshash.h
	sh mutate_map.sh

clean:
	rm -f $(BINS) examples/rudp/test_rudp examples/rudp/rudp
