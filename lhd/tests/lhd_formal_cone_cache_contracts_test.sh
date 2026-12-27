#!/bin/bash
# This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#
# The cone cache of `lhd formal verify --workdir` with closed units: a stored
# proof is reused only for a goal that reads the same values under the same
# contracts. A closed unit's outputs are free values that its contract bounds;
# the key of a goal that reads one says which unit, which specialization, and
# which instance of it (by the assumes that read the value).
#   * clash: two closed units with the same output name, one bounded, one not:
#     the second run with the same workdir refutes the unbounded goal again;
#   * rewire: a goal moved from the bounded unit's output to the other one is
#     refuted on the incremental run, as on a cold one;
#   * generic: the same, between two specializations of one generic unit;
#   * instance: the same, between two instances of one unit whose contract ties
#     the output to its input (`o == i`);
#   * a formal block that reads the rewired output is refuted the same way;
#   * control: an unchanged design, and an edit of a closed unit's body, still
#     reuse every goal of the caller.

set -u
LHD="${LHD:-lhd/lhd}"
case "$LHD" in /*) ;; *) LHD="$PWD/$LHD" ;; esac
W="${TEST_TMPDIR:-/tmp/lhd_formal_cone_cache_contracts_$$}"
rm -rf "$W"
mkdir -p "$W"

fail() {
  echo "FAIL: $*" >&2
  exit 1
}

# verify <dir> <file> <top> <workdir> <rc> <name>
verify() {
  OUT="$W/$6.out"
  (cd "$W/$1" && "$LHD" formal verify "$2" --top "$3" --set formal.bound=4 --set lhd.jobs=1 --workdir "$W/$4") >"$OUT" 2>&1
  local rc=$?
  [ "$rc" -eq "$5" ] || fail "$6: rc=$rc, expected $5: $(cat "$OUT")"
}
row() {  # <goal> <verdict> [reused]
  local line
  line=$(grep -E "^  assert .*\"'$1'\"" "$OUT") || fail "no goal $1: $(cat "$OUT")"
  echo "$line" | grep -q -- "$2" || fail "goal $1 is not $2: $line"
  if [ "${3:-}" = reused ]; then
    echo "$line" | grep -q 'reused from cone cache' || fail "goal $1 is not reused: $line"
  elif [ "${3:-}" = fresh ]; then
    echo "$line" | grep -q 'reused from cone cache' && fail "goal $1 is reused: $line"
  fi
  return 0
}
units() {  # <file> <top body lines...>: two closed units with output o, xs bounded and ys not
  local f="$1"
  shift
  {
    printf 'mod xs(i:U8) -> (o:U8@[])\n  ensures(o < 10, "small")\n{\n  o = i & 7\n}\n'
    printf 'mod ys(i:U8) -> (o:U8@[])\n  ensures(true, "closed")\n{\n  o = i\n}\n'
    printf '%s\n' "$@"
  } >"$f"
}

# ── clash: the same design twice on one workdir ─────────────────────────────
mkdir -p "$W/clash"
units "$W/clash/clash.prp" 'pub mod clash(i:U8) -> (ra:U8@[], rb:U8@[])' '  ensures(ra < 10, "ra")' '  ensures(rb < 10, "rb")' '{' \
  '  const x = xs(i=i)' '  const y = ys(i=i)' '  ra = x.o' '  rb = y.o' '}'
verify clash clash.prp clash wd_clash 10 clash1
row ensures.rb REFUTED-cex
verify clash clash.prp clash wd_clash 10 clash2
row ensures.rb REFUTED-cex
row ensures.ra PROVEN reused

# ── rewire: r reads the other unit's output after the edit ──────────────────
mkdir -p "$W/rw_b" "$W/rw_e"
units "$W/rw_b/rewire.prp" 'pub mod rewire(i:U8) -> (r:U8@[], s:U8@[])' '  ensures(r < 10, "r")' '{' '  const x = xs(i=i)' '  const y = ys(i=i)' \
  '  r = x.o' '  s = y.o' '}'
sed -e 's/  r = x.o/  r = y.o/; s/  s = y.o/  s = x.o/' "$W/rw_b/rewire.prp" >"$W/rw_e/rewire.prp"
verify rw_b rewire.prp rewire wd_rw 0 rewire_base
row ensures.r PROVEN-full
verify rw_e rewire.prp rewire wd_rw 10 rewire_incr
row ensures.r REFUTED-cex
verify rw_e rewire.prp rewire wd_rw_cold 10 rewire_cold
row ensures.r REFUTED-cex

# ── generic: two specializations of one unit ────────────────────────────────
mkdir -p "$W/gen_b" "$W/gen_e"
cat >"$W/gen_b/gen.prp" <<'EOF'
mod lim<N>(i:U8) -> (o:U8@[])
  ensures(o < N, "small")
{
  o = 3
}
pub mod gen(i:U8) -> (r:U8@[], s:U8@[])
  ensures(r < 5, "r")
{
  const a = lim<N=4>(i=i)
  const b = lim<N=200>(i=i)
  r = a.o
  s = b.o
}
EOF
sed -e 's/  r = a.o/  r = b.o/; s/  s = b.o/  s = a.o/' "$W/gen_b/gen.prp" >"$W/gen_e/gen.prp"
verify gen_b gen.prp gen wd_gen 0 gen_base
row ensures.r PROVEN-full
verify gen_e gen.prp gen wd_gen 10 gen_incr
row ensures.r REFUTED-cex

# ── instance: two instances of one unit, each tied to its own input ─────────
mkdir -p "$W/inst_b" "$W/inst_e"
cat >"$W/inst_b/inst.prp" <<'EOF'
mod cp(i:U8) -> (o:U8@[])
  ensures(o == i, "same")
{
  o = i
}
pub mod inst(a:U8, b:U8) -> (r:U8@[], s:U8@[])
  ensures(r == a, "r")
{
  const x1 = cp(i=a)
  const x2 = cp(i=b)
  r = x1.o
  s = x2.o
}
EOF
sed -e 's/  r = x1.o/  r = x2.o/; s/  s = x2.o/  s = x1.o/' "$W/inst_b/inst.prp" >"$W/inst_e/inst.prp"
verify inst_b inst.prp inst wd_inst 0 inst_base
row ensures.r PROVEN-full
verify inst_e inst.prp inst wd_inst 10 inst_incr
row ensures.r REFUTED-cex

# ── a formal block over the rewired output ──────────────────────────────────
mkdir -p "$W/fb_b" "$W/fb_e"
units "$W/fb_b/fb.prp" 'pub mod fb(i:U8) -> (r:U8@[], s:U8@[]) {' '  const x = xs(i=i)' '  const y = ys(i=i)' '  r = x.o' '  s = y.o' '}'
sed -e 's/  r = x.o/  r = y.o/; s/  s = y.o/  s = x.o/' "$W/fb_b/fb.prp" >"$W/fb_e/fb.prp"
for d in fb_b fb_e; do
  printf 'const d = import("fb.fb")\nformal fb.chk {\n  mut q = d\n  assert(q.r < 10, "r small")\n}\n' >"$W/$d/fb.verify.prp"
done
fb() {  # <dir> <workdir> <rc> <name>
  OUT="$W/$4.out"
  (cd "$W/$1" && "$LHD" formal verify fb.prp fb.verify.prp --top fb --set formal.bound=4 --set lhd.jobs=1 --workdir "$W/$2") >"$OUT" 2>&1
  local rc=$?
  [ "$rc" -eq "$3" ] || fail "$4: rc=$rc, expected $3: $(cat "$OUT")"
}
fb fb_b wd_fb 0 block_base
row 'r small' PROVEN-full
fb fb_e wd_fb 10 block_incr
row 'r small' REFUTED-cex

# ── control: no change, and a closed unit's body, keep the caller's proofs ──
verify rw_b rewire.prp rewire wd_ctl 0 control_cold
row ensures.r PROVEN-full fresh
verify rw_b rewire.prp rewire wd_ctl 0 control_same
row ensures.r PROVEN-full reused
row ensures.small PROVEN-full reused
mkdir -p "$W/rw_body"
sed -e 's/  o = i & 7/  o = i \& 3/' "$W/rw_b/rewire.prp" >"$W/rw_body/rewire.prp"
grep -q 'o = i & 3' "$W/rw_body/rewire.prp" || fail "the body edit did not apply"
verify rw_body rewire.prp rewire wd_ctl 0 control_body
row ensures.r PROVEN-full reused

echo "PASS"
