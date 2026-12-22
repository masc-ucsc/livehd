#!/bin/bash
# This file is distributed under the BSD 3-Clause License. See LICENSE for details.

set -u

LHD="${LHD:-lhd/lhd}"
LHD="$(cd "$(dirname "$LHD")" && pwd)/$(basename "$LHD")"
SIMRT="${LHD_SIMRT:-$(dirname "$(readlink -f "$LHD" 2>/dev/null || echo "$LHD")")/lhd_simrt}"
[ -x "$SIMRT" ] || SIMRT="$(dirname "$LHD")/lhd_simrt"
export LHD_SIMRT="$SIMRT"
W="${TEST_TMPDIR:-/tmp/lhd_sim_restore_from_$$}"
mkdir -p "$W/old" "$W/new" "$W/more"
cd "$W" || exit 1

fail() {
  echo "FAIL: $*" >&2
  exit 1
}

cat > old/table.prp <<'PRP'
pub mod table(wr:Bool, at:U2, din:U9) -> (dout:U9@[0], both:U10@[0], odd:Bool@[1]) {
  reg row:[4]U9 = 0
  reg last:U9 = 7
  reg flag:Bool = false
  dout = last
  both = last + din
  odd = flag
  flag = row[at]#[0] != 0
  if wr {
    row[at] = din
    last = din
  }
}
PRP
cat > old/tb.prp <<'PRP'
const table = import("table.table")

test rows(n:U20 = 160) {
  mut d = table
  mut total:U32 = 0
  mut note = "none"
  tick n {
    puts("{clock} {d.dout} {d.both} {d.odd} {total} {note}")
    d.reset = clock < 2
    d.wr = (clock % 3) == 1
    d.at = clock & 3
    wrap d.din = clock * 29
    step
    wrap total += d.both
    if (clock % 40) == 9 { note = "n{d.dout:x}" }
    d.wr = false
    d.din = clock & 7
  }
}
PRP
python3 - <<'PY' || fail "the designs were not made"
base = open("old/table.prp").read()
test = open("old/tb.prp").read()
for name, edits in {
    "new": [("both = last + din", "both = din + last"), ("if wr {", "if wr == true {")],
    "more": [("  dout = last\n", "  reg gain:U4 = 9\n  if wr and din == 511 { gain = 2 }\n  dout = last ^ gain\n")],
}.items():
    text = base
    for old, new in edits:
        assert text.count(old) == 1, old
        text = text.replace(old, new)
    open(name + "/table.prp", "w").write(text)
    open(name + "/tb.prp", "w").write(test)
PY

for d in old new more; do
  (cd $d && "$LHD" sim tb.prp --workdir w --set sim.checkpoint_every=26 --set sim.checkpoint_max=0 > run.json 2> run.err) || fail "$d: $(cat $d/run.json $d/run.err)"
  [ "$(ls $d/w/ckpt/rows | tr '\n' ' ')" = "c104 c130 c156 c26 c52 c78 " ] || fail "$d saved $(ls $d/w/ckpt/rows | tr '\n' ' ')"
done
for c in old/w/ckpt/rows/c*; do
  copies=("$c"/*.dut.json)
  [ "${#copies[@]}" -eq 1 ] && cmp "${copies[0]}" "old/w/sim/$(basename "${copies[0]}")" || fail "$c holds no copy of the design's fields"
done

"$SIMRT" new/w/sim --no-checkpoint > all.out || fail "the run from cycle 0"
[ "$(wc -l < all.out)" -eq 161 ] || fail "the run printed $(wc -l < all.out) lines"
for at in 26 78 156; do
  "$SIMRT" new/w/sim --ckpt-dir r$at --checkpoint-every 26 --checkpoint-max 0 --restore-from old/w/ckpt/rows/c$at > r$at.out 2> r$at.err || fail "c$at: $(cat r$at.out r$at.err)"
  cmp <(tail -n +$((at + 1)) all.out) r$at.out || fail "c$at: other lines"
  grep -q "warning: started at cycle $at from old/w/ckpt/rows/c$at: nothing shows" r$at.err || fail "c$at: no warning: $(cat r$at.err)"
done
[ "$(ls r26/rows | tr '\n' ' ')" = "c104 c130 c156 c52 c78 " ] || fail "c26 saved $(ls r26/rows | tr '\n' ' ')"
for c in r26/rows/c*; do
  for f in state.bin frame.bin; do
    cmp "$c/$f" "new/w/ckpt/rows/$(basename "$c")/$f" || fail "$c/$f differs from the run from cycle 0"
  done
done
"$SIMRT" new/w/sim --ckpt-dir r26 --checkpoint-every 26 --checkpoint-max 0 --restart-cycle 110 > back.out 2> back.err || fail "back: $(cat back.err)"
grep -q 'no compatible checkpoint <= 110' back.err || fail "a run from cycle 0 took a checkpoint of a run with --restore-from: $(cat back.err)"
cmp all.out back.out || fail "back: other lines"

"$SIMRT" more/w/sim --no-checkpoint > more.out || fail "more: the run from cycle 0"
"$SIMRT" more/w/sim --no-checkpoint --restore-from old/w/ckpt/rows/c78 > more78.out 2> more78.err || fail "more: $(cat more78.err)"
cut -d' ' -f2- more78.out > got
tail -n +79 more.out | cut -d' ' -f2- > expected
cmp <(cut -d' ' -f1-3 expected) <(cut -d' ' -f1-3 got) || fail "more: the added register did not start at its power-on value"

refused() {
  local reason=$1 folder=$2
  shift 2
  "$SIMRT" new/w/sim --no-checkpoint --restore-from "$folder" "$@" > bad.out 2>&1 && fail "$folder started a run"
  grep -qF "the checkpoint $folder $reason" bad.out || fail "$folder: expected '$reason', got: $(cat bad.out)"
}
copy() {
  rm -rf "$1"
  cp -r old/w/ckpt/rows/c52 "$1"
}
refused "was saved with another seed" old/w/ckpt/rows/c52 --seed 5
refused "was saved with other simulation arguments" old/w/ckpt/rows/c52 +n=150
refused "does not describe the design it was saved from" nothing
copy no_fields
rm no_fields/*.dut.json
refused "is damaged" no_fields
copy short
head -c 8 old/w/ckpt/rows/c52/state.bin > short/state.bin
refused "is damaged" short
copy older
sed 's/"test":/"tset":/' old/w/ckpt/rows/c52/meta.json > older/meta.json
refused "does not describe the design it was saved from" older
"$SIMRT" new/w/sim --restore-from old/w/ckpt/rows/c52 --restart-cycle 52 > two.out 2>&1
[ $? -eq 2 ] && grep -q 'cannot be combined' two.out || fail "two starts: $(cat two.out)"

echo PASS
