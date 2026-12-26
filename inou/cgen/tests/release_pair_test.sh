#!/usr/bin/env bash
# This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#
# A port that can release is two ports inside (value and drive mask) and one port with a Z in the Verilog of a module
# nothing instantiates. The pair must survive every form a design is stored in, and a warm compile cache must notice
# when only the attribute changes. LHD_EXTERNAL_SIM=1 also simulates the printed modules with Icarus.
set -euo pipefail

LHD="${LHD:-$PWD/lhd/lhd}"
SRC="$PWD/inou/cgen/tests/release_pair.prp"
REF="$PWD/inou/cgen/tests/release_pair_ref.v"
cd "${TEST_TMPDIR:-$(mktemp -d)}"

fail() {
  echo "FAIL: $*" >&2
  exit 1
}
compile() {  # OUTPUT.v WORKDIR INPUT [extra]
  local out="$1" work="$2" in="$3"
  shift 3
  "$LHD" compile "$in" --emit verilog:"$out" --workdir "$work" "$@" >compile.log 2>&1 || { cat compile.log >&2; fail "compile $in"; }
}
has() { grep -qF -- "$1" "$2" || { cat "$2" >&2; fail "$2 lacks: $1"; }; }
lacks() { if grep -qF -- "$1" "$2"; then cat "$2" >&2; fail "$2 has: $1"; fi; }
module() { sed -n "/^module $1(/,/^endmodule/p" "$2" >"$1.v"; }

cp "$SRC" design.prp
compile base.v work design.prp --emit-dir pyrope:prp/ --emit-dir ln:ln/ --emit-dir lg:lg/

# --- the printed ports ---
module outs base.v
has ',output [7:0] q' outs.v
lacks 'output [7:0] q_oe' outs.v
[ "$(grep -c "1'bz" outs.v)" -eq 7 ] || { cat outs.v >&2; fail "one assign for each run of equal mask bits"; }
grep -Eq '^assign q = .*\? .* : \{8\{1.bz\}\};' outs.v || fail "q is not one assign"
grep -Eq '^assign p\[5:0\] = [^?]*;' outs.v || fail "the bits of p that never release have a condition"
grep -Eq '^assign p\[7:6\] = .*\? .* : \{2\{1.bz\}\};' outs.v || fail "p[7:6] does not release alone"
grep -Eq '^assign w\[31:0\] = .* : \{32\{1.bz\}\};' outs.v || fail "w[31:0] is not one run"
grep -Eq '^assign w\[99:32\] = .* : \{68\{1.bz\}\};' outs.v || fail "w[99:32] is not one run"
grep -Eq '^assign s = .* : \{5\{1.bz\}\};' outs.v || fail "s is not one assign"
grep -Eq '^assign m\[3:0\] = .* : \{4\{1.bz\}\};' outs.v || fail "m[3:0] is not one run"
grep -Eq '^assign m\[7:4\] = .* : \{4\{1.bz\}\};' outs.v || fail "m[7:4] is not one run"
module pads base.v
has 'input [3:0] a' pads.v
has ',inout [3:0] io' pads.v
for hidden in a_oe io_oe io_in io_in_oe; do
  grep -Eq "^ +,?(input|output|inout) .*\b$hidden\$" pads.v && fail "$hidden is still a port"
done
[ "$(grep -c "!== 1'bz" pads.v)" -eq 1 ] || fail "the mask of the input is not read from the pin"
module copies base.v
grep -Eq "= a \| 4'b0;" copies.v || { cat copies.v >&2; fail "a released bit of a passes through to y"; }
module driver base.v
has 'q_oe' driver.v
lacks "1'bz" driver.v

# --- every stored form gives the same Verilog ---
compile again.v again prp/design.prp
sed -i.bak 's/tt_0/t/g' again.v  # the exported file names the instance itself
compile ln.v from_ln ln:ln/
compile lg.v from_lg lg:lg/
compile warm.v work design.prp
for form in again ln lg warm; do
  cmp base.v "$form.v" || fail "the $form form lost or changed a pair"
done
has 'q:U8@[]:[drive=q_oe]' prp/design.prp
has 'io:U4@[]:[drive=io_oe, pad=io_in]' prp/design.prp
has 'p:(x:U4, y:U2)@[]:[drive=c]' prp/design.prp

# --- a warm cache notices the attribute ---
sed -i.bak 's/q:U8@\[\]:\[drive=q_oe\], q_oe/q:U8@[], q_oe/' design.prp
compile plain.v work design.prp
module outs plain.v
grep -Eq 'output .*\bq_oe$' outs.v || fail "the cached unit kept a pair its source dropped"
[ "$(grep -c "1'bz" outs.v)" -eq 6 ] || fail "dropping one pair changed another"
cp "$SRC" design.prp
compile back.v work design.prp
cmp base.v back.v || fail "the pair did not come back"

# --- LEC compares the masks; an output without one always drives ---
cat >never.prp <<'P'
pub mod dut(a:U4, en:Bool) -> (q:U4@[]) { q = a }
P
cat >some.prp <<'P'
pub mod dut(a:U4, en:Bool) -> (q:U4@[]:[drive=q_oe], q_oe:U4@[]) {
  q = a
  q_oe = if en { 0xf } else { 0 }
}
P
sed 's/else { 0 }/else { 8 }/' some.prp >other.prp
verdict() {
  "$LHD" lec --impl "pyrope:$1" --ref "pyrope:$2" --workdir "lec_${1%.prp}_${2%.prp}" --set formal.simfail=false --result-json lec.json -q >lec.log 2>&1 || true
  sed -n 's/.*"verdict": *"\([^"]*\)".*/\1/p' lec.json | head -1
}
[ "$(verdict never.prp some.prp)" = refuted-cex ] || fail "a side that never releases is not refuted"
[ "$(verdict other.prp some.prp)" = refuted-cex ] || fail "a different mask is not refuted"
case "$(verdict some.prp some.prp)" in
  proven* | tested*) ;;
  *) fail "a pair differs from itself" ;;
esac

sed -n '/^module copies(/,/^endmodule/p' base.v >printed.v
"$LHD" lec --impl verilog:printed.v --ref pyrope:design.prp --top copies --workdir lec_printed --set formal.effort=proof --set formal.simfail=false --result-json lec.json -q >lec.log 2>&1 || true
grep -q '"verdict": *"proven-full"' lec.json || { cat lec.log >&2; fail "the printed copy of a tested input is not equal to its source"; }

if [ -n "${LHD_EXTERNAL_SIM:-}" ]; then
  for tool in iverilog vvp; do
    command -v "$tool" >/dev/null 2>&1 || fail "LHD_EXTERNAL_SIM is set but $tool is not on PATH"
  done
  iverilog -g2012 -s tb -o sim.vvp base.v "$REF"
  vvp -n sim.vvp | tee sim.log
  has 'release pairs match' sim.log
else
  echo "note: external-simulator leg skipped (set LHD_EXTERNAL_SIM=1)"
fi
echo "PASS: release pairs"
