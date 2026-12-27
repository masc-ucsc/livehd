#!/usr/bin/env bash
# run_tier.sh quick|full|long: the Lean tools' tests, by tier, in one run.
#
#   quick  every commit (about 30 min): .build-proj.sh (every module, those of LIFT under pass/ISA
#          included, DirectTests' guards, the DCERT4
#          codec's and admission's guards (CertIOChecks), the axiom gate, the format theorems' gate
#          lines, the @[csimp] theorems' gate lines; a module whose build says `declaration uses
#          sorry` fails), a check that .olean-dev is a build of these sources (check_fresh.sh), the
#          axiom gate's own controls and the build's sorry check's (axiom_gate_controls.sh), every
#          @[csimp] theorem gated (csimp_gate_check.sh: Lean reads each @[csimp] theorem of the
#          built library and fails when one has no #audit_axioms line in a built module, after its
#          negative control, a fixture whose ungated theorems it must report), no file names a
#          downstream simulator repository (no_name_gate.sh, after its control), the vendored Sail
#          model's text and licences (lift_sail_intake: check_intake.sh --text-only; lift_rv64_sail_intake:
#          the same for the RV64IMAC model, LIFT G5c), LIFT's simulator
#          Fast_Engine against its model RV32_Arch_Model step by step, with no Sail (lift_fast_lockstep:
#          fast_lockstep_test.sh: lift_run and fast_lockstep built natively, the harness's control,
#          the self-tests, 100 random programs, and a mutant with SLT and SLTU swapped that must be
#          caught), LIFT's engines through their one interface (lift_engine_lockstep:
#          engine_lockstep_test.sh: the harness's control on both orders, the self-tests with arch
#          under test, whole runs by each path lift_run takes, the engine generated against arch and
#          fast, checkpoints saved by one engine and resumed on another, the selector's refusal), LIFT's RV64
#          engines through their one interface (lift_rv64_engine_lockstep: rv64_engine_lockstep_test.sh,
#          time-bounded: lift_run64 and rv64_engine_lockstep built natively, the harness's control (perturbed
#          views, broken engine copies), the seven engines against arch step by step on self-tests, random
#          programs and, with RISCV_TESTS, 26 riscv-tests, whole runs, self-modifying programs, the knob words,
#          lift_run64's stats and commit log on every engine, the selector's refusal), the bridge's
#          generated register lemmas and its text (lift_bridge_gen: bridge_test.sh
#          --text-only), LIFT's ISem terms of RV32I, M and the CSR and system instructions against
#          RV32_Arch_Model, run as compiled code on random states (lift_isem: isem_test.sh: isem_random built
#          natively, the 62 terms, semOf's dispatch, six wrong pairs that must be caught, a wrong
#          term the proof step must refuse), the Lean-only checks
#          (image_check: program images; engine_examples: every engine
#          on lgraph-sim's in-Lean examples, each example's run covered, and the ir route's refusal
#          of the malformed ones; engine_example: formats/engine.md's worked example on every route
#          and mode, its known trace and checkpoint, and the document's listing of it), the
#          certificate format (dcert_version_check: the codec on every version; cert_admit_selftest.sh:
#          every driver admits DCERT4 and refuses the rest, on certificates built from the committed
#          fixtures/cert_admit_selftest/ram12.dcert; dcert_delta_controls.sh: the one Python certificate reader and its
#          refusals), the drivers that need no lhd (quick_selftest.sh: dcert2_memroute's self-test and
#          fixtures, lgraph-sim's command line), the operator corpus on every engine against ref
#          (opcorpus_test.sh, interpreted), sym_observe_test, LIFT's RTL theorem on a toy design
#          (rtl_theorem_test.sh: the refinement-map check on fixtures/rtl_theorem_test, passing and failing, and
#          LIFT.RTLTheoremTest.rtl_streams applied to the emitted verdicts), the commit level's generic files
#          (lift_commit_cert_gen: commit_cert_test.sh --text-only), the ISA description format on its toy
#          fixtures (isa_desc_selftest: pass/ISA/Shared/tests/isa_desc_selftest.sh: the text form read back,
#          the well-formedness check and 25 refusals by fault name, the toy extension composed and the
#          clashing module refused, ten programs to their known traces on the reference simulator, in Lean
#          and through isa_ref_run, and the driver's controls), the wired product of two checked
#          designs (refmap_wire_test.sh: fixtures/refmap_wire_test, a producer and a consumer wired by one
#          registered channel, their mutants failing, Check.refmap_wire1 applied to the four
#          verdicts, the consumer's assumption from the producer's guarantee), the product check
#          (prodref_selftest.sh: fixtures/prodref_selftest, two buffers whose wired product refines a two-place
#          FIFO on three routes; a wrong wiring, a wrong end spec, a wrong init and a missing guard
#          fail, an ill-formed wiring is refused, a lying solver is rejected; the F1 file and
#          ProdRefPasses.toRef / prodRef_exec on it build), a reset cycle (reset_all_test.sh:
#          fixtures/reset_all_test, Check.resetAllB decided and resetAll_next applied, a design with a
#          flop without reset refused, sym_refmap's init:reset and init:reset_zero verdicts both
#          ways, sym_verify's init:reset refused where a flop has no reset), the abstraction
#          driver's tools (abstraction_selftest.sh: fixtures/abstraction_selftest, channel inference
#          on four port tables, the manifest checker accepting two manifests and refusing nine wrong
#          ones by name, the emitted manifest theorem built by decide; abstraction_driver_test.sh:
#          fixtures/abstraction_driver_test, the driver end to end on toy designs: the faithful
#          search, the counterexample-driven repair, the rank search, the slot form of a bag, the
#          protocol-respecting master, CEGAR on a chain and on a mixed system), the spec link
#          (speclink_selftest.sh: a toy spec's hand-written Lean model proved on three routes, four wrong
#          models failing by the named item, names and shapes refused, a lying solver rejected, the F1
#          file with its model guard, a theorem reading specOf's events off the model, a model text that
#          fails the guard), reach_selftest, judge_selftest, the Pyrope library's worked examples
#          (pyrope_examples: pass/lean/tools/Pyrope/tests/pyrope_examples_test.sh: units exported by lhd,
#          their goals closed by proof files that cite the library and accepted by `formal.proofs=`, a
#          wrong invariant refused, a `sorry` not counted), and
#          one design under lhd sim and cert_run from the same inputs, compared cycle by cycle
#          (sim_compare_test.sh: scripts/sim_compare.py's stimulus bridge and comparison, and their
#          controls).
#   full   nightly (about 4 h): quick, then the sym, refmap, run, ckpt and lhd_ckpt_import
#          self-tests, xpatch, the certificates lhd writes (lhd_dcert_test.sh: DCERT4, admitted,
#          and byte for byte the Lean literal's, dcert_parity.py), the lake side (LgraphSim, and
#          under the axiom gate vc's compiler and optimizer against interpretDesign, CompileOpt, the
#          Mathlib-side format theorems, CertIOAudit, and vc's engine as EngineSelector returns it
#          against interpretDesign, HDLProof.Run.EngineInterp, which builds HDLProof.Run.Engine's
#          closure under lake too), the adversarial controls of the verified_compiler static gates
#          and of the axiom audit on fresh exports (audit_controls_test.sh, with
#          fixtures/audit_controls_test/; LHD exports two toys: static_gate_policy runs
#          Lgraph_IR_Semantics_Simulator/tests/d4/static_gate_policy_controls.sh, every control refused
#          for its reason, and both toys' verified exports, one with no nodes, passing vc_gates.py
#          and failing it once a theorem naming <Top>_residual is appended; axiom_audit_controls
#          runs scripts/axiom_audit_controls.sh on a toy's verified export and its legacy export with
#          the bridge and the chunked well-formedness proof, both typechecked by lake: every control
#          refused for its reason, none skipped, both exports accepted), the census traces, the
#          Verilog designs against Verilator on
#          every route (vref_test.sh, with TV and legacy), the legacy route on three signature
#          benchmarks against route:ir (legacy_sig_test.sh: every Verilog operator, Pyrope's whole-array and two-clock
#          memories, and VX_core from the census rows), the operator corpus natively on every
#          route and TV (opcorpus_test.sh),
#          the exporter's memory depth (design_scan_test's DesignScanMemoryDepth unit tests), the
#          real scanner's multi-domain certificates in Lean (scanner_dcert_test.sh), and the
#          LIFT's Sail reference (lift_sail_oracle: lean-sail fetched, the Sail model, its axiom gate
#          lines and lift_oracle built by lake, the oracle's self-test; lift_sail_riscv_tests: the
#          oracle on riscv-tests against tests/oracle_riscv_tests.tsv; lift_sail_loop: Sail's own
#          generated loop against the oracle's step driver on the same programs; lift_sail_regen: the model
#          regenerated from Sail RISC-V byte for byte; lift_rv64_sail_oracle, lift_rv64_sail_riscv_tests,
#          lift_rv64_sail_regen: the same for the RV64IMAC model, LIFT G5c; lift_rv64_bridge, lift_rv64_decode,
#          lift_rv64_riscv_tests: the RV64 bridge, the RV64 decoder against Sail's, lift_run64 on riscv-tests
#          against Sail; lift_rv64_engine_riscv_tests: the same on the six other RV64 engines, ENGINES), LIFT's
#          RV32_Arch_Model against the Sail model step
#          by step (lift_lockstep: lift_lockstep built by lake, the harness's control, the self-tests,
#          100 random programs and the decoder sweep; lift_lockstep_riscv_tests: riscv-tests, each the
#          same to its end or up to its first compressed instruction), LIFT's simulator on riscv-tests
#          (lift_fast_riscv_tests: lift_run gives the table's verdict, steps and minstret, and Fast_Engine
#          and RV32_Arch_Model are the same at every step; lift_fast_diff: lift_run's commit log against Spike's
#          and sail_riscv_sim's on rv32ui, rv32um and rv32mi, each difference in an explained
#          class; lift_engine_riscv_tests: lift_run engine:arch and engine:generated give the table's
#          verdicts, steps and minstret and engine:fast's commit log, and arch and generated are each the
#          same as fast at every step; each program cut at half its steps, saved and resumed on
#          another engine),
#          LIFT's bridge, RV32_Arch_Model equal to the Sail model on ClassI (lift_bridge: lake builds
#          LIFTRV32Sail.Sail_Bridge.Audit, every gate line with only the standard axioms), the base
#          lemmas of a commit-level certificate's bit-vector model (lift_commit_cert:
#          commit_cert_test.sh, lake builds LIFT.CertBVAudit, every gate line with only the standard
#          axioms), the
#          exporter's oracles (pass/lean/Exporter/Frontend/scripts/*_oracle.sh: small designs
#          exported by lhd, every Lean route on their certificates against iverilog on the source,
#          and the value gates on the real scanner's certificates), all 21 in one test (about 30
#          min).
#   long   weekly (about 20 to 26 h, most of it L3: about 12 probes reach the 90 min timeout): L1 to L5 only, in long_tier.sh (its header
#          says what each runs, fails on and writes, and its environment): L1 census_speed
#          (cert_trace and cert_run, ir and vc, on the census speed rows: $OUT/speed.tsv), L2
#          fp_census (route:fp of cert_trace and dcert2_memroute against route:ir: $OUT/fp.tsv), L3
#          sym_survey (sym_survey.py on a certificate list: $OUT/survey.tsv), L4 cert_corpus (every
#          certificate admitted, traced, and the DCERT3 conversions' round trip: $OUT/corpus.tsv),
#          L5 cold_build (quick, on a .build-proj.sh into an empty .olean-dev in a new tree, and every
#          native from an empty ROOT). Its tables are compared with last week's (PREV_LONG): a
#          trace or an admission fails the run, a number more than 10% off is reported in the note.
#
# One line per test, then a summary:
#   PASS <test> (<seconds> s)
#   FAIL <test> (<what failed>; log <file>)
#   SKIP <test> (<why>)
# The exit code is 0 only when every test passed. A SKIP is counted as a failure under STRICT=1,
# which a CI sets, so nothing passes by not running. ROUTES must be unset (a tier runs every
# route), and the sym and refmap self-tests must say they ran fp, ir and vc. Each self-test checks
# that the build it runs on is a build of the current sources (check_fresh.sh), so BUILD=0 on a
# stale .olean-dev fails.
#
# Environment:
#   OUT          results folder (default generated/run_tier/<tier>)
#   LHD          an lhd that writes `memories` into _io.json (default bazel-bin/lhd/lhd); the full
#                tier's static_gate_policy and axiom_audit_controls export with it (without it, SKIP)
#   BUILD=0      reuse formal/lean/.olean-dev instead of rebuilding it
#   STRICT=1     a SKIP fails the run
#   ONLY         test names separated by spaces (quick and full): only those run, and every other
#                test is a SKIP with the note "not in ONLY", so a STRICT=1 run with ONLY fails. For
#                running one or two tests through the tier
#   CENSUS_ROWS  folder of census rows (<family>/rows/<design>/{lean/*.dcert,stim.txt}) and
#   STAGE0       folder of their reference traces (out_<design>_<route>_32.txt), for the census
#                traces (full); without them the test is a SKIP. legacy_sig reads VX_core's row
#                (vortex/rows/VX_core/{s2,stim.txt}); without it legacy_sig is a SKIP
#   NATROOT      build-opt.sh ROOT for the native cert_trace and per-design simulators of the census
#                traces, vref_test, legacy_sig and opcorpus_test (default $OUT/natroot)
#   verilator on PATH for vref_test and legacy_sig (full); without it each is a SKIP
#   SYM_NAT      a native root with sym_verify, sym_refmap and cadical for abstraction_driver_test;
#                unset: they are built under NATROOT (sym_natives) and a failed build is a FAIL
#   RISCV_TESTS  riscv-tests' build/isa, for lift_sail_riscv_tests, lift_lockstep_riscv_tests,
#                lift_fast_riscv_tests, lift_fast_diff, lift_engine_riscv_tests, lift_rv64_riscv_tests and
#                lift_rv64_engine_riscv_tests (full); without it each is a SKIP; lift_rv64_engine_lockstep
#                (quick) runs its riscv-tests part only with it
#   SPIKE, SAIL_SIM  the spike and sail_riscv_sim binaries, for lift_fast_diff (full); without them a
#                SKIP
#   SAIL_ROOT, SAIL_RISCV, z3 on PATH  the Sail toolchain (Sail/intake/generate.sh), for
#                lift_sail_regen (full); without them a SKIP. lift_sail_oracle fetches lean-sail
#                (network on the first run, or LEAN_SAIL_URL)
#   DESIGN_SCAN_TEST  the //pass/lean:design_scan_test binary (default
#                bazel-bin/pass/lean/design_scan_test): the exporter's memory depth, the scanner's
#                certificates and the exporter oracles' value gates run it (full); iverilog and vvp
#                on PATH and LHD for the exporter oracles; without any of them the test is a SKIP
set -uo pipefail
TIER="${1:-}"
[[ "$TIER" == quick || "$TIER" == full || "$TIER" == long ]] || { echo "usage: run_tier.sh quick|full|long" >&2; exit 2; }
[[ "$TIER" != long || -z "${ONLY:-}" ]] || { echo "run_tier: ONLY is for quick and full; long has LONG_ITEMS" >&2; exit 2; }
# a tier runs every route: ROUTES (which the sym and refmap self-tests read) would drop some
[[ -z "${ROUTES:-}" ]] || { echo "run_tier: ROUTES is set ($ROUTES); a tier runs every route, unset it" >&2; exit 2; }
SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT="$(cd "$SCRIPT_DIR/../../../.." && pwd)"
L="$ROOT/formal/lean"
OUT="${OUT:-$ROOT/generated/run_tier/$TIER}"
LHD="${LHD:-$ROOT/bazel-bin/lhd/lhd}"
DESIGN_SCAN_TEST="${DESIGN_SCAN_TEST:-$ROOT/bazel-bin/pass/lean/design_scan_test}"
STRICT="${STRICT:-0}"
NATROOT="${NATROOT:-$OUT/natroot}"
mkdir -p "$OUT"
SUMMARY="$OUT/summary.tsv"
printf 'test\tresult\tseconds\tnote\n' > "$SUMMARY"
npass=0; nfail=0; nskip=0

# selected <test>: the test is to run (ONLY unset, or it names the test)
selected() { [[ -z "${ONLY:-}" || " $ONLY " == *" $1 "* ]]; }

record() { # <test> <PASS|FAIL|SKIP> <seconds> <note>; a test ONLY does not name is a SKIP
  selected "$1" || set -- "$1" SKIP 0 "not in ONLY"
  printf '%s\t%s\t%s\t%s\n' "$1" "$2" "$3" "$4" >> "$SUMMARY"
  case "$2" in
    PASS) npass=$((npass + 1)); echo "PASS $1 ($3 s)" ;;
    FAIL) nfail=$((nfail + 1)); echo "FAIL $1 ($4)" ;;
    SKIP) nskip=$((nskip + 1)); echo "SKIP $1 ($4)" ;;
  esac
}

# run_test <name> <ok-pattern or -> <command...>: PASS when the command exits 0 and, unless the
# pattern is `-`, its log has a line matching the pattern
run_test() {
  local name=$1 pat=$2; shift 2
  selected "$name" || { record "$name" SKIP 0 "not in ONLY"; return 0; }
  local log="$OUT/$name.log" t0=$SECONDS rc
  "$@" > "$log" 2>&1; rc=$?
  local dt=$((SECONDS - t0))
  if [[ $rc -ne 0 ]]; then
    record "$name" FAIL "$dt" "exit $rc: $(grep -m1 -E 'FAIL|error|Error' "$log" | cut -c1-120); log $log"
  elif [[ "$pat" != - ]] && ! grep -qE "$pat" "$log"; then
    record "$name" FAIL "$dt" "no line matching '$pat'; log $log"
  else
    record "$name" PASS "$dt" ""
  fi
}

lean_check() { # <check>: a tests/<check>.lean that prints PASS ...
  (cd "$L" && LEAN_PATH="$PWD/.olean-dev" lean --run "$SCRIPT_DIR/$1.lean" "${@:2}")
}

finish() { # the summary line; the exit status of the run
  echo "summary: $npass passed, $nfail failed, $nskip skipped (results $SUMMARY)"
  [[ $nfail -eq 0 && ( "$STRICT" != 1 || $nskip -eq 0 ) ]]
}

echo "run_tier $TIER at $(cd "$ROOT" && git rev-parse --short HEAD) ($(cd "$ROOT" && git status --porcelain | grep -vc '^??') files changed)"
[[ -z "${ONLY:-}" ]] || echo "only: $ONLY (every other test is a SKIP)"

# ---- long: L1 to L5 only (long_tier.sh, sourced: it reports each item through record)
if [[ "$TIER" == long ]]; then
  . "$SCRIPT_DIR/long_tier.sh"
  finish; exit $?
fi

# ---- quick
if [[ "${BUILD:-1}" != 0 ]]; then
  build_proj() { (cd "$L" && bash .build-proj.sh) && ! grep -q ' FAIL ' "$OUT/build_proj.log"; }
  run_test build_proj - build_proj
else
  record build_proj SKIP 0 "BUILD=0: formal/lean/.olean-dev reused"
fi
# every test below runs on formal/lean/.olean-dev: it must be a build of these sources
run_test fresh_build - bash "$SCRIPT_DIR/check_fresh.sh" "$ROOT"
run_test axiom_gate_controls '^axiom_gate_controls: PASS' bash "$ROOT/pass/lean/specialization/tests/axiom_gate_controls.sh"
run_test csimp_gate '^PASS csimp_gate: ' bash "$SCRIPT_DIR/csimp_gate_check.sh" "$OUT/csimp_gate"
run_test no_name_gate '^PASS no_name_gate: ' bash "$SCRIPT_DIR/no_name_gate.sh" "$OUT/no_name_gate"
# LIFT route 1's reference, Sail's Lean RV32IMC model (vendored): its text and licences
SR="$ROOT/pass/ISA/RISCV/Sail_Refined_Simulator"
run_test lift_sail_intake '^PASS check_intake: ' bash "$SR/Sail/intake/check_intake.sh" "$OUT/lift_sail_intake" --text-only
# the same for the RV64IMAC model (LIFT G5c, stage 1): LeanRV64IMAC's text, licences and oracle register map
run_test lift_rv64_sail_intake '^PASS check_intake: ' bash "$SR/Sail/intake/check_intake.sh" "$OUT/lift_rv64_sail_intake" \
  --text-only --profile rv64imac
# LIFT route 1's simulator Fast_Engine against its model RV32_Arch_Model, step by step (no Sail): lift_run and
# fast_lockstep built natively, the control, the self-tests, random programs, the SLT/SLTU mutant
LIFT_NATROOT="$OUT/natroot_lift"
run_test lift_fast_lockstep '^PASS fast_lockstep: ' env NATROOT="$LIFT_NATROOT" \
  bash "$SR/tests/fast_lockstep_test.sh" "$OUT/out_lift_fast"
# LIFT route 1's engines through their one interface (no Sail): engine_lockstep built natively, the
# harness's control on both orders, the self-tests with arch under test, whole runs by each path
# lift_run takes, the engine generated (G3) against arch and fast, checkpoints (M6) saved by one engine and
# resumed on another, the selector's refusal
run_test lift_engine_lockstep '^PASS engine_lockstep: ' env NATROOT="$LIFT_NATROOT" \
  bash "$SR/tests/engine_lockstep_test.sh" "$OUT/out_lift_engine"
# LIFT's RV64 engines through their one interface (no Sail), time-bounded: lift_run64 and rv64_engine_lockstep
# built natively, the harness's control, the seven engines against arch step by step (self-tests, random programs,
# and with RISCV_TESTS 26 riscv-tests), whole runs, self-modifying programs, the knob words, the selector's refusal
run_test lift_rv64_engine_lockstep '^PASS rv64_engine_lockstep: ' env NATROOT="$LIFT_NATROOT" \
  timeout 3600 bash "$SR/tests/rv64_engine_lockstep_test.sh" "$OUT/out_lift_rv64_engine"
# LIFT route 1's bridge (RV32_Arch_Model = Sail on ClassI): its generated register lemmas and its text
run_test lift_bridge_gen '^PASS bridge_test: ' bash "$SR/tests/bridge_test.sh" "$OUT/lift_bridge_gen" --text-only
# LIFT's ISem terms of RV32I, M and the CSR and system instructions (milestone G1, widened in M4),
# made from RV32_Arch_Model by isem_table and proved equal to RV32_Arch_Model.execute when .build-proj.sh builds them:
# isem_random built natively, each term against RV32_Arch_Model.execute on random machines, semOf's dispatch,
# the controls (six wrong pairs; a wrong term the proof step must refuse)
run_test lift_isem '^PASS isem_test: ' env NATROOT="$LIFT_NATROOT" bash "$SR/tests/isem_test.sh" "$OUT/out_lift_isem"
for c in native_symbolic fp_symbolic mem_addr_check getmask_fast_check wide_fast_check legacy_fast_check \
         residual_opt_check residual_inc_check stim_tab_check ckpt_check image_check; do
  run_test "$c" '^PASS' lean_check "$c"
done
run_test engine_examples '^PASS engine: [1-9][0-9]* runs$' lean_check engine_check 64 --examples
# formats/engine.md's worked example (tests/engine_example.lean) on fixtures/cert_admit_selftest/ram12.dcert, on every
# route and mode: each prints the known trace and writes the known checkpoint; and the listing in
# engine.md is the file between its listing markers
engine_example() {
  local d="$OUT/out_engine_example" ex="$SCRIPT_DIR/engine_example.lean" doc="$SCRIPT_DIR/../formats/engine.md"
  local bad=0 n=0 opts tag
  mkdir -p "$d"
  if ! diff <(sed -n '/^-- engine.md listing: begin$/,/^-- engine.md listing: end$/p' "$ex" | sed '1d;$d') \
       <(sed -n '/^<!-- engine_example.lean listing: begin -->$/,/^<!-- engine_example.lean listing: end -->$/p' "$doc" \
         | sed '1,2d' | sed '$d' | sed '$d') > "$d/listing.diff"; then
    echo "FAIL: engine.md's listing is not tests/engine_example.lean (diff in $d/listing.diff)"; bad=1
  fi
  cat > "$d/want.txt" <<'EOF'
OUTPUTS bad_rd ok_rd ok_w0 rd_o
STEP 0 1 1 1 0
STEP 1 1 1 1 17
STEP 2 1 1 1 34
STEP 3 0 1 1 254
STEP 4 1 1 1 0
STEP 5 1 1 1 254
STEP 6 1 1 1 0
STEP 7 1 1 1 90
CKPT cycle 8
STEP 8 1 1 1 17
STEP 9 0 1 1 254
EOF
  cat > "$d/want.ckpt" <<'EOF'
lhdcert-ckpt v1
design f2c2fbae336c4010
cycle 8
flops 0
mems 1
mem 4 8 12 0 5
0 fe
1 11
2 22
3 5a
b fe
exts 0
digest 0b4fab79fd67776c
EOF
  for opts in "" "mem:fun" "inc:scan" "inc:off" "opt:off" "route:ir" "route:ir ir:raw" "route:ref" \
              "route:fp" "route:fp share:off" "route:fp loop:full" "route:fp fpmem:tree" "route:fp fpmem:chain"; do
    tag=${opts:-default}; tag=${tag//[: ]/_}; n=$((n + 1))
    # shellcheck disable=SC2086
    if ! lean_check engine_example "$SCRIPT_DIR/fixtures/cert_admit_selftest/ram12.dcert" 8 "$d/$tag.ckpt" $opts \
         > "$d/$tag.out" 2> "$d/$tag.err"; then
      echo "FAIL: [$opts] exited non-zero: $(head -1 "$d/$tag.err")"; bad=1
    elif ! cmp -s "$d/$tag.out" "$d/want.txt"; then
      echo "FAIL: [$opts] trace differs:"; diff "$d/want.txt" "$d/$tag.out" | head -5; bad=1
    elif ! cmp -s "$d/$tag.ckpt" "$d/want.ckpt"; then
      echo "FAIL: [$opts] checkpoint differs:"; diff "$d/want.ckpt" "$d/$tag.ckpt" | head -5; bad=1
    else
      echo "same [$opts] ($(head -1 "$d/$tag.err"))"
    fi
  done
  [[ $bad -eq 0 ]] && echo "PASS engine_example: $n routes and modes, the listing"
}
run_test engine_example '^PASS engine_example' engine_example
run_test quick_selftest '^PASS quick_selftest' env OUT="$OUT/out_quick" bash "$SCRIPT_DIR/quick_selftest.sh"
run_test dcert_version_check '^PASS dcert_version_check' lean_check dcert_version_check "$SCRIPT_DIR/fixtures/cert_admit_selftest/ram12.dcert"
run_test cert_admit_selftest '^PASS cert_admit_selftest' env OUT="$OUT/out_cert_admit" bash "$SCRIPT_DIR/cert_admit_selftest.sh"
run_test dcert_delta_controls '^PASS: dcert_delta_controls' bash \
  "$ROOT/pass/lean/Lgraph_IR_Semantics_Simulator/tests/d4/dcert_delta_controls.sh" "$SCRIPT_DIR/fixtures/cert_admit_selftest/ram12.dcert" \
  "$OUT/out_dcert_delta"
run_test opcorpus '^PASS opcorpus_test' env OUT="$OUT/out_opcorpus" bash "$SCRIPT_DIR/opcorpus_test.sh"
run_test sym_observe_test '^PASS sym_observe_test' env OUT="$OUT/out_observe" bash "$SCRIPT_DIR/sym_observe_test.sh"
# LIFT's RTL theorem on a toy design (milestone M3a): the refinement-map check on the committed toy
# certificates (the design passes, its mutant fails), and LIFT.RTLTheoremTest.rtl_streams applied to the verdicts
run_test rtl_theorem_test '^PASS rtl_theorem_test' env OUT="$OUT/out_rtl_theorem" bash "$SCRIPT_DIR/rtl_theorem_test.sh"
# the commit level's generic files (M3c): certgen compiles, no forbidden word in the Lean files
run_test lift_commit_cert_gen '^PASS commit_cert_test: ' bash "$SR/tests/commit_cert_test.sh" \
  "$OUT/lift_commit_cert_gen" --text-only
# the ISA description format (pass/ISA/Shared/LIFT/Desc) on its toy fixtures: the text form, the
# well-formedness check and its refusals by fault name, a module composed and a clashing one refused,
# known traces on the reference simulator (in Lean and through isa_ref_run), the driver's controls
run_test isa_desc_selftest '^PASS isa_desc_selftest: ' bash "$ROOT/pass/ISA/Shared/tests/isa_desc_selftest.sh" \
  "$OUT/out_isa_desc"
# the wired product of two checked designs (Check.refmap_wire1) on a toy: a producer and a consumer
# wired by one registered channel, their mutants failing, the composed theorem on the four verdicts
run_test refmap_wire_test '^PASS refmap_wire_test' env OUT="$OUT/out_refmap_wire" bash "$SCRIPT_DIR/refmap_wire_test.sh"
# the product check (sym_refmap prodref, Check.ProdRef): a wired product of spec certificates refines an
# end spec; its negative controls (a wrong wiring, a wrong end spec, a wrong init, a missing guard)
run_test prodref_selftest '^PASS prodref_selftest' env OUT="$OUT/out_prodref" bash "$SCRIPT_DIR/prodref_selftest.sh"
# a reset cycle returns every flop to its reset value (Check.ResetAll): the decided check and
# resetAll_next on a toy, a design with a flop without reset refused, a mutated guard failing,
# sym_refmap's verdicts from the power-on state (init:reset: the flops without a reset free;
# init:reset_zero: one state), passing and failing both ways, and sym_verify's init:reset
run_test reset_all_test '^PASS reset_all_test' env OUT="$OUT/out_reset_all" bash "$SCRIPT_DIR/reset_all_test.sh"
# the abstraction driver's tools on toys: channel inference, the manifest checker and its controls
run_test abstraction_selftest '^PASS abstraction_selftest' env OUT="$OUT/out_abstraction" bash "$SCRIPT_DIR/abstraction_selftest.sh"
if [[ -x "$LHD" ]]; then
  run_test reach_selftest '^PASS reach_selftest' env LHD="$LHD" OUT="$OUT/out_reach" bash "$SCRIPT_DIR/reach_selftest.sh"
  run_test judge_selftest 'judge self-test: all passed' env LHD="$LHD" OUT="$OUT/out_judge" bash "$SCRIPT_DIR/judge_selftest.sh"
  # the abstraction driver's search on toys: the faithful search, the refinement from the kept map,
  # a mutant's refuted order, component-level CEGAR (needs the native tools, Verilator, rIC3)
  # SYM_NAT unset: the native sym_verify and sym_refmap are built here, under NATROOT (build-opt.sh is
  # incremental, so a NATROOT kept between runs rebuilds only what changed), with cadical beside them
  sym_natives() {
    local m
    for m in sym_verify sym_refmap; do
      (cd "$L" && OPT=-O2 ROOT="$NATROOT" bash Futamura_Projection_Scripts/build-opt.sh \
        "$ROOT/pass/lean/tools/proof/$m.lean") || return 1
    done
    local cad; cad=$(command -v cadical) || { echo "cadical is not on PATH"; return 1; }
    ln -sfn "$cad" "$NATROOT/nat/cadical"
    echo "sym natives built under $NATROOT/nat"
  }
  SYM_NAT_RUN="${SYM_NAT:-}"
  if [[ -z "$SYM_NAT_RUN" ]]; then
    run_test sym_natives '^sym natives built under ' sym_natives
    grep -qs '^sym natives built under ' "$OUT/sym_natives.log" && SYM_NAT_RUN="$NATROOT/nat"
  fi
  if [[ -n "$SYM_NAT_RUN" ]]; then
    run_test abstraction_driver_test '^PASS abstraction_driver_test' env LHD="$LHD" SYM_NAT="$SYM_NAT_RUN" \
      OUT="$OUT/out_abstraction_driver" bash "$SCRIPT_DIR/abstraction_driver_test.sh"
  else
    record abstraction_driver_test FAIL 0 "the native sym_verify and sym_refmap did not build (sym_natives)"
  fi
  # the spec link (sym_refmap speclink, Check.SpecLink): a hand-written Lean model is a spec certificate's
  # spec; its negative controls (wrong next value, allowed bit, presented word), the F1 file and its guard
  if [[ -n "$SYM_NAT_RUN" ]]; then
    run_test speclink_selftest '^PASS speclink_selftest' env LHD="$LHD" SYM_NAT="$SYM_NAT_RUN" \
      OUT="$OUT/out_speclink" bash "$SCRIPT_DIR/speclink_selftest.sh"
  else
    record speclink_selftest FAIL 0 "the native sym_refmap did not build (sym_natives)"
  fi
  # lhd sim and cert_run on one design from the same inputs (sim/formats/vcd.md, trace.md)
  run_test sim_compare_test '^PASS sim_compare_test' env LHD="$LHD" OUT="$OUT/out_sim_compare" bash "$SCRIPT_DIR/sim_compare_test.sh"
  # the Pyrope library's worked examples: units exported by `lhd formal verify --emit-dir lean:`, their
  # goals closed by proof files that cite the library and accepted by `formal.proofs=`, the theorems
  # about whole runs through the axiom gate, a wrong invariant refused and a `sorry` not counted
  run_test pyrope_examples '^PASS pyrope_examples_test' env LHD="$LHD" \
    bash "$ROOT/pass/lean/tools/Pyrope/tests/pyrope_examples_test.sh" "$OUT/out_pyrope_examples"
else
  record reach_selftest SKIP 0 "no lhd at $LHD"
  record judge_selftest SKIP 0 "no lhd at $LHD"
  record speclink_selftest SKIP 0 "no lhd at $LHD"
  record sim_compare_test SKIP 0 "no lhd at $LHD"
  record pyrope_examples SKIP 0 "no lhd at $LHD"
fi

# ---- full
if [[ "$TIER" == full ]]; then
  if [[ -x "$LHD" ]]; then
    # each names the routes it ran: all three, or the test did less than it claims
    run_test sym_selftest '^PASS: sym_selftest \(routes: fp ir vc\)$' env LHD="$LHD" OUT="$OUT/out_sym" \
      bash "$SCRIPT_DIR/sym_selftest.sh"
    run_test refmap_selftest '^PASS: refmap_selftest \(routes: fp ir vc\)$' env LHD="$LHD" OUT="$OUT/out_refmap" \
      bash "$SCRIPT_DIR/refmap_selftest.sh"
    run_test run_selftest '^PASS run_selftest' env LHD="$LHD" OUT="$OUT/out_run" bash "$SCRIPT_DIR/run_selftest.sh"
    run_test ckpt_selftest '^PASS ckpt_selftest' env LHD="$LHD" OUT="$OUT/out_ckpt" bash "$SCRIPT_DIR/ckpt_selftest.sh"
    run_test lhd_ckpt_import_test '^PASS lhd_ckpt_import_test' env LHD="$LHD" OUT="$OUT/out_import" \
      bash "$SCRIPT_DIR/lhd_ckpt_import_test.sh"
    run_test lhd_dcert '^PASS lhd_dcert_test' env LHD="$LHD" OUT="$OUT/out_lhd_dcert" bash "$SCRIPT_DIR/lhd_dcert_test.sh"
    if command -v cadical > /dev/null; then
      run_test xpatch - env LHD="$LHD" OUT="$OUT/out_xpatch" bash "$ROOT/pass/lean/xpatch/run.sh"
    else
      record xpatch SKIP 0 "cadical is not on PATH"
    fi
  else
    for t in sym_selftest refmap_selftest run_selftest ckpt_selftest lhd_ckpt_import_test lhd_dcert xpatch; do
      record "$t" SKIP 0 "no lhd at $LHD"
    done
  fi
  # the Mathlib side: the verified compiler's optimizer, lgraph-sim, the certificate format's
  # theorems (the round trip, injectivity) and vc's engine as EngineSelector returns it against
  # interpretDesign (EngineSelector_vc_sound_interp), whose #audit_axioms lines fail the build on a
  # sorry or a native axiom (CompileOpt, CertIOAudit, HDLProof.Run.EngineInterp)
  run_test lake - bash -c "cd '$L' && lake build LeanSemanticPrimitives.Compiler.CompileOpt LgraphSim \
    LeanSemanticPrimitives.Compiler.CertIOAudit HDLProof.Run.EngineInterp"
  # the adversarial controls of the verified_compiler static gates (vc_gates.py) and of the axiom audit
  # (axiom_audit.py), on lhd's fresh exports of the toys in fixtures/audit_controls_test/: every control
  # refused for its reason, every export accepted; the axiom audit's exports typechecked by lake
  if [[ -x "$LHD" ]]; then
    run_test static_gate_policy '^PASS audit_controls_test static_gate_policy: ' env LHD="$LHD" \
      OUT="$OUT/out_static_gate_policy" bash "$SCRIPT_DIR/audit_controls_test.sh" static_gate_policy
    run_test axiom_audit_controls '^PASS audit_controls_test axiom_audit_controls: ' env LHD="$LHD" \
      OUT="$OUT/out_axiom_audit_controls" bash "$SCRIPT_DIR/audit_controls_test.sh" axiom_audit_controls
  else
    record static_gate_policy SKIP 0 "no lhd at $LHD"
    record axiom_audit_controls SKIP 0 "no lhd at $LHD"
  fi
  # LIFT route 1's reference: lean-sail fetched, Sail's Lean model and its axiom gate lines built by
  # lake, the oracle's self-test; the oracle on riscv-tests against its expected table; the model
  # regenerated byte for byte from Sail RISC-V
  run_test lift_sail_oracle '^PASS lift_oracle_selftest' bash "$SR/tests/sail_oracle_test.sh"
  if [[ -n "${RISCV_TESTS:-}" && -d "${RISCV_TESTS:-}" ]]; then
    run_test lift_sail_riscv_tests '^PASS oracle_riscv_tests: ' bash "$SR/tests/oracle_riscv_tests.sh" "$OUT/out_lift_rvt"
    # Sail's own generated loop (loop:sail, loop:fuel) against the oracle's step driver, on the same programs
    run_test lift_sail_loop '^PASS sail_loop_test: ' bash "$SR/tests/sail_loop_test.sh" "$OUT/out_lift_loop"
  else
    record lift_sail_riscv_tests SKIP 0 "RISCV_TESTS (riscv-tests' build/isa) is not set"
    record lift_sail_loop SKIP 0 "RISCV_TESTS (riscv-tests' build/isa) is not set"
  fi
  # LIFT route 1's RV32_Arch_Model against the Sail model, step by step: the harness's control, the
  # self-tests, random programs and the decoder sweep; then riscv-tests
  run_test lift_lockstep '^PASS lift_lockstep: ' bash "$SR/tests/lockstep_test.sh" "$OUT/out_lift_lockstep"
  if [[ -n "${RISCV_TESTS:-}" && -d "${RISCV_TESTS:-}" ]]; then
    run_test lift_lockstep_riscv_tests '^PASS lockstep_riscv_tests: ' bash "$SR/tests/lockstep_riscv_tests.sh" \
      "$OUT/out_lift_lockstep_rvt"
  else
    record lift_lockstep_riscv_tests SKIP 0 "RISCV_TESTS (riscv-tests' build/isa) is not set"
  fi
  # LIFT's simulator (lift_run, Fast_Engine) on riscv-tests: the table's verdicts, steps and minstret, and
  # Fast_Engine and RV32_Arch_Model the same at every step; then its commit log against Spike's and Sail's
  if [[ -n "${RISCV_TESTS:-}" && -d "${RISCV_TESTS:-}" ]]; then
    run_test lift_fast_riscv_tests '^PASS fast_riscv_tests: ' env NATROOT="$LIFT_NATROOT" \
      bash "$SR/tests/fast_riscv_tests.sh" "$OUT/out_lift_fast_rvt"
    if [[ -n "${SPIKE:-}" && -x "${SPIKE:-}" && -n "${SAIL_SIM:-}" && -x "${SAIL_SIM:-}" ]]; then
      run_test lift_fast_diff '^PASS fast_diff_test: ' env NATROOT="$LIFT_NATROOT" \
        bash "$SR/tests/fast_diff_test.sh" "$OUT/out_lift_fast_diff"
    else
      record lift_fast_diff SKIP 0 "SPIKE and SAIL_SIM (spike, sail_riscv_sim) are not set"
    fi
  else
    record lift_fast_riscv_tests SKIP 0 "RISCV_TESTS (riscv-tests' build/isa) is not set"
    record lift_fast_diff SKIP 0 "RISCV_TESTS (riscv-tests' build/isa) is not set"
  fi
  # LIFT's engine arch (RV32_Arch_Model itself) through lift_run on riscv-tests: the table's verdicts, steps and
  # minstret, the same commit log as engine:fast, and arch against fast step by step
  if [[ -n "${RISCV_TESTS:-}" && -d "${RISCV_TESTS:-}" ]]; then
    run_test lift_engine_riscv_tests '^PASS engine_riscv_tests: ' env NATROOT="$LIFT_NATROOT" \
      bash "$SR/tests/engine_riscv_tests.sh" "$OUT/out_lift_engine_rvt"
  else
    record lift_engine_riscv_tests SKIP 0 "RISCV_TESTS (riscv-tests' build/isa) is not set"
  fi
  # LIFT route 1's bridge: RV32_Arch_Model equal to the Sail model on ClassI, kernel-only, under its axiom gate
  run_test lift_bridge '^PASS bridge_test: .*gate lines with only propext' bash "$SR/tests/bridge_test.sh" \
    "$OUT/out_lift_bridge"
  # the base lemmas of a commit-level certificate's bit-vector model (M3c): lake builds LIFT.CertBVAudit
  run_test lift_commit_cert '^PASS commit_cert_test: .*gate lines with only propext' \
    bash "$SR/tests/commit_cert_test.sh" "$OUT/out_lift_commit_cert"
  if [[ -n "${SAIL_ROOT:-}" && -n "${SAIL_RISCV:-}" ]]; then
    run_test lift_sail_regen '^PASS check_intake: .*byte for byte' env STRICT=1 \
      bash "$SR/Sail/intake/check_intake.sh" "$OUT/out_lift_regen"
  else
    record lift_sail_regen SKIP 0 "SAIL_ROOT and SAIL_RISCV (the Sail toolchain) are not set"
  fi
  # LIFT G5c stage 1, RV64IMAC: Sail's RV64 Lean model, its axiom gate lines and lift_oracle64 built by lake, the
  # oracle's self-test; the oracle on RV64 riscv-tests against tests/oracle_riscv_tests_rv64.tsv; the model
  # regenerated byte for byte (Sail/intake/check_intake.sh --profile rv64imac)
  run_test lift_rv64_sail_oracle '^PASS lift_oracle64_selftest' bash "$SR/tests/rv64_sail_oracle_test.sh"
  if [[ -n "${RISCV_TESTS:-}" && -d "${RISCV_TESTS:-}" ]]; then
    run_test lift_rv64_sail_riscv_tests '^PASS rv64_oracle_riscv_tests: ' bash "$SR/tests/rv64_oracle_riscv_tests.sh" \
      "$OUT/out_lift_rv64_rvt"
  else
    record lift_rv64_sail_riscv_tests SKIP 0 "RISCV_TESTS (riscv-tests' build/isa) is not set"
  fi
  if [[ -n "${SAIL_ROOT:-}" && -n "${SAIL_RISCV:-}" ]]; then
    run_test lift_rv64_sail_regen '^PASS check_intake: .*byte for byte' env STRICT=1 \
      bash "$SR/Sail/intake/check_intake.sh" "$OUT/out_lift_rv64_regen" --profile rv64imac
  else
    record lift_rv64_sail_regen SKIP 0 "SAIL_ROOT and SAIL_RISCV (the Sail toolchain) are not set"
  fi
  # LIFT G5c stage 1, RV64IMAC: the bridge (the reading of Sail's RV64 execute, the per-instruction theorems and their
  # gate lines, the generated terms byte for byte), and lift_run64 on RV64 riscv-tests against Sail (verdicts, steps,
  # minstret; commit logs against sail_riscv_sim's with SAIL_SIM)
  run_test lift_rv64_bridge '^PASS rv64_bridge_test: .*gate lines with only propext' \
    bash "$SR/tests/rv64_bridge_test.sh" "$OUT/out_lift_rv64_bridge"
  # the RV64 decoder (hand-written) against Sail's on 2.9 million decodes
  run_test lift_rv64_decode '^PASS rv64_decode_test: ' bash "$SR/tests/rv64_decode_test.sh" "$OUT/out_lift_rv64_decode"
  if [[ -n "${RISCV_TESTS:-}" && -d "${RISCV_TESTS:-}" ]]; then
    run_test lift_rv64_riscv_tests '^PASS rv64_riscv_tests: ' env NATROOT="$OUT/natroot_lift64" \
      bash "$SR/tests/rv64_riscv_tests.sh" "$OUT/out_lift_rv64_rvt"
    # the same on the six RV64 engines other than lift_run64's default (fast): verdicts, steps, minstret, and with
    # SAIL_SIM each engine's commit log against sail_riscv_sim's
    run_test lift_rv64_engine_riscv_tests '^PASS rv64_riscv_tests: 6 engines' env NATROOT="$OUT/natroot_lift64" \
      ENGINES="arch generated fast+cache generated+cache fast+block generated+block" \
      bash "$SR/tests/rv64_riscv_tests.sh" "$OUT/out_lift_rv64_engine_rvt"
  else
    record lift_rv64_riscv_tests SKIP 0 "RISCV_TESTS (riscv-tests' build/isa) is not set"
    record lift_rv64_engine_riscv_tests SKIP 0 "RISCV_TESTS (riscv-tests' build/isa) is not set"
  fi
  if [[ -n "${CENSUS_ROWS:-}" && -n "${STAGE0:-}" ]]; then
    census_traces() {
      local nr="$NATROOT" bad=0 n=0
      (cd "$L" && OPT=-O2 ROOT="$nr" bash Futamura_Projection_Scripts/build-opt.sh \
        Futamura_Projection_Scripts/cert_trace.lean) || return 1
      for d in "$CENSUS_ROWS"/*/rows/*; do
        local r; r=$(basename "$d")
        local cert; cert=$(ls "$d"/lean/*.dcert)
        for rt in ir vc; do
          [[ -f "$STAGE0/out_${r}_${rt}_32.txt" ]] || continue
          n=$((n + 1))
          bash -c "ulimit -s unlimited; '$nr/nat/cert_trace' '$cert' 32 '$d/stim.txt' edges:third route:$rt" \
            > "$OUT/census_${r}_$rt.txt" 2>&1
          if cmp -s <(grep '^STEP' "$OUT/census_${r}_$rt.txt") <(grep '^STEP' "$STAGE0/out_${r}_${rt}_32.txt"); then
            echo "same $r $rt"
          else echo "DIFFERS $r $rt"; bad=$((bad + 1)); fi
        done
      done
      echo "census traces: $n compared, $bad differ"
      [[ $n -gt 0 && $bad -eq 0 ]]
    }
    run_test census_traces 'census traces: [1-9][0-9]* compared, 0 differ' census_traces
  else
    record census_traces SKIP 0 "CENSUS_ROWS and STAGE0 are not set"
  fi
  run_test opcorpus_native '^PASS opcorpus_test' env OUT="$OUT/out_opcorpus_native" NATROOT="$NATROOT" NATIVE=1 \
    PERDESIGN=1 ENGINE_CHECK=0 bash "$SCRIPT_DIR/opcorpus_test.sh"
  if ! command -v verilator > /dev/null; then
    record vref_test SKIP 0 "verilator is not on PATH"
  elif [[ ! -x "$LHD" ]]; then
    record vref_test SKIP 0 "no lhd at $LHD"
  else
    run_test vref_test '^PASS vref_test' env LHD="$LHD" OUT="$OUT/out_vref" NATROOT="$NATROOT" PERDESIGN=1 \
      bash "$SCRIPT_DIR/vref_test.sh"
  fi
  # the legacy route on its three signature benchmarks; the script's last line says PASS, FAIL,
  # or SKIP when something it needs (the census row, verilator) is missing. The note of a PASS
  # is VX_core's build and run times (seconds)
  if ! selected legacy_sig; then
    record legacy_sig SKIP 0 "not in ONLY"
  elif [[ ! -x "$LHD" ]]; then
    record legacy_sig SKIP 0 "no lhd at $LHD"
  else
    t0=$SECONDS
    env LHD="$LHD" OUT="$OUT/out_legacy_sig" NATROOT="$NATROOT" CENSUS_ROWS="${CENSUS_ROWS:-}" \
      bash "$SCRIPT_DIR/legacy_sig_test.sh" > "$OUT/legacy_sig.log" 2>&1
    rc=$?; last=$(tail -1 "$OUT/legacy_sig.log")
    if [[ $rc -eq 0 && "$last" == "PASS legacy_sig_test:"* ]]; then
      record legacy_sig PASS $((SECONDS - t0)) "$(grep -m1 '^time VX_core ' "$OUT/legacy_sig.log" | cut -c6-)"
    elif [[ $rc -eq 0 && "$last" == "SKIP legacy_sig_test:"* ]]; then
      record legacy_sig SKIP $((SECONDS - t0)) "${last#SKIP legacy_sig_test: }; log $OUT/legacy_sig.log"
    else
      record legacy_sig FAIL $((SECONDS - t0)) "exit $rc: $(grep -m1 '^FAIL' "$OUT/legacy_sig.log" | cut -c1-120); log $OUT/legacy_sig.log"
    fi
  fi
  # the exporter's C++ unit tests of the memory depth, and the real scanner's multi-domain
  # certificates in Lean: both run design_scan_test
  if [[ ! -x "$DESIGN_SCAN_TEST" ]]; then
    for t in exporter_depth scanner_dcert; do
      record "$t" SKIP 0 "no design_scan_test at $DESIGN_SCAN_TEST (bazel build //pass/lean:design_scan_test)"
    done
  else
    # every test the filter names passed, at least one ran, none skipped
    exporter_depth() {
      mkdir -p "$OUT/out_depth" && (cd "$OUT/out_depth" && "$DESIGN_SCAN_TEST" --gtest_filter='DesignScanMemoryDepth.*') \
        && ! grep -q '^\[  SKIPPED \]' "$OUT/exporter_depth.log"
    }
    run_test exporter_depth '^\[  PASSED  \] [1-9][0-9]* tests?\.' exporter_depth
    run_test scanner_dcert '^PASS scanner_dcert_test' env DESIGN_SCAN_TEST="$DESIGN_SCAN_TEST" OUT="$OUT/out_scanner_dcert" \
      bash "$SCRIPT_DIR/scanner_dcert_test.sh"
  fi
  # the exporter's oracles, one at a time (each builds what it loads; see oracle_lean.sh there): a
  # script passes when it exits 0 with its `PASS:` line; the note names every one that did not
  if ! selected exporter_oracles; then
    record exporter_oracles SKIP 0 "not in ONLY"
  elif ! command -v iverilog > /dev/null || ! command -v vvp > /dev/null; then
    record exporter_oracles SKIP 0 "iverilog/vvp are not on PATH"
  elif [[ ! -x "$LHD" ]]; then
    record exporter_oracles SKIP 0 "no lhd at $LHD"
  elif [[ ! -x "$DESIGN_SCAN_TEST" ]]; then
    record exporter_oracles SKIP 0 "no design_scan_test at $DESIGN_SCAN_TEST (bazel build //pass/lean:design_scan_test)"
  else
    od="$OUT/out_oracles"; mkdir -p "$od"; : > "$OUT/exporter_oracles.log"
    t0=$SECONDS; bad=(); k=0
    for s in "$ROOT"/pass/lean/Exporter/Frontend/scripts/*_oracle.sh; do
      o=$(basename "$s" .sh); k=$((k + 1)); t1=$SECONDS
      if env LHD="$LHD" TEST_BIN="$DESIGN_SCAN_TEST" OUT="$od/$o" bash "$s" > "$od/$o.log" 2>&1 \
           && grep -q 'PASS: ' "$od/$o.log"; then r=PASS; else r=FAIL; bad+=("$o"); fi
      echo "$r $o ($((SECONDS - t1)) s; log $od/$o.log)" >> "$OUT/exporter_oracles.log"
    done
    if [[ $k -gt 0 && ${#bad[@]} -eq 0 ]]; then
      record exporter_oracles PASS $((SECONDS - t0)) "$k scripts"
    else
      record exporter_oracles FAIL $((SECONDS - t0)) "${#bad[@]} of $k failed: ${bad[*]}; log $OUT/exporter_oracles.log"
    fi
  fi
fi

finish
