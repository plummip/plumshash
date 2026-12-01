#!/bin/sh
# mutate_map.sh — prove test_map.c is not vacuous.
#
# Each mutation reintroduces a defect a hash table can plausibly have and
# asserts that the suite FAILS. A test that passes under a mutated
# implementation is not testing that claim. Scratch lives in build/mut-map
# because /tmp is not writable on this device.
#
# Usage: sh mutate_map.sh    (from the repo root; exit 0 = all caught)
set -e
SRC=structures/plummap.h
TEST=test_map.c
OUT=build/mut-map
mkdir -p "$OUT"
fails=0

mutate() {
    name=$1; from=$2; to=$3
    python3 - "$SRC" "$OUT/plummap.h" "$from" "$to" <<'PY'
import sys
src, dst, a, b = sys.argv[1:5]
s = open(src).read()
assert a in s, "anchor missing: %r" % a[:50]
open(dst, "w").write(s.replace(a, b, 1))
PY
    cp plumshash.h "$OUT/plumshash.h"
    # Compile the COPY: `#include "plummap.h"` resolves next to the including
    # file first, so the mutated header is only seen when the test source
    # sits beside it.
    cp "$TEST" "$OUT/test_map.c"
    # Same sanitizers as `make test`, so a mutation whose symptom is a heap
    # error fails the run rather than passing the assertions quietly.
    if ! gcc -O1 -g -std=c11 -I"$OUT" \
            -fsanitize=address,undefined -fno-sanitize-recover=all \
            -o "$OUT/t" "$OUT/test_map.c" 2>"$OUT/cc.log"; then
        echo "  $name: BUILD FAILED"; cat "$OUT/cc.log"; fails=$((fails + 1)); return 0
    fi
    # A crash is a caught mutation as much as a failed assertion is.
    if ASAN_OPTIONS=detect_leaks=0 ./"$OUT/t" >"$OUT/run.log" 2>&1; then
        echo "  $name: NOT CAUGHT (suite passed)"; fails=$((fails + 1))
    else
        echo "  $name: caught -> $(grep -m1 -E 'FAIL|ERROR|Results' "$OUT/run.log" | cut -c1-72)"
    fi
}

echo "mutations:"
mutate "key bytes not copied into the arena" \
    'if (klen) memcpy(m->arena.chunks[PL_LOC_CHUNK(loc)]->data + PL_LOC_OFFSET(loc), key, klen);' \
    '(void)0;'
mutate "delete writes EMPTY and breaks the chain" \
    'm->table->ctrl[sc.slot] = PL_CTRL_DELETED;' \
    'm->table->ctrl[sc.slot] = PL_CTRL_EMPTY;'
mutate "delete does not decrement the entry count" \
    '    m->n_entries--;' \
    '    (void)0;'
mutate "grow re-places a slot at the wrong coordinate" \
    'nt->slots[sc.insert] = s;' \
    'nt->slots[sc.insert] = s; nt->slots[sc.insert].key_loc ^= 8u;'
# The load threshold is deliberately NOT mutated: growing at 100% occupancy
# instead of 75% is slower, not incorrect, and this suite is a correctness
# gate.
mutate "iteration skips every second occupied slot" \
    '        it->i++;' \
    '        it->i += 2;'
mutate "stored length is off by one" \
    'm->table->slots[sc.insert].key_lf = PL_LF_MAKE(klen, PL_HASH_FP(h));' \
    'm->table->slots[sc.insert].key_lf = PL_LF_MAKE(klen + 1u, PL_HASH_FP(h));'
mutate "insert steps over a tombstone" \
    'out.insert = (first_del != UINT32_MAX) ? first_del : (group + _pl_ctz32(em));' \
    'out.insert = group + _pl_ctz32(em);'

if [ "$fails" -ne 0 ]; then
    echo "mutate_map: $fails NOT caught"; exit 1
fi
echo "mutate_map: all 7 caught"
