#!/bin/bash
# This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#
# `lhd formal verify` reports the footprint of each closed unit, read from its
# graph: the inputs it reads, the registers it writes and what writes each one,
# the registers it never writes, and its outputs (formal_report.json
# "footprints", one summary line per unit).

set -u
LHD="${LHD:-lhd/lhd}"
case "$LHD" in /*) ;; *) LHD="$PWD/$LHD" ;; esac
W="${TEST_TMPDIR:-/tmp/lhd_formal_unit_footprint_$$}"
rm -rf "$W"
mkdir -p "$W"

fail() {
  echo "FAIL: $*" >&2
  exit 1
}

cat >"$W/top.prp" <<'PRP'
mod box(go:Bool, x:U8, unused:U8) -> (o:U8@[], c:U8@[])
  ensures(c < 10, "small")
{
  reg n:U8 = 0
  reg d:U8 = 0
  c = n
  o = d
  if go { d = x }
  if n == 9 { n = 0 } else { wrap n = n + 1 }
}
pub mod top(go:Bool, x:U8, u:U8) -> (o:U8@[], c:U8@[])
  ensures(c < 10, "c")
{
  const b = box(go=go, x=x, unused=u)
  o = b.o
  c = b.c
}
PRP
OUT="$W/top.out"
(cd "$W" && "$LHD" formal verify top.prp --top top --set formal.bound=4 --set lhd.jobs=1 --workdir "$W/wd") >"$OUT" 2>&1
rc=$?
[ "$rc" -eq 0 ] || fail "rc=$rc: $(cat "$OUT")"
J="$W/wd/formal_report.json"
grep -q '"footprints": \[' "$J" || fail "no footprints in the report: $(cat "$J")"
line=$(grep '"unit": "top.box"' "$J") || fail "no footprint of box: $(cat "$J")"
echo "$line" | grep -q '"unread": \["unused"\]' || fail "box does not read 'unused': $line"
echo "$line" | grep -qE '"reads": \[[^]]*"go"[^]]*\]' || fail "box reads go: $line"
echo "$line" | grep -qE '"register": "[^"]*:d", "when": "input go"' || fail "d is written when go is: $line"
echo "$line" | grep -qE '"register": "[^"]*:n", "when": "every cycle"' || fail "n is written every cycle: $line"
echo "$line" | grep -q '"holds": \[\]' || fail "box writes every register it has: $line"
echo "$line" | grep -q '"outputs": \["o", "c"\]' || fail "box's outputs: $line"
grep -qE '^  footprint +top.box: reads 4 of 5 input\(s\), writes 2 register\(s\) \(1 under a condition\)' "$OUT" || fail "no footprint line: $(cat "$OUT")"
# the top itself has no wall: no footprint of it
grep -q '"unit": "top.top"' "$J" && fail "the top has a footprint: $(cat "$J")"
echo "PASS"
