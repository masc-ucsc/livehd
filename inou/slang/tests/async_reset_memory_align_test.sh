#!/bin/bash
# This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#
# The reader's lowering of an asynchronous memory reset is the Pyrope a person
# writes for the same memory. Each form in tests/async_reset_memory_align/ is a
# Verilog source <form>.v and the hand-written Pyrope <form>.prp it should be:
#   amr_plain    active-low reset on an input, a for loop, one value per entry
#   amr_high     active-high reset on an input, one value for every entry
#   amr_bitsel   active-low reset from one bit of a wider input
#   amr_derived  active-low reset derived from two inputs (scan ? 1 : rst_a)
#   amr_list     active-high reset written as a list of element assignments
#   amr_nested   active-low reset of a 2-D memory written as nested loops
#
# Per form it checks:
#  1. Pyrope text: the memory declaration the reader emits equals the
#     hand-written one after normalization (async_reset_memory_align.py decl):
#     the reader's internal `__` attributes are dropped; a reset pin that is an
#     internal wire (bit select, derived reset) is masked, since its name is
#     free and what it computes is compared in 2; and a 2-D memory is compared
#     in the flat row-major spelling the reader uses (`[2][4]U8` with nested
#     tuples is `[8]U8` with a flat tuple). The log line says which rule was
#     needed per form.
#  2. Certificate: both lower to the same verified-compiler certificate,
#     compared slot-free (async_reset_memory_align.py cert): every memory
#     record (aw, dw, depth, clock, power-on contents, the asyncImg and nextImg
#     expressions), every flop and every output.
#  3. LEC: `lhd lec` gives the same verdict on (the Verilog source against the
#     reader's emitted Verilog) and (the hand-written Pyrope against the
#     Verilog it compiles to), and that verdict is the expected one below.
#     (amr_bitsel and amr_derived once refuted on BOTH pairs alike: the reset
#     prologue took rst_v/rst_a as active high by name, and the memory's
#     read-back storage flop started free; see pass/lec/lec.md.)

set -u

LHD=${LHD:-lhd/lhd}
DIR=${ALIGN_DIR:-inou/slang/tests/async_reset_memory_align}
ALIGN=${ALIGN:-inou/slang/tests/async_reset_memory_align.py}
W="${TEST_TMPDIR:-$(mktemp -d)}"
mkdir -p "$W"

# Expected verdict of both LEC runs, per form.
declare -A EXPECT=(
  [amr_plain]=tested-sampled
  [amr_high]=tested-sampled
  [amr_bitsel]=tested-sampled
  [amr_derived]=tested-sampled
  [amr_list]=tested-sampled
  [amr_nested]=tested-sampled
)
FORMS=(amr_plain amr_high amr_bitsel amr_derived amr_list amr_nested)

fails=0
fail() {
  echo "FAIL: $*" >&2
  fails=$((fails + 1))
}

lec_verdict() {
  grep -o '"verdict":"[a-z-]*"' "$1" | tail -1 | sed -E 's/.*:"(.*)"/\1/'
}

for form in "${FORMS[@]}"; do
  F="$W/$form"
  mkdir -p "$F"
  src="$DIR/$form.v"
  hand="$DIR/$form.prp"

  # The reader's lowering of the Verilog source: Pyrope, Verilog, certificate.
  if ! "$LHD" compile "$src" --reader slang --top "$form" \
    --emit-dir pyrope:"$F/prp" --emit verilog:"$F/out.v" --emit diagnostics:"$F/diag.jsonl" \
    --emit-dir lean:"$F/lean_v" --set formal.lean.mode=verified_compiler \
    --workdir "$F/w_v" -q >"$F/compile_v.log" 2>&1; then
    cat "$F/compile_v.log" >&2
    fail "$form: the Verilog source did not compile"
    continue
  fi
  if grep -q 'async-reset-as-sync' "$F/diag.jsonl" "$F/compile_v.log" 2>/dev/null; then
    fail "$form: the asynchronous memory reset was demoted to a synchronous one"
  fi
  # The hand-written Pyrope: Verilog and certificate.
  if ! "$LHD" compile "$hand" --top "$form" --emit verilog:"$F/hand.v" \
    --emit-dir lean:"$F/lean_p" --set formal.lean.mode=verified_compiler \
    --workdir "$F/w_p" -q >"$F/compile_p.log" 2>&1; then
    cat "$F/compile_p.log" >&2
    fail "$form: the hand-written Pyrope did not compile"
    continue
  fi

  # 1. The memory declaration, textually after normalization.
  mem=$(grep -m1 -oE '^ *reg [A-Za-z_0-9]+:\[' "$hand" | sed -E 's/^ *reg ([A-Za-z_0-9]+):.*/\1/')
  python3 -I "$ALIGN" decl "$F/prp/$form.prp" "$mem" >"$F/decl_v.txt" || fail "$form: the reader's Pyrope declares no register memory '$mem'"
  python3 -I "$ALIGN" decl "$hand" "$mem" >"$F/decl_p.txt" || fail "$form: the hand-written Pyrope declares no register memory '$mem'"
  got=$(head -1 "$F/decl_v.txt")
  want=$(head -1 "$F/decl_p.txt")
  if [ "$got" != "$want" ]; then
    fail "$form: the reader declares the memory as
    $got
  the hand-written Pyrope declares it as
    $want"
  fi
  rules="__ attributes dropped"
  grep -q 'reset_pin=<wire>' "$F/decl_v.txt" && rules="$rules, reset wire name masked"
  cat "$F/decl_v.txt" "$F/decl_p.txt" | grep -qx flattened && rules="$rules, 2-D flattened"

  # 2. The certificates, slot-free.
  python3 -I "$ALIGN" cert "$F/lean_v" "$form" >"$F/cert_v.txt" 2>"$F/cert_v.err" || fail "$form: cannot read the reader's certificate"
  python3 -I "$ALIGN" cert "$F/lean_p" "$form" >"$F/cert_p.txt" 2>"$F/cert_p.err" || fail "$form: cannot read the hand-written Pyrope's certificate"
  grep -qE 'asyncImg=(#[0-9]+=)?Op_' "$F/cert_v.txt" || fail "$form: the reader's certificate has no asynchronous reset image"
  if ! diff -u "$F/cert_p.txt" "$F/cert_v.txt" >"$F/cert.diff"; then
    cat "$F/cert.diff" >&2
    fail "$form: the reader's certificate differs from the hand-written Pyrope's"
  fi

  # 3. LEC: the same verdict on both pairs.
  "$LHD" lec --impl verilog:"$F/out.v" --ref verilog:"$src" --top "$form" --workdir "$F/lec_v" >"$F/lec_v.log" 2>&1
  "$LHD" lec --impl verilog:"$F/hand.v" --ref pyrope:"$hand" --top "$form" --workdir "$F/lec_p" >"$F/lec_p.log" 2>&1
  v_verdict=$(lec_verdict "$F/lec_v.log")
  p_verdict=$(lec_verdict "$F/lec_p.log")
  if [ "$v_verdict" != "$p_verdict" ]; then
    grep -hE "^lec: '|^  counterexample" "$F/lec_v.log" "$F/lec_p.log" >&2
    fail "$form: LEC says '$v_verdict' for the Verilog source against the reader's output, but '$p_verdict' for the hand-written Pyrope against its Verilog"
  elif [ "$v_verdict" != "${EXPECT[$form]}" ]; then
    grep -hE "^lec: '|^  counterexample" "$F/lec_v.log" "$F/lec_p.log" >&2
    fail "$form: LEC says '$v_verdict' on both pairs, expected '${EXPECT[$form]}'"
  fi
  echo "$form: declaration ($rules): $got"
  echo "$form: certificate $(grep -c '^memory' "$F/cert_v.txt") memory and $(grep -c '^output' "$F/cert_v.txt") output lines; lec source/output $v_verdict, Pyrope/Verilog $p_verdict"
done

if [ "$fails" -ne 0 ]; then
  echo "FAIL: async_reset_memory_align ($fails check(s))" >&2
  exit 1
fi
echo "PASS: async_reset_memory_align"
