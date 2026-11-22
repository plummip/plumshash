#!/bin/sh
# mutate.sh — prove test_rudp.c is not vacuous.
#
# Each mutation reintroduces one of the defects the file was fixed for and
# asserts that the suite FAILS. A test that passes under a mutated
# implementation is not testing that claim. Scratch lives in build/rudp/mut
# because /tmp is not writable on this device.
#
# Usage: sh examples/rudp/mutate.sh    (from the repo root; exit 0 = all caught)
set -e
cd "$(dirname "$0")/../.."
SRC=examples/rudp/rudp.c
TEST=examples/rudp/test_rudp.c
OUT=build/rudp/mut
mkdir -p "$OUT"
fails=0

mutate() {
    name=$1; from=$2; to=$3
    python3 - "$SRC" "$OUT/rudp.c" "$from" "$to" <<'PY'
import sys
src, dst, a, b = sys.argv[1:5]
s = open(src).read()
assert a in s, "anchor missing: %r" % a[:40]
open(dst, "w").write(s.replace(a, b, 1))
PY
    cp "$TEST" "$OUT/test_rudp.c"
    if ! gcc -O1 -g -std=c11 -I. -I"$OUT" -o "$OUT/t" "$OUT/test_rudp.c" 2>"$OUT/cc.log"; then
        echo "  $name: BUILD FAILED"; cat "$OUT/cc.log"; fails=$((fails + 1)); return
    fi
    # A crash is a caught mutation as much as a failed assertion is.
    if ./"$OUT/t" >"$OUT/run.log" 2>&1; then
        echo "  $name: NOT CAUGHT (suite passed)"; fails=$((fails + 1))
    else
        echo "  $name: caught -> $(grep -m1 -E 'FAIL|ERROR|test_rudp' "$OUT/run.log" | cut -c1-70)"
    fi
}

echo "mutations:"
mutate "checksum covers its own field" \
    '#define RUDP_SUM_A_SZ  (RUDP_SUM_OFF)' \
    '#define RUDP_SUM_A_SZ  (sizeof(Header))'
mutate "queue sized 64 (parity dropped)" \
    '#define RUDP_QUEUE_MAX  (RUDP_MAX_K + RUDP_MAX_PARITY)' \
    '#define RUDP_QUEUE_MAX  64'
mutate "residual chained across the frame" \
    'for (uint32_t i = 0; i < f->k; i++) to_residual(f->data[i], f->res[i], f->len);' \
    'for (uint32_t i = 0; i < f->k; i++) { to_residual(f->data[i], f->res[i], f->len); for (uint32_t x = 1; x < f->len; x++) f->res[i][x] ^= f->res[i][x-1]; }'
mutate "wire length unchecked" \
    'if (p->hdr.len > RUDP_PAYLOAD) return false;' \
    '(void)0;'

if [ "$fails" -ne 0 ]; then
    echo "mutate: $fails NOT caught"; exit 1
fi
echo "mutate: all 4 caught"
