#!/usr/bin/env bash
# The worked examples of the Pyrope library: units of LiveHD's own contract tests, exported by
# `lhd formal verify --emit-dir lean:`, whose goals the proof files in examples/ close by citing the
# library, checked by `--set formal.proofs=`.
#
#   pyrope_examples_test.sh [OUT]
#
# For each example: every goal its proof file closes must be listed as "proven in Lean" with no
# compiled code, and the file's theorems about whole runs (the meaning of the rules, one token at a
# time, progress) must pass the axiom gate (`#audit_axioms`, only propext, Classical.choice and
# Quot.sound). The controls must be refused: a proof file with a wrong invariant (Lean does not
# accept it), and one with `sorry` (accepted by Lean, never counted as a proof).
#
# Environment:
#   LHD   an lhd with `formal verify` (default <repo>/bazel-bin/lhd/lhd)
#   OUT   results folder (default <repo>/generated/pyrope_examples), also the first argument
# The proofs compile against formal/lean/.olean-dev (`.build-proj.sh`, which builds the library and the
# root module the exported models import); its freshness is checked first (check_fresh.sh).
set -uo pipefail
HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT="$(cd "$HERE/../../../../.." && pwd)"
L="$ROOT/formal/lean"
OUT="${1:-${OUT:-$ROOT/generated/pyrope_examples}}"
LHD="${LHD:-$ROOT/bazel-bin/lhd/lhd}"
EX="$HERE/examples"

fail() { echo "FAIL: $*"; exit 1; }
[[ -x "$LHD" ]] || fail "no lhd at $LHD (set LHD)"
[[ -f "$L/.olean-dev/Pyrope/Audit.olean" ]] || fail "formal/lean/.olean-dev has no Pyrope library: run .build-proj.sh"
bash "$ROOT/pass/lean/tools/tests/check_fresh.sh" "$ROOT" > /dev/null 2>&1 || fail "formal/lean/.olean-dev is not a build of these sources (check_fresh.sh)"
# `formal.proofs` runs `lean` and `leanchecker` outside formal/lean: give them its toolchain.
TOOLCHAIN="$(cat "$L/lean-toolchain")"
export ELAN_TOOLCHAIN="$TOOLCHAIN"
export LEAN_PATH="$L/.olean-dev"
mkdir -p "$OUT"
rm -rf "${OUT:?}"/*

# An example whose unit is not the file's only top, or that needs settings: its top and the run's
# extra settings (`formal.refines` checks a product of two versions of a unit; a model with a memory
# is Mathlib-free without its certificate part).
declare -A TOP=([lags]=lag2)
declare -A ARGS=([lags]="--set formal.refines=lag1 --set formal.refines_within=1" [fifo16]="--set formal.lean.emit_cert=false")

# verify <example> <proofs> <log>: the export and the proof check; the exit code of lhd
verify() {
  local u=$1 proofs=$2 log=$3
  mkdir -p "$OUT/$u"
  cp "$EX/$u.prp" "$OUT/$u/"
  # shellcheck disable=SC2086 # ARGS holds several words
  (cd "$OUT/$u" && "$LHD" formal verify "$u.prp" --top "${TOP[$u]:-$u}" ${ARGS[$u]:-} --set formal.bound=4 \
    --workdir "w_$(basename "$log" .log)" --emit-dir "lean:lean_$(basename "$log" .log)" --set "formal.proofs=$proofs") > "$log" 2>&1
}

# check <example> <goal>...: every goal proven in Lean, without compiled code
check() {
  local u=$1; shift
  local log="$OUT/$u/$u.log"
  verify "$u" "$EX/${u}_Proofs.lean" "$log" || fail "$u: lhd exited non-zero: $(grep -m1 -iE 'error|lean' "$log" | cut -c1-300)"
  for g in "$@"; do
    grep -qxF "  proven in Lean: $g" "$log" || fail "$u: goal $g is not proven in Lean: $(grep 'proven in Lean' "$log" | tr '\n' ' ')"
  done
  if grep -q "with compiled code" "$log"; then fail "$u: a goal rests on compiled code"; fi
  echo "ok $u: $# goals proven in Lean"
}

# gate <unit> <theorem>...: the theorems of the compiled proof file pass the axiom gate
gate() {
  local u=$1; shift
  local d="$OUT/$u/w_$u/lean_check"
  [[ -f "$d/LhdProofs.olean" ]] || fail "$u: no compiled proof file in $d"
  { echo "import LhdProofs"; echo "import LeanSemanticPrimitives.Projection.AxiomGate"
    for t in "$@"; do echo "#audit_axioms $t"; done; } > "$d/LhdGate.lean"
  (cd "$d" && LEAN_PATH=".:$LEAN_PATH" lean LhdGate.lean) > "$OUT/$u/gate.log" 2>&1 \
    || fail "$u: the axiom gate refuses: $(head -c 400 "$OUT/$u/gate.log")"
  echo "ok $u: $# theorems pass the axiom gate"
}

check slot '«slot».«token».«tx».«order»' '«slot».«token».«tx».«one»' '«slot».«ensures».«last»'
check ff '«ff».«token».«items».«order»' '«ff».«token».«items».«capacity»' '«ff».«ensures».«order»' \
  '«ff».«ensures».«avail»'
gate ff FfProof.in_order FfProof.head_leaves
check stg '«stg».«token».«t».«stage».«s1»' '«stg».«token».«t».«overwritten».«s1»' '«stg».«token».«t».«stage».«s2»' \
  '«stg».«token».«t».«overwritten».«s2»' '«stg».«ensures».«payload»' '«stg».«assert».«carry»'
gate stg StgProof.one_at_a_time
check unit '«unit».«token».«op».«tag».«resp»' '«unit».«ensures».«echo»'
gate unit UnitProof.per_tag
check core '«core».«token».«i».«stage».«ex»' '«core».«token».«i».«overwritten».«ex»'
gate core CoreProof.retired_steps CoreProof.start
check two '«two».«token».«t».«order»' '«two».«token».«t».«capacity»'
check stg3 '«stg3».«token».«t».«stage».«s1»' '«stg3».«token».«t».«overwritten».«s1»' '«stg3».«token».«t».«stage».«s2»' \
  '«stg3».«token».«t».«overwritten».«s2»' '«stg3».«token».«t».«stage».«s3»' '«stg3».«token».«t».«overwritten».«s3»' \
  '«stg3».«ensures».«payload»'
gate stg3 Stg3Proof.chain
check fifo16 '«fifo16».«token».«items».«order»' '«fifo16».«token».«items».«capacity»' '«fifo16».«ensures».«data»'
gate fifo16 Fifo16Proof.queue
check fq '«fq».«token».«items».«order»' '«fq».«token».«items».«capacity»' '«fq».«ensures».«order»'
gate fq FqProof.flushed
check flt '«flt».«token».«t».«order».«k»' '«flt».«token».«t».«capacity».«k»' '«flt».«token».«t».«order».«o»' \
  '«flt».«token».«t».«capacity».«o»'
gate flt FltProof.filtered
check bur '«bur».«token».«t».«order»' '«bur».«token».«t».«one»' '«bur».«ensures».«payload»'
gate bur BurProof.burst
check lags '«refines_lag2».«refines».«t»' '«refines_lag2».«refines».«t».«lag»' '«refines_lag2».«refines».«t».«within»'
gate lags LagProof.refines LagProof.within

# The controls. A wrong invariant (the ghost entry of `slot` not tied to the slot): Lean refuses the
# file, lhd fails and counts no goal.
sed -e 's/  s.st_flop_16 = s.st_full ∧ (s.st_full = 1#1 → s.st_flop_20 = s.st_q)/  s.st_flop_16 = s.st_full/' \
  "$EX/slot_Proofs.lean" > "$OUT/slot_wrong.lean"
cmp -s "$EX/slot_Proofs.lean" "$OUT/slot_wrong.lean" && fail "control: the edit changes nothing"
if verify slot "$OUT/slot_wrong.lean" "$OUT/slot/wrong.log"; then fail "control: a wrong invariant is accepted"; fi
grep -q "lean does not accept" "$OUT/slot/wrong.log" || fail "control: refused for another reason: $(head -c 300 "$OUT/slot/wrong.log")"
if grep -q "proven in Lean" "$OUT/slot/wrong.log"; then fail "control: a goal is counted from a refused file"; fi
echo "ok control: a wrong invariant is refused"
# A `sorry` compiles, but no goal it proves is counted.
sed -e '0,/^theorem «slot».«ensures».«last»/{s/^theorem «slot».«ensures».«last» : Goals.«slot».«ensures».«last» :=/theorem «slot».«ensures».«last» : Goals.«slot».«ensures».«last» := sorry\nopen SlotProof in\ntheorem unused_last : Goals.«slot».«ensures».«last» :=/}' \
  "$EX/slot_Proofs.lean" > "$OUT/slot_sorry.lean"
grep -q ':= sorry' "$OUT/slot_sorry.lean" || fail "control: the sorry edit changes nothing"
verify slot "$OUT/slot_sorry.lean" "$OUT/slot/sorry.log" || fail "control: lhd fails on a file with sorry: $(head -c 300 "$OUT/slot/sorry.log")"
if grep -qF "proven in Lean: «slot».«ensures».«last»" "$OUT/slot/sorry.log"; then fail "control: a sorry is counted as a proof"; fi
grep -qF "proven in Lean: «slot».«token».«tx».«one»" "$OUT/slot/sorry.log" || fail "control: the other goals are no longer proven"
echo "ok control: a sorry is not counted"

echo "PASS pyrope_examples_test"
