#!/usr/bin/env bash
set -euo pipefail
ROOT=$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)
OUT=${1:-$(mktemp -d "${TMPDIR:-/tmp}/cupid-reboot-ring.XXXXXX")}
mkdir -p "$OUT"
CC=${CC:-cc}
"$CC" -std=c11 -Wall -Wextra -Werror -O2 \
    "$ROOT/tools/cupid_reboot_ring_model.c" -o "$OUT/model"
for scenario in win_then_busy two_threads quick_loser five_requests \
    winner_evicted no_init_sigterm unset_latch cleared_slot \
    reused_mid_read non_winner_panic budget; do
    "$OUT/model" --design=ring --scenario="$scenario" > "$OUT/$scenario.txt"
done
"$OUT/model" --design=last-writer --scenario=win_then_busy > "$OUT/last-writer.txt"
"$OUT/model" --design=ring-single-read --scenario=reused_mid_read \
    > "$OUT/reused_mid_read-single-read.txt"
(cd "$ROOT" && MODEL="$OUT/model" python3 -m unittest -v \
    tests.test_cupid_reboot_ring_model) 2>&1 | tee "$OUT/unittest.log"
bash -n "$ROOT/scripts/check-reboot-ring.sh"
echo "check-reboot-ring: PASS out=$OUT"
