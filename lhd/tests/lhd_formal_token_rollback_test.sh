#!/bin/bash
# This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#
# State written early and rolled back (inou/prp/prp2lnast_goals.cpp), beyond
# `stage` hops and one cell: each case proves, and a copy is REFUTED on the goal
# that names the mistake:
#   * the commit point reached by an `order` hop;
#   * two arrays written early by each token, `early=(s[i], f[i])`, each with
#     its committed map, `commit=(m, m)`.

set -u

LHD=lhd/lhd
W="${TEST_TMPDIR:-/tmp/lhd_formal_token_rollback_$$}"
mkdir -p "$W"
ROOT="$PWD"

fail() {
  echo "FAIL: $*" >&2
  exit 1
}

# verify <top> <rc> <files...>
verify() {
  local top="$1" want="$2"
  shift 2
  OUT="$W/$top.out"
  (cd "$W" && "$ROOT/$LHD" formal verify "$@" --top "$top" --set formal.bound=6 --workdir "w_$top") >"$OUT" 2>&1
  local rc=$?
  [ "$rc" -eq "$want" ] || fail "$top: rc=$rc, expected $want: $(cat "$OUT")"
}
# row <goal> <verdict>: every row of the goal has the verdict
row() {
  grep -F "\"'$1'\"" "$OUT" | grep -E '^  (assert|assume)' >"$W/rows" || fail "no goal '$1': $(cat "$OUT")"
  if grep -qv -- "$2" "$W/rows"; then fail "goal '$1' is not $2: $(cat "$W/rows")"; fi
}
# bad <good> <new name> <sed edit>
bad() {
  perl -pe "s/\b$1\b/$2/g" "$W/$1.prp" >"$W/$2.same" # not sed: the one of macOS has no \b
  sed -e "$3" "$W/$2.same" >"$W/$2.prp"
  cmp -s "$W/$2.same" "$W/$2.prp" && fail "$2: the edit changes nothing"
  return 0
}

# The renamed register file of lhd_formal_token_early_test.sh, its commit point
# reached by an `order` hop.
cat >"$W/renq.prp" <<'EOF'
pub mod renq(go:Bool, rd:U1, val:U4, mis:Bool) -> (stall:Bool@[], cv:Bool@[], cval:U4@[], src:U4@[]) {
  reg prf:[4]U4 = 0
  reg rat:[2]U2 = [0, 1]
  reg crat:[2]U2 = [0, 1]
  reg free:U4 = 12
  reg v1:Bool = false
  reg rd1:U1 = 0
  reg pd1:U2 = 0
  reg val1:U4 = 0
  reg mis1:Bool = false
  reg v2:Bool = false
  reg rd2:U1 = 0
  reg pd2:U2 = 0
  reg mis2:Bool = false
  reg v3:Bool = false
  reg rd3:U1 = 0
  reg pd3:U2 = 0
  reg mis3:Bool = false
  const flush = v3 and mis3
  token i(
    dec  = (valid=go, retry=stall),
    ex   = (valid=v1, early=prf[pd1]),
    br   = (valid=v2),
    cmt  = (valid=v3, commit=crat, pair=order),
    pair = stage,
    kill = flush and self.after(cmt),
  )
  stall = free == 0
  cv = v3
  cval = prf[pd3]
  src = prf[rat[rd]]
  const pd:U2 = if free#[0] == 1 { 0 } elif free#[1] == 1 { 1 } elif free#[2] == 1 { 2 } else { 3 }
  const alloc = go and !stall and !flush
  if v1 and !flush { prf[pd1] = val1 }
  mut nfree:U4 = free
  mut ncrat:[2]U2 = crat
  if v3 {
    nfree#[crat[rd3]] = 1
    ncrat[rd3] = pd3
  }
  if alloc { nfree#[pd] = 0 }
  crat = ncrat
  if flush {
    rat = ncrat
    mut used:U4 = 0
    used#[ncrat[0]] = 1
    used#[ncrat[1]] = 1
    free = (~used)#[0..<4]
  } else {
    if alloc { rat[rd] = pd }
    free = nfree
  }
  v3 = v2 and !flush
  rd3 = rd2
  pd3 = pd2
  mis3 = mis2
  v2 = v1 and !flush
  rd2 = rd1
  pd2 = pd1
  mis2 = mis1
  v1 = alloc
  rd1 = rd
  pd1 = pd
  val1 = val
  mis1 = mis
}
EOF
verify renq 0 renq.prp
for g in token.i.status token.i.owner token.i.commit token.i.rollback token.i.order.cmt; do row $g PROVEN; done
bad renq leakq 's/^    rat = ncrat$/    crat = rat/'
verify leakq 10 leakq.prp
row token.i.rollback REFUTED-cex

# Each instruction also writes a flag of its result into a second array.
cat >"$W/renf.prp" <<'EOF'
pub mod renf(go:Bool, rd:U1, val:U4, mis:Bool) -> (stall:Bool@[], cv:Bool@[], cval:U4@[], src:U4@[]) {
  reg prf:[4]U4 = 0
  reg pf:[4]Bool = false
  reg rat:[2]U2 = [0, 1]
  reg crat:[2]U2 = [0, 1]
  reg free:U4 = 12
  reg v1:Bool = false
  reg rd1:U1 = 0
  reg pd1:U2 = 0
  reg val1:U4 = 0
  reg mis1:Bool = false
  reg v2:Bool = false
  reg rd2:U1 = 0
  reg pd2:U2 = 0
  reg mis2:Bool = false
  reg v3:Bool = false
  reg rd3:U1 = 0
  reg pd3:U2 = 0
  reg mis3:Bool = false
  const flush = v3 and mis3
  token i(
    dec  = (valid=go, retry=stall),
    ex   = (valid=v1, early=(prf[pd1], pf[pd1])),
    br   = (valid=v2),
    cmt  = (valid=v3, commit=(crat, crat)),
    pair = stage,
    kill = flush and self.after(cmt),
  )
  stall = free == 0
  cv = v3
  cval = prf[pd3]
  src = prf[rat[rd]]
  const pd:U2 = if free#[0] == 1 { 0 } elif free#[1] == 1 { 1 } elif free#[2] == 1 { 2 } else { 3 }
  const alloc = go and !stall and !flush
  if v1 and !flush {
    prf[pd1] = val1
    pf[pd1] = val1 == 0
  }
  mut nfree:U4 = free
  mut ncrat:[2]U2 = crat
  if v3 {
    nfree#[crat[rd3]] = 1
    ncrat[rd3] = pd3
  }
  if alloc { nfree#[pd] = 0 }
  crat = ncrat
  if flush {
    rat = ncrat
    mut used:U4 = 0
    used#[ncrat[0]] = 1
    used#[ncrat[1]] = 1
    free = (~used)#[0..<4]
  } else {
    if alloc { rat[rd] = pd }
    free = nfree
  }
  v3 = v2 and !flush
  rd3 = rd2
  pd3 = pd2
  mis3 = mis2
  v2 = v1 and !flush
  rd2 = rd1
  pd2 = pd1
  mis2 = mis1
  v1 = alloc
  rd1 = rd
  pd1 = pd
  val1 = val
  mis1 = mis
}
EOF
verify renf 0 renf.prp
for g in token.i.status token.i.owner token.i.commit token.i.rollback; do row $g PROVEN; done
# the flag goes to the next cell, which another instruction may own
bad renf flagged 's/^    pf\[pd1\] = val1 == 0$/    pf[(pd1 + 1)#[0..<2]] = val1 == 0/'
verify flagged 10 flagged.prp
row token.i.owner REFUTED-cex

echo "PASS"
