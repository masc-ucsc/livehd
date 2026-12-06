#!/bin/bash
# This file is distributed under the BSD 3-Clause License. See LICENSE for details.

set -u

LHD="${LHD:-lhd/lhd}"
LHD="$(cd "$(dirname "$LHD")" && pwd)/$(basename "$LHD")"
SIMRT="${LHD_SIMRT:-$(dirname "$(readlink -f "$LHD" 2>/dev/null || echo "$LHD")")/lhd_simrt}"
[ -x "$SIMRT" ] || SIMRT="$(dirname "$LHD")/lhd_simrt"
export LHD_SIMRT="$SIMRT"
W="${TEST_TMPDIR:-/tmp/lhd_sim_print_pool_$$}"
mkdir -p "$W"
cd "$W" || exit 1

fail() {
  echo "FAIL: $*" >&2
  exit 1
}

cat > cnt.prp <<'PRP'
pub mod counter(enable:Bool) -> (value:U8@[0]) {
  reg count:U8 = 0
  value = count
  if enable { wrap count += 1 }
}
PRP
cat > tb.prp <<'PRP'
const counter = import("cnt.counter")

test direct(n:U20 = 40) {
  mut d = counter
  mut sum:U64 = 0
  tick n {
    d.enable = true
    d.reset = clock < 1
    step
    wrap sum += d.value
    puts("c={clock} v={d.value} x={d.value:x} b={sum:b}")
  }
  puts("end {sum}")
}

test both(n:U20 = 12) {
  mut d = counter
  tick n {
    d.enable = true
    d.reset = clock < 1
    step
    const line = "c={clock} v={d.value} x={d.value:x}"
    puts(line)
    puts("c={clock} v={d.value} x={d.value:x}")
  }
}
PRP

to_bin() {
  local v=$1 s=""
  [ "$v" -eq 0 ] && { echo 0; return; }
  while [ "$v" -gt 0 ]; do s="$((v % 2))$s"; v=$((v / 2)); done
  echo "$s"
}

"$LHD" sim tb.prp direct --workdir w --set sim.checkpoint_every=10 > direct.json 2> direct.err
grep -q '"status":"pass"' direct.json || fail "direct did not pass: $(tail -c 400 direct.json) $(cat direct.err)"
"$SIMRT" w/sim --test direct > direct.out || fail "lhd_simrt failed on direct"
expected=""
sum=0
for c in $(seq 0 39); do
  v=$c
  sum=$((sum + v))
  expected+="tb.prp:11:puts:c=$c v=$v x=$(printf '%x' "$v") b=$(to_bin "$sum")"$'\n'
done
expected+="tb.prp:13:puts:end $sum"$'\n'
expected+="PASS direct"
[ "$(cat direct.out)" = "${expected%$'\n'}" ] || fail "direct printed:
$(diff <(printf '%s\n' "$expected") direct.out | head -20)"
n_ckpt=0
for meta in w/ckpt/direct/c*/meta.json; do
  [ -f "$meta" ] || continue
  n_ckpt=$((n_ckpt + 1))
  grep -Eq '"strings": ?\[\]' "$meta" || fail "$meta holds strings: $(grep -o '"strings":\[[^]]*' "$meta" | head -c 400)"
done
[ "$n_ckpt" -ge 3 ] || fail "only $n_ckpt saved cycles in w/ckpt/direct"

"$LHD" sim tb.prp both --workdir wb --set sim.checkpoint_every=10 > both.json 2> both.err
grep -q '"status":"pass"' both.json || fail "both did not pass: $(tail -c 400 both.json) $(cat both.err)"
"$SIMRT" wb/sim --test both > both.out || fail "lhd_simrt failed on both"
via_var=$(grep '^tb.prp:23:puts:' both.out | sed 's/^tb.prp:23:puts://')
direct=$(grep '^tb.prp:24:puts:' both.out | sed 's/^tb.prp:24:puts://')
[ "$(printf '%s\n' "$via_var" | wc -l)" -eq 12 ] || fail "both: $(printf '%s\n' "$via_var" | wc -l) lines through the variable"
[ "$via_var" = "$direct" ] || fail "both: the two forms differ:
$(diff <(printf '%s\n' "$via_var") <(printf '%s\n' "$direct") | head -20)"
pool='"strings":['
for c in $(seq 0 9); do
  pool+="\"c=$c v=$c x=$(printf '%x' "$c")\","
done
pool="${pool%,}]"
grep -qF "$pool" wb/ckpt/both/c10/meta.json \
  || fail "both: wb/ckpt/both/c10/meta.json does not pool exactly the variable's 10 strings: $(grep -o '"strings":\[[^]]*' wb/ckpt/both/c10/meta.json | head -c 400)"

echo PASS
