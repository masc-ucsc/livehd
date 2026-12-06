#!/bin/bash
# This file is distributed under the BSD 3-Clause License. See LICENSE for details.

set -u

LHD="${LHD:-lhd/lhd}"
LHD="$(cd "$(dirname "$LHD")" && pwd)/$(basename "$LHD")"
SIMRT="${LHD_SIMRT:-$(dirname "$(readlink -f "$LHD" 2>/dev/null || echo "$LHD")")/lhd_simrt}"
[ -x "$SIMRT" ] || SIMRT="$(dirname "$LHD")/lhd_simrt"
export LHD_SIMRT="$SIMRT"
W="${TEST_TMPDIR:-/tmp/lhd_sim_print_args_$$}"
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

bench() {
  mkdir -p "$1"
  cp cnt.prp "$1/"
  cat > "$1/tb.prp" <<PRP
const counter = import("cnt.counter")

test p {
  mut d = counter
  tick 3 {
    d.enable = true
    d.reset = clock < 1
    step
  }
  const a = 7
  $2
}
PRP
}

bench positional 'puts("a={a} v={d.value}")'
bench named 'puts(msg="a={a} v={d.value}")'
for c in positional named; do
  (cd "$c" && "$LHD" sim tb.prp p --workdir w > out.json 2> err.txt) || fail "$c: lhd sim failed: $(tail -c 400 "$c/out.json")"
  out=$(cd "$c" && "$SIMRT" w/sim) || fail "$c: lhd_simrt failed: $out"
  echo "$out" | grep -qx 'tb.prp:11:puts:a=7 v=2' || fail "$c: printed '$out'"
done

refused() {
  local c=$1 stmt=$2 want=$3 rc
  bench "$c" "$stmt"
  (cd "$c" && "$LHD" sim tb.prp p --workdir w > out.json 2> err.txt)
  rc=$?
  [ "$rc" -ne 0 ] || fail "$c: '$stmt' was not refused: $(cd "$c" && "$SIMRT" w/sim 2>&1)"
  grep -q '"code":"sim-print-argument"' "$c/err.txt" || fail "$c: no sim-print-argument diagnostic: $(cat "$c/err.txt")"
  grep -qF "$want" "$c/err.txt" || fail "$c: the diagnostic does not name '$want': $(cat "$c/err.txt")"
}

refused second_puts 'puts("x ", a)' '`puts` takes one message'
refused second_print 'print("x ", a)' '`print` takes one message'
refused priority 'puts(priority=2, msg="m")' 'the `puts` argument `priority`'
refused file 'puts(msg="m", file="side.log")' 'the `puts` argument `file`'
refused other 'print(color="m")' 'the `print` argument `color`'

echo PASS
