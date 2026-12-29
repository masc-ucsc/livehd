#!/bin/bash
# This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#
# The cone cache of `lhd formal verify --workdir` keys a goal by its footprint:
# its cone, the assumes in force whose cones meet it, and the reset length only
# when its cone holds state that the length decides. Every case runs a base
# design, then an edit on the base's workdir, then the same edit on an empty
# workdir: the two runs of the edit must give every goal the same verdict
# (proven, refuted or open).
#   * an assume a goal reads, edited: the goal is checked again (and refuted
#     when the edit breaks it); an assume it does not read: the goal is reused;
#   * two instances of one unit with different contracts: a goal moved from one
#     to the other is checked again; two instances that pose the same
#     obligation solve it once;
#   * the clash and rewire probes (two units with the same output name);
#   * a checked assume (a formal block's helper fact) is stored and reused, and
#     an edit of it does not reopen the goals (a proven helper is implied);
#   * a longer reset: goals with no state, or with state the reset sets, are
#     reused; a goal over a register with no reset value is checked again;
#   * an assume moved between two alike registers with no reset value: the goal
#     that reads both is checked again;
#   * two iterations of one loop body are two goals, in one run and the next.

set -u
LHD="${LHD:-lhd/lhd}"
case "$LHD" in /*) ;; *) LHD="$PWD/$LHD" ;; esac
W="${TEST_TMPDIR:-/tmp/lhd_formal_cone_cache_footprint_$$}"
rm -rf "$W"
mkdir -p "$W"

fail() {
  echo "FAIL: $*" >&2
  exit 1
}

# run <dir> <workdir> <name> <args...>: verify <dir>/<dir>.prp (+ any .verify.prp)
run() {
  local d="$1" wd="$2" name="$3"
  shift 3
  OUT="$W/$name.out"
  local side=()
  [ -f "$W/$d/$d.verify.prp" ] && side=("$d.verify.prp")
  (cd "$W/$d" && "$LHD" formal verify "$d.prp" ${side[@]+"${side[@]}"} --top "$d" --set formal.bound=4 --set lhd.jobs=1 --workdir "$W/$wd" "$@") >"$OUT" 2>&1
  RC=$?
}
# words <out>: "<goal> <verdict>" per assert/checked assume row, sorted. The
# verdict is proven, refuted or open: a reused proof of every cycle may be
# stronger than the cold run's bounded one, never of another kind.
words() {
  grep -E "^  (assert|assume) .*: (PROVEN|REFUTED|TIMEOUT|UNDECIDED|OPEN)" "$1" | sed -E "s/^  (assert|assume)[^\"]*\"([^\"]*)\"( \[[^]]*\])?: ([A-Z]+).*/\2\3 \4/" | sort
}
row() {  # <goal> <verdict> [reused|fresh|twin]
  local line
  line=$(grep -E "^  (assert|assume) .*\"'?$1'?\"" "$OUT" | head -1) || true
  [ -n "$line" ] || fail "no goal $1: $(cat "$OUT")"
  echo "$line" | grep -q -- "$2" || fail "goal $1 is not $2: $line"
  case "${3:-}" in
    reused) echo "$line" | grep -q 'reused from cone cache' || fail "goal $1 is not reused: $line" ;;
    fresh) echo "$line" | grep -q 'reused from cone cache' && fail "goal $1 is reused: $line" ;;
  esac
  return 0
}
design() {  # <dir> <text>
  mkdir -p "$W/$1"
  printf '%s\n' "$2" >"$W/$1/$1.prp"
}

# ── an assume a goal reads, and one it does not ─────────────────────────────
RD='pub mod rd(a:U8, b:U8) -> (o:U8@[], p:U8@[])
  requires(a < 100, "lim_a")
  requires(b < 7, "lim_b")
  ensures(o < 100, "o")
  ensures(p < 7, "p")
{
  o = a
  p = b
}'
design rd "$RD"
mkdir -p "$W/rd_b" "$W/rd_a"
sed -e 's/b < 7, "lim_b"/b < 5, "lim_b"/' "$W/rd/rd.prp" >"$W/rd_b/rd.prp"
sed -e 's/a < 100, "lim_a"/a < 200, "lim_a"/' "$W/rd/rd.prp" >"$W/rd_a/rd.prp"
runr() { (cd "$W/$1" && "$LHD" formal verify rd.prp --top rd --set formal.bound=4 --set lhd.jobs=1 --workdir "$W/$2") >"$W/$3.out" 2>&1; RC=$?; OUT="$W/$3.out"; }
# lim_b changes: o does not read b (reused), p does (checked again)
runr rd wd_rd rd_base
[ "$RC" -eq 0 ] || fail "rd base: rc=$RC: $(cat "$OUT")"
runr rd_b wd_rd rd_b_incr
[ "$RC" -eq 0 ] || fail "rd_b: rc=$RC: $(cat "$OUT")"
row ensures.o PROVEN reused
row ensures.p PROVEN fresh
runr rd_b wd_rd_b_cold rd_b_cold
diff <(words "$W/rd_b_cold.out") <(words "$W/rd_b_incr.out") || fail "rd_b: incremental and cold disagree"
# lim_a weakens: o reads a and is refuted; p is reused
runr rd wd_rd2 rd_base2
runr rd_a wd_rd2 rd_a_incr
[ "$RC" -eq 10 ] || fail "rd_a: rc=$RC, expected 10: $(cat "$OUT")"
row ensures.o REFUTED fresh
row ensures.p PROVEN reused
runr rd_a wd_rd_a_cold rd_a_cold
[ "$RC" -eq 10 ] || fail "rd_a cold: rc=$RC: $(cat "$OUT")"
diff <(words "$W/rd_a_cold.out") <(words "$W/rd_a_incr.out") || fail "rd_a: incremental and cold disagree"

# ── two instances of one unit ───────────────────────────────────────────────
TWO='mod cp(i:U8) -> (o:U8@[])
  ensures(o == i, "same")
{
  o = i
}
mod ctr(en:Bool) -> (q:U8@[])
  ensures(q < 10, "range")
{
  reg n:U8 = 0
  q = n
  if en {
    if n == 9 { n = 0 } else { wrap n = n + 1 }
  }
}
pub mod two(a:U8, b:U8, e1:Bool, e2:Bool) -> (r:U8@[], s:U8@[], q1:U8@[], q2:U8@[])
  requires(a < 10, "small")
  ensures(r < 10, "r")
{
  const x1 = cp(i=a)
  const x2 = cp(i=b)
  r = x1.o
  s = x2.o
  const c1 = ctr(en=e1)
  const c2 = ctr(en=e2)
  q1 = c1.q
  q2 = c2.q
}'
design two "$TWO"
mkdir -p "$W/two_e"
sed -e 's/  r = x1.o/  r = x2.o/; s/  s = x2.o/  s = x1.o/' "$W/two/two.prp" >"$W/two_e/two.prp"
run2() { (cd "$W/$1" && "$LHD" formal verify two.prp --top two --set formal.bound=4 --set lhd.jobs=1 --workdir "$W/$2") >"$W/$3.out" 2>&1; RC=$?; OUT="$W/$3.out"; }
run2 two wd_two two_base
[ "$RC" -eq 0 ] || fail "two base: rc=$RC: $(cat "$OUT")"
# the counter's goal in its two instances is one obligation: solved once
[ "$(grep -cE "^  assert .*\"'ensures.range'\".*PROVEN" "$OUT")" -eq 2 ] || fail "two: both instances' goals must be proven: $(cat "$OUT")"
[ "$(grep -cE "^  assert .*\"'ensures.range'\".*the same obligation as" "$OUT")" -eq 1 ] || fail "two: one instance's goal must take the other's proof: $(cat "$OUT")"
run2 two_e wd_two two_incr
[ "$RC" -eq 10 ] || fail "two edit incremental: rc=$RC, expected 10: $(cat "$OUT")"
row ensures.r REFUTED fresh
run2 two_e wd_two_cold two_cold
[ "$RC" -eq 10 ] || fail "two edit cold: rc=$RC: $(cat "$OUT")"
diff <(words "$W/two_cold.out") <(words "$W/two_incr.out") || fail "two: incremental and cold disagree"

# ── clash and rewire: two closed units with the same output name ────────────
UNITS='mod xs(i:U8) -> (o:U8@[])
  ensures(o < 10, "small")
{
  o = i & 7
}
mod ys(i:U8) -> (o:U8@[])
  ensures(true, "closed")
{
  o = i
}'
design clash "$UNITS
pub mod clash(i:U8) -> (ra:U8@[], rb:U8@[])
  ensures(ra < 10, \"ra\")
  ensures(rb < 10, \"rb\")
{
  const x = xs(i=i)
  const y = ys(i=i)
  ra = x.o
  rb = y.o
}"
run clash wd_clash clash1
[ "$RC" -eq 10 ] || fail "clash run 1: rc=$RC: $(cat "$OUT")"
run clash wd_clash clash2
[ "$RC" -eq 10 ] || fail "clash run 2: rc=$RC: $(cat "$OUT")"
row ensures.rb REFUTED
row ensures.ra PROVEN reused
design rewire "$UNITS
pub mod rewire(i:U8) -> (r:U8@[], s:U8@[])
  ensures(r < 10, \"r\")
{
  const x = xs(i=i)
  const y = ys(i=i)
  r = x.o
  s = y.o
}"
mkdir -p "$W/rewire_e"
sed -e 's/  r = x.o/  r = y.o/; s/  s = y.o/  s = x.o/' "$W/rewire/rewire.prp" >"$W/rewire_e/rewire.prp"
runw() { (cd "$W/$1" && "$LHD" formal verify rewire.prp --top rewire --set formal.bound=4 --set lhd.jobs=1 --workdir "$W/$2") >"$W/$3.out" 2>&1; RC=$?; OUT="$W/$3.out"; }
runw rewire wd_rw rewire_base
[ "$RC" -eq 0 ] || fail "rewire base: rc=$RC: $(cat "$OUT")"
runw rewire_e wd_rw rewire_incr
[ "$RC" -eq 10 ] || fail "rewire incremental: rc=$RC, expected 10: $(cat "$OUT")"
runw rewire_e wd_rw_cold rewire_cold
diff <(words "$W/rewire_cold.out") <(words "$W/rewire_incr.out") || fail "rewire: incremental and cold disagree"

# ── a checked assume is stored ──────────────────────────────────────────────
design cnt 'pub mod cnt(en:Bool) -> (q:U8@[]) {
  reg n:U8 = 0
  q = n
  if en {
    if n == 9 { n = 0 } else { wrap n = n + 1 }
  }
}'
printf 'const d = import("cnt.cnt")\nformal cnt.lim {\n  mut c = d\n  assume(c.n < 10, "bound")\n  assert(c.n != 12, "never12")\n}\n' >"$W/cnt/cnt.verify.prp"
run cnt wd_cnt cnt1
[ "$RC" -eq 0 ] || fail "cnt run 1: rc=$RC: $(cat "$OUT")"
row bound PROVEN fresh
run cnt wd_cnt cnt2
[ "$RC" -eq 0 ] || fail "cnt run 2: rc=$RC: $(cat "$OUT")"
row bound PROVEN reused
row never12 PROVEN reused
mkdir -p "$W/cnt_e"
cp "$W/cnt/cnt.prp" "$W/cnt_e/cnt.prp"
sed -e 's/c.n < 10, "bound"/c.n < 11, "bound"/' "$W/cnt/cnt.verify.prp" >"$W/cnt_e/cnt.verify.prp"
(cd "$W/cnt_e" && "$LHD" formal verify cnt.prp cnt.verify.prp --top cnt --set formal.bound=4 --set lhd.jobs=1 --workdir "$W/wd_cnt") >"$W/cnt_incr.out" 2>&1
OUT="$W/cnt_incr.out"
row bound PROVEN fresh
row never12 PROVEN reused  # a proven helper is implied by the design: it never decides a goal's truth
(cd "$W/cnt_e" && "$LHD" formal verify cnt.prp cnt.verify.prp --top cnt --set formal.bound=4 --set lhd.jobs=1 --workdir "$W/wd_cnt_cold") >"$W/cnt_cold.out" 2>&1
diff <(words "$W/cnt_cold.out") <(words "$W/cnt_incr.out") || fail "cnt: incremental and cold disagree"

# ── a longer reset ──────────────────────────────────────────────────────────
design hold 'pub mod hold(a:U8, en:Bool) -> (o:U8@[], c:U8@[], f:U8@[])
  ensures(o < 128, "comb")
  ensures(c < 10, "reset")
  ensures(f < 10, "free")
{
  o = a & 127
  reg n:U8 = 0
  c = n
  if en {
    if n == 9 { n = 0 } else { wrap n = n + 1 }
  }
  reg r:U8 = nil
  f = r
  r = n
}'
run hold wd_hold hold2 --set formal.reset_cycles=2
[ "$RC" -eq 0 ] || fail "hold base: rc=$RC: $(cat "$OUT")"
run hold wd_hold hold3 --set formal.reset_cycles=3
[ "$RC" -eq 0 ] || fail "hold longer: rc=$RC: $(cat "$OUT")"
grep -q "after 3 reset cycle" "$OUT" || fail "hold: the reset is not longer: $(cat "$OUT")"
row ensures.comb PROVEN reused
row ensures.reset PROVEN reused
row ensures.free PROVEN fresh  # r has no reset value: what it holds when checking starts depends on the reset length
run hold wd_hold_cold hold3_cold --set formal.reset_cycles=3
diff <(words "$W/hold3_cold.out") <(words "$W/hold3.out") || fail "hold: incremental and cold disagree"

# ── an assume moved between two alike registers with no reset value ────────
design att 'pub mod att(en:Bool) -> (x:U8@[], y:U8@[]) {
  reg r1:U8 = nil
  reg r2:U8 = nil
  if en {
    r1 = 0
    r2 = 0
  }
  assume_nocheck(r1 == 0)
  assert(r1 <= r2, "le")
  x = r1
  y = r2
}'
mkdir -p "$W/att_e"
sed -e 's/assume_nocheck(r1 == 0)/assume_nocheck(r2 == 0)/' "$W/att/att.prp" >"$W/att_e/att.prp"
runa() { (cd "$W/$1" && "$LHD" formal verify att.prp --top att --set formal.bound=4 --set lhd.jobs=1 --workdir "$W/$2") >"$W/$3.out" 2>&1; RC=$?; OUT="$W/$3.out"; }
runa att wd_att att_base
[ "$RC" -eq 0 ] || fail "att base: rc=$RC: $(cat "$OUT")"
runa att_e wd_att_cold att_cold
[ "$RC" -eq 10 ] || fail "att cold: rc=$RC, expected 10: $(cat "$OUT")"
runa att_e wd_att att_incr
[ "$RC" -eq 10 ] || fail "att incremental: rc=$RC, expected 10 (as cold): $(cat "$OUT")"
diff <(words "$W/att_cold.out") <(words "$W/att_incr.out") || fail "att: incremental and cold disagree"

# ── two iterations of one loop body are two goals ──────────────────────────
design lp 'pub mod lp(a:U8) -> (o:U8@[]) {
  for i in 0..<2 {
    assert(a < 10 or i == 0, "lp")
  }
  o = a
}'
for k in 1 2; do
  run lp wd_lp "lp$k"
  grep -E "^  assert .*\"'lp'\" \[u_loop_0__li1\]" "$OUT" | grep -q REFUTED || fail "lp run $k: the second iteration must be refuted: $(cat "$OUT")"
  grep -E "^  assert .*\"'lp'\" \[u_loop_0__li0\]" "$OUT" | grep -q PROVEN || fail "lp run $k: the first iteration must be proven: $(cat "$OUT")"
done

echo "PASS"
