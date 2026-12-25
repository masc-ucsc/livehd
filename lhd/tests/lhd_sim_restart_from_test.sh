#!/bin/bash
# This file is distributed under the BSD 3-Clause License. See LICENSE for details.

set -u

LHD="${LHD:-lhd/lhd}"
LHD="$(cd "$(dirname "$LHD")" && pwd)/$(basename "$LHD")"
SIMRT="${LHD_SIMRT:-$(dirname "$(readlink -f "$LHD" 2>/dev/null || echo "$LHD")")/lhd_simrt}"
[ -x "$SIMRT" ] || SIMRT="$(dirname "$LHD")/lhd_simrt"
export LHD_SIMRT="$SIMRT"
W="${TEST_TMPDIR:-/tmp/lhd_sim_restart_from_$$}"
mkdir -p "$W/base"
cd "$W" && W=$(pwd -P) || exit 1

fail() {
  echo "FAIL: $*" >&2
  exit 1
}

# A failing run goes to its end too, so every case compares all the checkpoints.
EVERY="--set sim.checkpoint_every=34 --set sim.checkpoint_max=0 --set sim.stop_after_fail=none"

cat > base/tank.prp <<'PRP'
pub mod valve(open:Bool, flow:U12) -> (out:U12@[0]) {
  reg inside:U12 = 0
  out = inside
  if open { inside = flow }
}

pub mod tank(fill:Bool, din:U12) -> (dout:U12@[0], share:U12@[0], high:Bool@[1]) {
  reg level:U12 = 5
  reg above:Bool = false
  reg spare:U12 = 1
  reg spent:U12 = 0
  const inlet = valve(open = fill, flow = din)
  dout = level
  share = spent / din#[0..=4]
  high = above
  above = level > 3000
  spare = din
  wrap spent += inlet#[0..=5]
  if fill { level = din } else { wrap level += inlet#[0..=3] + 3 }
}
PRP
cat > base/tb.prp <<'PRP'
const tank = import("tank.tank")

test drain(n:U20 = 290, extra:U4 = std.valueplusarg("bias", 0)) {
  mut d = tank
  mut total:U32 = 0
  mut seen:[4]U12 = 0
  mut note = "none"
  d.din = 9
  step 3
  tick n {
    d.fill = (clock % 13) == 6
    wrap d.din = clock * 11
    if (clock % 5) != 4 { step }
    wrap total += d.dout + extra
    seen[clock & 3] = d.dout
    if (clock % 50) == 0 { note = "c{clock}:{d.dout:x}" }
    if (clock % 7) == 2 { puts("{note} {d.dout} {d.high} {total} {seen[1]}") }
    assert(d.dout != 900 and d.dout != 2192, "odd {note}")
    assert(d.dout < 3240, "level {d.dout} at {clock}")
  }
  puts("then {total}")
  tick 90 {
    d.fill = false
    step
    wrap total += d.share
    if (clock % 9) == 4 { puts("{note} {total}") }
  }
  puts("end {total} {note}")
}
PRP

cat > edit.py <<'PY'
import sys

source, target, *edits = sys.argv[1:]
text = open(source).read()
for old, new in zip(edits[::2], edits[1::2]):
    assert old in text, old
    text = text.replace(old, new)
open(target, "w").write(text)
PY
variant() {
  local name=$1
  shift
  mkdir -p "$name"
  cp base/tb.prp "$name/tb.prp"
  python3 edit.py base/tank.prp "$name/tank.prp" "$@" || fail "$name was not made"
}
variant rewritten 'if fill {' 'if fill == true {' ' + 3 }' ' + 1 + 2 }'
variant late 'if fill {' 'if fill and din < 2100 {'
variant early 'level:U12 = 5' 'level:U12 = 6' ' + 3 }' ' + 4 }'
variant hidden '+= inlet#[0..=5]' '+= inlet#[0..=6]'
variant renamed 'level' 'height'
variant wider 'spent:U12' 'spent:U14' 'share = spent' 'share = spent#[0..=11]'
variant kept '  dout = level' '  reg last:U12 = 0
  dout = level ^ (last & 1)' '  high = above' '  high = above
  last = din'
variant used 'high = above' 'high = above or spare#[3] != 0'
variant doubled '  dout = level' '  const second = valve(open = fill, flow = level)
  dout = level' 'inlet#[0..=3]' '(inlet ^ second)#[0..=3]'

lines() { grep '^    ' "$1"; }

(cd base && "$LHD" sim tb.prp +bias=3 --workdir w $EVERY > run.json 2> run.err) || fail "base: $(cat base/run.json base/run.err)"
[ "$(ls base/w/ckpt/drain | wc -l)" -eq 11 ] || fail "base saved $(ls base/w/ckpt/drain | tr '\n' ' ')"

cat > result.py <<'PY'
import json, sys

(test,) = json.load(open(sys.argv[1]))["tests"]
for key in ("restart", "sim_ns"):
    test.pop(key, None)
print(test["status"], test["sim_cycles"], json.dumps(test, sort_keys=True))
PY
cat > compare.py <<'PY'
import json, pathlib, struct, sys


def fields(folder):
    out = {}
    for path in folder.glob("*.dut.json"):
        dut = json.loads(path.read_text())
        raw = (folder / "state.bin").read_bytes()
        words = struct.unpack("<%dQ" % (len(raw) // 8), raw)
        for f in dut["fields"]:
            if f.get("pruned"):
                continue
            size = (f["stride_bits"] * f["entries"] + 63) // 64 if f["kind"] == 3 else (f["bits"] + 63) // 64
            out[f["kind"], f["name"], f["bits"]] = words[f["word"] : f["word"] + size]
    return out


old, new, again = [pathlib.Path(p) for p in sys.argv[1:4]]
names = sorted((p.name for p in new.iterdir()), key=lambda name: int(name[1:]))
assert names == sorted((p.name for p in again.iterdir()), key=lambda name: int(name[1:])), (names, sorted(again.iterdir()))
for name in names:
    for file in ("state.bin", "frame.bin"):
        assert (new / name / file).read_bytes() == (again / name / file).read_bytes(), (name, file)
same = 0
first = [""]
for name in names:
    a, b = fields(old / name), fields(new / name)
    differ = ["d." + k[1] for k in b if k in a and k[0] != 1 and b[k] != a[k]]
    if not differ and (old / name / "frame.bin").read_bytes() != (new / name / "frame.bin").read_bytes():
        differ = ["the test's own variables"]
    if not differ:
        same += 1
    elif first == [""]:
        first = ["; first difference at cycle %s in %s" % (name[1:], where) for where in differ]
(said,) = [line for line in open(sys.argv[4]).read().splitlines() if " checkpoints in " in line]
report = "lhd sim: %d of %d checkpoints in %s agree with this run" % (same, len(names), old)
assert said in [report + end for end in first], (said, report, first)
print(same)
PY

for item in rewritten:11 late:5 early:0 hidden:0 renamed:11 wider:11 kept:0 used:11 doubled:0; do
  v=${item%:*}
  cd "$W/$v" || fail "no folder $v"
  "$LHD" sim tb.prp +bias=3 --workdir plain $EVERY --diag-fmt pretty --result-json plain.json > plain.out 2> plain.err
  code=$?
  result=$(python3 ../result.py plain.json) || fail "$v: $(cat plain.out plain.err)"
  echo "$v: $result"
  for jobs in 1 4; do
    "$LHD" sim tb.prp +bias=3 --workdir w$jobs $EVERY --diag-fmt pretty --set lhd.jobs=$jobs --restart-from ../base/w --result-json w$jobs.json > w$jobs.out 2> w$jobs.err
    [ $? -eq $code ] || fail "$v, $jobs jobs: expected exit code $code: $(cat w$jobs.out w$jobs.err)"
    [ "$(python3 ../result.py w$jobs.json)" = "$result" ] || fail "$v, $jobs jobs: expected '$result', got: $(cat w$jobs.json)"
    cmp <(lines plain.out) <(lines w$jobs.out) || fail "$v, $jobs jobs: other lines"
    cmp plain.err <(grep -v ' checkpoints in ' w$jobs.err) || fail "$v, $jobs jobs: other messages: $(cat w$jobs.err)"
    same=$(python3 ../compare.py "$W/base/w/ckpt/drain" plain/ckpt/drain w$jobs/ckpt/drain w$jobs.err) || fail "$v, $jobs jobs: other checkpoints"
    [ "$same" -eq "${item#*:}" ] || fail "$v, $jobs jobs: $same checkpoints agree"
  done
  "$LHD" sim tb.prp +bias=3 --workdir w4 $EVERY --diag-fmt pretty --restart-from w4 > next.out 2> next.err
  [ $? -eq $code ] || fail "$v, again: expected exit code $code: $(cat next.out next.err)"
  cmp <(lines plain.out) <(lines next.out) || fail "$v, again: other lines"
  grep -q "^lhd sim: 11 of 11 checkpoints in .*/w4/ckpt/drain agree with this run$" next.err || fail "$v, again: $(cat next.err)"
done
# The default stop after a failure lands on the same cycle whatever ran ahead.
(
  cd "$W/late" || fail "no folder late"
  STOP="+bias=3 --set sim.checkpoint_every=34 --set sim.checkpoint_max=0 --diag-fmt pretty"
  "$LHD" sim tb.prp $STOP --workdir stop --result-json stop.json > stop.out 2> stop.err
  result=$(python3 ../result.py stop.json) || fail "stop: $(cat stop.out stop.err)"
  [ "${result%% \{*}" = "fail 221" ] || fail "stop: $result"
  for jobs in 1 4; do
    "$LHD" sim tb.prp $STOP --workdir stop$jobs --set lhd.jobs=$jobs --restart-from ../base/w --result-json stop$jobs.json > stop$jobs.out 2> stop$jobs.err
    [ "$(python3 ../result.py stop$jobs.json)" = "$result" ] || fail "stop, $jobs jobs: $(cat stop$jobs.json)"
    cmp <(lines stop.out) <(lines stop$jobs.out) || fail "stop, $jobs jobs: other lines"
  done
) || exit 1
[ "$(lines plain.out | wc -l)" -gt 50 ] || fail "only $(lines plain.out | wc -l) lines"
grep -c 'division by zero' plain.err | grep -qx 1 || fail "expected one warning: $(cat plain.err)"

cp -r "$W/base/w" "$W/some"
for c in $(ls "$W/some/ckpt/drain" | tr -d c | sort -n | awk 'NR % 3 != 0'); do
  rm -r "$W/some/ckpt/drain/c$c"
done
cd "$W/rewritten" || fail "no folder rewritten"
"$LHD" sim tb.prp +bias=3 --workdir wsome --diag-fmt pretty --restart-from ../some > some.out 2> some.err || fail "some: $(cat some.out some.err)"
cmp <(lines plain.out) <(lines some.out) || fail "some: other lines"
grep -qF "lhd sim: 3 of 3 checkpoints in $W/some/ckpt/drain agree with this run" some.err || fail "some: $(cat some.err)"

restarts() {
  local unit=$1 every=$2 item v jobs said
  shift 2
  cp first.prp $unit.prp
  "$LHD" sim tb.prp --workdir first --set sim.checkpoint_every=$every --set sim.checkpoint_max=0 > first.out 2>&1 || fail "$unit: $(cat first.out)"
  for item in "$@"; do
    v=${item%%:*}
    cp $v.prp $unit.prp
    "$LHD" sim tb.prp --workdir plain_$v --diag-fmt pretty > plain.out 2>&1 || fail "$v: $(cat plain.out)"
    for jobs in 1 4; do
      "$LHD" sim tb.prp --workdir w_$v --diag-fmt pretty --set lhd.jobs=$jobs --restart-from first > w.out 2> w.err || fail "$v: $(cat w.out w.err)"
      cmp <(lines plain.out) <(lines w.out) || fail "$v, $jobs jobs: other lines"
      said=$(sed -n 's|^lhd sim: \(.*\) checkpoints in .*/first/ckpt/[a-z]* agree with this run|\1|p' w.err)
      [ "$said" = "${item#*:}" ] || fail "$v, $jobs jobs: $(cat w.err)"
    done
  done
}

mkdir "$W/pump" && cd "$W/pump" || fail "no folder pump"
cat > first.prp <<'PRP'
pub mod pump(din:U8) -> (dout:U8@[0], gap:U46@[0], on:Bool@[0], rest:U46@[0], more:U5@[0]) {
  reg level:U8 = 3
  reg busy:Bool = false
  dout = level
  on = true
  rest = 3
  more = 17
  if busy { gap = 1 + level#[0..=1] } else { gap = 2 }
  busy = true
  wrap level += din
}
PRP
cat > tb.prp <<'PRP'
const pump = import("pump.pump")

test fill {
  mut p = pump
  tick 17 {
    p.din = clock#[0..=2]
    step p.gap
    puts("{clock} {p.dout}")
  }
  if p.dout != 0 {
    tick p.rest {
      if p.on { step }
    }
  }
  tick 40 {
    p.din = clock#[1..=3]
    step p.gap
    puts("{clock} {p.dout}")
  }
  tick p.more {
    step
    puts("more {p.dout}")
  }
}
PRP
python3 ../edit.py first.prp added.prp 'gap = 1 + level#[0..=1]' 'wrap gap = level#[0..=1] + spare - 72' 'busy = true' 'busy = true
  spare = 73' '  dout' '  reg spare:U46 = 0
  dout' || fail "added was not made"
python3 ../edit.py first.prp idle.prp 'on = true' 'on = spare != 0' 'rest = 3' 'wrap rest = spare - 72' 'busy = true' 'if !busy { spare = 75 }
  busy = true' '  dout' '  reg spare:U46 = 0
  dout' || fail "idle was not made"
python3 ../edit.py first.prp ended.prp 'more = 17' 'more = 1' || fail "ended was not made"
python3 ../edit.py first.prp slower.prp 'if busy {' 'if level > 150 { gap = 9 } elif busy {' || fail "slower was not made"
restarts pump 6 "added:12 of 12" "idle:12 of 12" "slower:2 of 12; first difference at cycle 21 in p.level" \
  "ended:9 of 12; first difference at cycle 61 in the length of the test"

mkdir "$W/hold" && cd "$W/hold" || fail "no folder hold"
cat > first.prp <<'PRP'
pub mod hold(open:Bool, show:Bool, din:U8) -> (dout:U8@[0]) {
  reg inside:U8:[latch=true, reset_pin=false] = 0b?
  reg turns:U8 = 0
  if show { dout = inside } else { dout = turns }
  if open { inside = din }
  wrap turns += 1
}
PRP
cat > tb.prp <<'PRP'
const hold = import("hold.hold")

test keep {
  mut h = hold
  mut dout = regref(h.dout)
  mut turns = regref(h.turns)
  mut total:U32 = 0
  tick 37 {
    wrap total += h.dout
    h.din = clock + 9
    h.open = (clock % 6) == 5
    h.show = (clock % 6) == 2
    if (clock % 7) != 4 { step }
    puts("{clock} {h.dout} {total}")
    h.din = 0
    dout = clock#[0..=2]
    turns = clock#[0..=3]
  }
}
PRP
python3 ../edit.py first.prp wide.prp 'din:U8' 'din:U11' 'inside = din' 'inside = din#[0..=7]' || fail "wide was not made"
python3 ../edit.py first.prp twice.prp 'turns += 1' 'turns += 2' || fail "twice was not made"
python3 ../edit.py first.prp row.prp '  reg turns' '  reg row:[8]U8 = 0
  reg turns' 'dout = inside }' 'dout = inside ^ row[din#[0..=2]] }' 'inside = din }' 'inside = din }
  if !show { row[din#[0..=2]] = din }' || fail "row was not made"
restarts hold 1 "wide:31 of 31" "row:31 of 31" "twice:0 of 31; first difference at cycle 1 in h.turns"

mkdir "$W/other" && cd "$W/other" || fail "no folder other"
cp ../base/tank.prp .
python3 ../edit.py ../base/tb.prp tb.prp 'clock % 50' 'clock % 40'
"$LHD" sim tb.prp +bias=3 --workdir plain $EVERY --diag-fmt pretty > plain.out 2> plain.err || fail "other: $(cat plain.out plain.err)"
"$LHD" sim tb.prp +bias=3 --workdir w $EVERY --diag-fmt pretty --restart-from ../base/w > w.out 2> w.err || fail "other: $(cat w.out w.err)"
cmp <(lines plain.out) <(lines w.out) || fail "other: other lines"
grep -qF "no checkpoint in $W/base/w/ckpt/drain can start this run (c381 was saved with another testbench); running from cycle 0" w.err || fail "other: $(cat w.err)"

"$LHD" sim tb.prp --restart-from ../base/w --restart-cycle 40 > two.out 2>&1
[ $? -eq 2 ] && grep -q -- '--restart-from cannot be combined with --restart-cycle' two.out || fail "two starts: $(cat two.out)"
"$LHD" sim tb.prp --restart-from nothing > nothing.out 2>&1
[ $? -eq 3 ] && grep -q -- "--restart-from directory 'nothing' does not exist" nothing.out || fail "no folder: $(cat nothing.out)"
echo PASS
