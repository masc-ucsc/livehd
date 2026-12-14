#!/usr/bin/env python3
"""Tests for the `proof` gate -- the LAST gate, and the one that must never
retract an earlier one.

Two layers, because the hazards live in different places:

  * `extract_proof_gate` is a pure function and is tested as one.  The property
    that matters most is negative: on every failure path the executable gates
    (`cert`..`agree`) come out byte-identical to what they were.  The reason the
    proof runs in its own process at all is that a failed proof in the sim
    probe's process puts `error:` in that log and a nonzero exit on that run,
    both of which `extract_gates` reads as `clean_exit = False` -- turning a
    design that genuinely passed into a `typecheck` failure.
  * `audit_axioms` / `d3_proof_gate` are Lean commands, so they are tested by
    running Lean.  A gate that cannot fail is not a gate: `sorryAx` and
    `native_decide`'s `ofReduceBool` must both be REFUSED, and the marker must
    not be printed when they are.

The Lean cases import Mathlib (~6.9 GB each) and run serially, one at a time.

Run: python3 pass/lean/Translation_Validation/tests/d3_proof_test.py
"""

import importlib.util
import os
import pathlib
import re
import subprocess
import sys
import tempfile
import time

HERE = pathlib.Path(__file__).resolve().parent
# <ROOT>/pass/lean/Translation_Validation/tests/<this file>: four levels down.
ROOT = HERE.parents[3]
# The drivers under test sit beside this directory, in scripts/.
SCRIPTS = HERE.parent / "scripts"
SWEEP = SCRIPTS / "d3_sweep.py"
LEAN_DIR = ROOT / "formal/lean"
# THE FIXTURE CERTIFICATE IS AN EXPLICIT INPUT.
#
# The pinned test hardcoded a path into ANOTHER checkout
# (`/soe/.../livehd-new/generated/vc_sweep2/lean/tima_adder_Lgraph.lean`). That
# is a private absolute default of the kind the D3 install removed everywhere
# else, and it is also a PRE-CLOCK certificate: master's reifier emits
# `d3_fast : ClockEdges → RuntimeInput → RuntimeState → RuntimeResult`, so the
# old fixture fails to typecheck against the current library with exactly that
# arity mismatch.
#
# The path and the module name are inputs now. The default is a tracked,
# post-clock certificate in tests/fixtures/, which the three D3 controls that
# need a real certificate share. The string-matching cases below keep their own
# literal module name -- they parse gate lines and never touch Lean -- so only
# the real-Lean legs depend on this, and they SKIP, reported as skips rather
# than passes, when the certificate is absent.
CERT = pathlib.Path(os.environ.get(
    "D3_PROOF_TEST_CERT",
    str(ROOT / "pass/lean/Translation_Validation/tests/fixtures/d3_proof_test/tiny_sync_ram_Lgraph.lean")))
CERT_MODULE = os.environ.get("D3_PROOF_TEST_MODULE", "tiny_sync_ram")
# The reifier the end-to-end leg builds its probe with. `legacy` is
# `make_proof_probe`'s default and is what the pinned test used, but
# `prove_reified` does not close the flop update on a stateful design -- it
# leaves `sorryAx` on a `flopNextV` goal, which the axiom gate then correctly
# refuses (PORT_LEDGER_D3_D4_FP.md 28.6). The default fixture here has a flop
# and a memory ON PURPOSE, because post-D2 transport is what needs covering, so
# this leg uses the reifier that proves it. The ASSERTION is unchanged: the
# probe must exit 0 with exactly one marker and only the allowed axioms.
CERT_REIFIER = os.environ.get("D3_PROOF_TEST_REIFIER", "named")

spec = importlib.util.spec_from_file_location("d3_sweep", SWEEP)
sweep = importlib.util.module_from_spec(spec)
spec.loader.exec_module(sweep)

GOOD = "D3GATE proof=1 thm=d3_fast.correct axioms=[propext, Classical.choice, Quot.sound]"

# Every executable gate passing: the state a proof failure must leave alone.
def agree_row():
    r = {g: 1 for g in sweep.GATES if g != "proof"}
    r["proof"] = "na"
    r["detail"] = ""
    return r


def main() -> int:
    fails, skipped = [], []
    # <ROOT>/temp is ignored, so a fresh clone does not have it; mkdtemp
    # does not create parents.
    (ROOT / "temp").mkdir(exist_ok=True)
    tmp = pathlib.Path(tempfile.mkdtemp(prefix="d3_proof_test_", dir=str(ROOT / "temp")))
    t0 = time.time()

    def skip(name, why):
        print(f"skip {name:<34} {why}")
        skipped.append(name)

    def check(name, cond, note, detail=""):
        if cond:
            print(f"ok   {name:<34} {note}")
        else:
            print(f"FAIL {name:<34} {note}")
            if detail:
                print(f"     {detail[:500]}")
            fails.append(name)

    # ---- segmented-proof probe text -------------------------------------
    # Pure text, so it is checked here rather than by running Lean.  The hazard
    # is placement: the option must reach the command it affects and NOTHING
    # else.  If it leaked into the sim probe, the executable stage would compile
    # a different artifact than the one it is credited for.
    _c = tmp / "segtext_Lgraph.lean"
    _c.write_text("import LeanSemanticPrimitives.Compiler.CompileDesign\n"
                  "open Compiler\n"
                  "def segtext_designCert : DesignCert := default\n", encoding="utf-8")
    pr16 = sweep.make_proof_probe(_c, "segtext", reifier="named", segment=16)
    pr0  = sweep.make_proof_probe(_c, "segtext", reifier="named", segment=0)
    sim  = sweep.make_probe(_c, "segtext", 32, reifier="named",
                            phase_file=str(tmp / "segtext.phase"))
    # CHUNKED: the sim and proof probes must emit the SAME function. A proof
    # of a model built at a different chunk size proves something other than
    # what ran, and nothing downstream would notice.
    _ksim = sweep.make_probe(_c, "segtext", 32, reifier="chunked",
                             phase_file=str(tmp / "k.phase"), chunk_size=16)
    _kprf = sweep.make_proof_probe(_c, "segtext", reifier="chunked", chunk_size=16,
                                  phase_file=str(tmp / "kp.phase"))
    check("chunk_sim_carries_size",
          "as d3_fast size 16" in _ksim,
          "the chunked sim probe emits the model at the requested size")
    check("chunk_proof_emits_same_model",
          "reify_design_chunked segtext_designCert as d3_fast size 16" in _kprf
          and "prove_reified_chunked segtext_designCert as d3_fast size 16" in _kprf,
          "and the proof probe emits AND proves that same model at that size")
    check("chunk_proof_gate_last",
          _kprf.rstrip().endswith("d3_proof_gate d3_fast.correct"),
          "with the gate still the last command")
    check("chunk_size_in_resume_key",
          sweep.run_config(type("A", (), {
              "manifest": "", "samples": 1, "timeout": 9, "native": False,
              "tier": "", "proof_segment_size": 0, "phase_split": False,
              "phase_only": "", "chunk_size": 16})(), "d")["chunk_size"] == 16,
          "and the size is in the resume key, so two sizes cannot merge")
    for _lbl, _extra in (("size_without_chunked", ["--chunk-size", "16", "--reifier", "named"]),
                         # explicit 32 is still SUPPLIED, even though it equals
                         # the effective default; a value test would miss this.
                         ("explicit_default_without_chunked",
                          ["--chunk-size", "32", "--reifier", "named"]),
                         ("size_zero", ["--chunk-size", "0", "--reifier", "chunked"]),
                         ("segment_with_chunked",
                          ["--chunk-size", "16", "--reifier", "chunked",
                           "--proof-segment-size", "8", "--prove"])):
        _q = subprocess.run(
            [sys.executable, str(SWEEP), "--certs", str(tmp), "--out",
             str(tmp / f"k_{_lbl}.tsv"), "--only", "^nothing$"] + _extra,
            capture_output=True, text=True)
        check(f"chunk_cli_refuses_{_lbl}",
              _q.returncode == 2 and not (tmp / f"k_{_lbl}.tsv").exists(),
              f"{' '.join(_extra)} exits 2 and writes nothing",
              f"rc={_q.returncode} err={_q.stderr.strip()[:160]}")

    # The residual must be bound ONCE and the report must receive that binding.
    # Mentioning `d3_residual` a second time would not establish that the report
    # gets the value the `residual_ready` marker forced -- that holds only if the
    # compiler shares the top-level constant, which is an implementation detail,
    # not something the probe may assume. If this regresses, `residual_ready`
    # silently stops meaning "compileDesign is behind us".
    _simn = sweep.make_probe(_c, "segtext", 32, reifier="named",
                             phase_file=str(tmp / "segtext2.phase"))
    _after = _simn[_simn.index("let R := d3_residual") + len("let R := d3_residual"):]
    # ADAPTED SPELLING, SAME ASSERTION. The pinned check looked for the literal
    # `d3_fast R 32`. Master's probe is clock-aware and passes the edge vector
    # first, so the call now reads
    #   `Compiler.D3.report "<m>" <m>_designCert (d3_fast (Compiler.allEdges
    #    <m>_designCert)) R 32`
    # The property being tested is unchanged and is still both halves: the
    # residual is mentioned exactly once after its `let`, AND the report
    # receives THAT binding -- `R` as the argument that follows the model, not
    # a second `d3_residual`.
    _report_call = re.search(r"Compiler\.D3\.report\b.*", _simn)
    check("residual_bound_once_before_report",
          _after.count("d3_residual") == 0
          and _report_call is not None
          and re.search(r"\bR\s+32\b", _report_call.group(0)) is not None,
          "the residual is let-bound once and the report receives that binding",
          f"after-let occurrences={_after.count('d3_residual')}; "
          f"report call={(_report_call.group(0) if _report_call else '<absent>')[:140]}")

    check("seg_option_in_proof_probe", "set_option d3.segment 16" in pr16,
          "the proof probe carries `set_option d3.segment 16`")
    check("seg_option_before_the_command",
          "set_option d3.segment 16" in pr16
          and pr16.index("set_option d3.segment 16") < pr16.index("prove_reified_incr"),
          "and it precedes `prove_reified_incr`, which is what reads it")
    check("seg_option_after_cert_body",
          "set_option d3.segment 16" in pr16
          and pr16.index("set_option d3.segment 16") > pr16.index("segtext_designCert"),
          "and follows the imports and the certificate body")
    check("seg_zero_emits_nothing", "d3.segment" not in pr0,
          "size 0 emits no option at all, so the default probe is unchanged")
    check("seg_option_never_in_sim_probe", "d3.segment" not in sim,
          "the SIM probe never carries it -- segmentation is how the walk is PROVED")
    check("seg_gate_still_last",
          pr16.rstrip().endswith("d3_proof_gate d3_fast.correct"),
          "and the gate is still the last command in the proof probe")
    _legacy_refused = False
    try:
        sweep.make_proof_probe(_c, "segtext", reifier="legacy", segment=16)
    except ValueError:
        _legacy_refused = True
    check("seg_refused_for_legacy_reifier", _legacy_refused,
          "a legacy probe with a segment size raises rather than dropping it")

    # The option only affects the PROOF stage, so the CLI must refuse every way
    # of asking for it without one, rather than accepting it and doing nothing.
    for _label, _extra in (("no_prove", ["--reifier", "named"]),
                           ("legacy_reifier", ["--prove"]),
                           ("negative", ["--reifier", "named", "--prove"])):
        _size = "-1" if _label == "negative" else "16"
        _p = subprocess.run(
            [sys.executable, str(SWEEP), "--certs", str(tmp), "--out",
             str(tmp / f"refuse_{_label}.tsv"), "--only", "^nothing$",
             "--proof-segment-size", _size] + _extra,
            capture_output=True, text=True)
        check(f"seg_cli_refuses_{_label}",
              _p.returncode == 2 and not (tmp / f"refuse_{_label}.tsv").exists(),
              f"--proof-segment-size {_size} with {' '.join(_extra)} exits 2 and writes nothing",
              f"rc={_p.returncode} err={_p.stderr.strip()[:200]}")

    class _A:
        manifest = ""
        samples = 32
        timeout = 900
        native = False
        tier = ""
        proof_segment_size = 16
    check("seg_in_resume_key",
          sweep.run_config(_A(), "d")["proof_segment_size"] == 16
          and sweep.run_config(_A(), "d") != (lambda a: (setattr(a, "proof_segment_size", 0),
                                                         sweep.run_config(a, "d"))[1])(_A()),
          "and a segmented run cannot resume into or merge with a monolithic one")

    EXEC_GATES = [g for g in sweep.GATES if g != "proof"]

    def intact(r, label):
        """The executable gates survived whatever the proof did."""
        check(f"prior_gates_intact_{label}",
              all(r[g] == 1 for g in EXEC_GATES),
              f"cert..agree all still 1 after {label}",
              str({g: r[g] for g in EXEC_GATES}))

    try:
        # ---- 1. not attempted stays `na`, which is not a failure --------------
        r = agree_row(); sweep.extract_proof_gate(r, "", None, expect_module="tima_adder")
        check("not_attempted_is_na", r["proof"] == "na",
              "no proof probe ran, so proof is `na` -- an unattempted gate is "
              f"neither passed nor failed (got {r['proof']!r})")
        intact(r, "no_attempt")

        # A design that never reached `agree` has nothing worth proving about,
        # so the gate is `na` rather than 0 even though a probe could have run.
        r2 = agree_row(); r2["agree"] = 0
        sweep.extract_proof_gate(r2, GOOD, 0, expect_module="tima_adder")
        check("no_agree_is_na", r2["proof"] == "na",
              f"a design that did not reach agree gets `na` (got {r2['proof']!r})")

        # ---- 2. the success path ---------------------------------------------
        r = agree_row(); sweep.extract_proof_gate(r, GOOD, 0, expect_module="tima_adder")
        check("success_credits_proof", r["proof"] == "1",
              f"marker present once and rc 0 credits proof=1 (got {r['proof']!r})")
        intact(r, "success")

        # ---- 3. every failure path, and NONE of them touches an earlier gate --
        cases = [
            ("missing_marker", "", 0),
            ("nonzero_exit", GOOD, 1),
            ("nonzero_exit_with_marker", GOOD + "\nerror: something later broke", 1),
            ("duplicate_marker", GOOD + "\n" + GOOD, 0),
            ("wrong_theorem", "D3GATE proof=1 thm=other.thm axioms=[propext]", 0),
            # A PREFIX of the right name. The earlier check was `startswith`,
            # so this was credited as a pass for a theorem nobody asked for.
            ("prefix_theorem", "D3GATE proof=1 thm=d3_fast.wrong axioms=[propext]", 0),
            ("proof_timeout", "", 124),
        ]
        for label, out, rc in cases:
            r = agree_row()
            sweep.extract_proof_gate(r, out, rc, expect_module="tima_adder")
            check(f"failure_{label}", r["proof"] == "0",
                  f"{label} gives proof=0 (got {r['proof']!r})")
            intact(r, label)

        # The duplicate case deserves its own statement: two markers means the
        # log describes more than one proof, and crediting the first would be
        # choosing which one to believe.
        r = agree_row(); sweep.extract_proof_gate(r, GOOD + "\n" + GOOD, 0)
        check("duplicate_marker_not_credited", r["proof"] == "0"
              and "2 proof markers" in r["detail"],
              "a duplicated marker is refused and says why", r["detail"])

        r = agree_row()
        sweep.extract_proof_gate(r, "", 124, expect_module="tima_adder")
        check("timeout_names_the_stage", r["proof"] == "0"
              and "proof stage timed out" in r["detail"]
              and r.get("run_status") is None,
              "a proof-stage timeout is proof=0 and does NOT set run_status: a "
              "nonterminal row would make d3_join drop the executable result "
              "from the denominator over an optional gate", r["detail"])

        r = agree_row()
        sweep.extract_proof_gate(r, GOOD, 0, expect_module="tima_adder", oom=True)
        check("proof_oom_keeps_executable_gates", r["proof"] == "0"
              and "memory.max" in r["detail"],
              "a proof-stage OOM is proof=0 with the cause named", r["detail"])
        intact(r, "proof_oom")

        # ---- 3a. a sampled kill that lands on the PROOF stage -----------------
        # The gap: the sampled hard-kill branch is gated on the SIM stage's rc,
        # so a kill during the proof subprocess left rc == 0 and only proof_rc
        # nonzero -- the probe was physically SIGKILLed by the budget and the row
        # said `proof=0`, as if the proof had merely not worked out.
        r = agree_row()
        sweep.extract_proof_gate(r, "", -9, expect_module="tima_adder",
                                 sampled_kill_kb=8800000)
        check("proof_sampled_kill_is_a_resource_outcome",
              r["proof"] == "0" and "sampled aggregate hard limit" in r["detail"]
              and "8800000" in r["detail"] and "LOWER BOUND" in r["detail"],
              "a sampled kill on the proof stage says so, quotes the killed_at "
              "figure, and marks it a lower bound", r["detail"])
        check("proof_sampled_kill_says_nothing_was_decided",
              "never decided" in r["detail"],
              "and states the theorem was never decided -- a resource outcome is "
              "not evidence about the theorem")
        intact(r, "proof_sampled_kill")

        # Kernel precedence: when both could be read as applying, the exact
        # verdict wins and the sampled one is not reported.
        r = agree_row()
        sweep.extract_proof_gate(r, "", -9, expect_module="tima_adder",
                                 oom=True, sampled_kill_kb=8800000)
        check("kernel_oom_outranks_sampled_on_the_proof_stage",
              r["proof"] == "0" and "memory.max" in r["detail"]
              and "sampled aggregate hard limit" not in r["detail"],
              "an oom_kill event outranks the sampled guard", r["detail"])
        intact(r, "proof_oom_over_sampled")

        # ---- 3a2. refused-before-launch is NOT ATTEMPTED, not failed ----------
        # The race: the hard monitor sets _RSS_KILL, reaps, and RETURNS. Trip it
        # between the sim stage exiting and the proof stage being registered and
        # `_reap_all` finds nothing, no monitor remains, and the proof would
        # launch unguarded -- then exit 0, so nothing downstream would notice.
        r = agree_row()
        sweep.extract_proof_gate(r, "", None, expect_module="tima_adder",
                                 refused="the aggregate RSS hard limit was reached "
                                         "before the proof stage could launch")
        check("refused_launch_is_na_not_zero",
              r["proof"] == "na" and "not attempted" in r["detail"]
              and "hard limit" in r["detail"],
              "a proof that never launched is `na` with the reason, not `0`: "
              "`0` would read as the theorem being in doubt when it is simply "
              "unexamined", r["detail"])
        intact(r, "refused_launch")

        # ---- 3b. the schema carries the proof stage's own figures -------------
        for c in ("sim_max_rss_kb", "sim_user_s", "sim_sys_s", "sim_wall_s",
                  "proof_max_rss_kb", "proof_max_rss_source",
                  "proof_user_s", "proof_sys_s", "proof_wall_s"):
            check(f"schema_has_{c}", c in sweep.RESULT_COLS,
                  f"{c} is part of RESULT_COLS, so merge and resume see it")
        # Every stage-scoped column is named for its stage, and the generic ones
        # are whole-target. The bug this pins: `wall_s` spanned both stages while
        # `user_s`/`sys_s` were silently sim-only.
        check("no_generic_column_is_stage_scoped",
              all(c.startswith(("sim_", "proof_")) for c in sweep.STAGE_COLS)
              and not any(c.startswith(("sim_", "proof_"))
                          for c in ("max_rss_kb", "user_s", "sys_s", "wall_s")),
              f"the {len(sweep.STAGE_COLS)} stage columns are all prefixed, and the "
              f"generic four are whole-target")
        check("schema_has_stage_provenance",
              sweep.SRC_TIME_STAGES in ("time-max-rss-max-of-stages",)
              and sweep.SRC_TIME != sweep.SRC_TIME_STAGES,
              "a two-stage max_rss_kb is labelled distinctly from a one-process peak")

        # ---- 3c. the reifier mode drives BOTH stages from one setting ---------
        # The hazard this pins: if the executable probe and the proof probe could
        # pick different reifiers, the row would credit a theorem about a
        # function other than the one that ran.
        #
        # These checks never run Lean, but make_probe/make_proof_probe READ the
        # certificate to splice its body into the probe, so they need the fixture
        # too. Unguarded, a checkout without it crashed here with
        # FileNotFoundError, before the CERT-independent Lean refusal checks in
        # section 4 could run -- the opposite of the SKIP contract above.
        mode_checks = ([f"mode_{m}_{k}" for m in ("legacy", "named")
                        for k in ("sim_stage", "proof_stage", "stages_agree")]
                       + ["marker_theorem_is_exact"])
        if not CERT.is_file():
            for name in mode_checks:
                skip(name, f"no fixture certificate at {CERT} (set D3_PROOF_TEST_CERT)")
        for mode, simtok, provetok in ((("legacy", "reify_design ", "prove_reified "),
                                        ("named", "reify_design_named ",
                                         "prove_reified_incr "))
                                       if CERT.is_file() else ()):
            simp = sweep.make_probe(CERT, "tima_adder", 32, reifier=mode,
                                    phase_file=str(tmp / f"{mode}.phase"))
            prvp = sweep.make_proof_probe(CERT, "tima_adder", reifier=mode)
            check(f"mode_{mode}_sim_stage",
                  simtok in simp and (mode == "legacy") == ("reify_design_named" not in simp),
                  f"the {mode} executable probe uses {simtok.strip()}")
            check(f"mode_{mode}_proof_stage",
                  provetok in prvp,
                  f"and the {mode} proof probe uses {provetok.strip()}")
            # the model each stage emits must be the SAME reifier
            sim_named = "reify_design_named" in simp
            prv_named = "reify_design_named" in prvp
            check(f"mode_{mode}_stages_agree", sim_named == prv_named,
                  f"and both stages emit the same model kind "
                  f"(sim named={sim_named}, proof named={prv_named})")
        # the marker the runner credits names exactly the generated theorem
        if CERT.is_file():
          check("marker_theorem_is_exact",
                sweep.PROOF_THEOREM == "d3_fast.correct"
                and "d3_proof_gate d3_fast.correct" in
                    sweep.make_proof_probe(CERT, "tima_adder", reifier="named"),
                "the gate in the named proof probe names exactly the theorem the "
                "runner credits")

        # Both reifiers must report in the SAME line shape, or the gate parser
        # reads a named run as "the reifier never ran" and zeroes compile/reify.
        # That is exactly what the first guarded named run did.
        import re as _re
        _pat = r"^reify_design(?:_named)?: \S+ emitted, \d+ sources, (\d+) bindings$"
        # The probe text comes from the certificate, so these two need the
        # fixture; the regex check after them does not and always runs.
        if not CERT.is_file():
            for mode in ("legacy", "named"):
                skip(f"gate_line_shape_{mode}", "no fixture certificate")
        for mode in (("legacy", "named") if CERT.is_file() else ()):
            probe = sweep.make_probe(CERT, "tima_adder", 32, reifier=mode,
                                    phase_file=str(tmp / f"{mode}.phase"))
            tok = "reify_design_named" if mode == "named" else "reify_design"
            check(f"gate_line_shape_{mode}",
                  _re.search(sweep.PROOF_GATE_RE, "") is None and tok in probe,
                  f"the {mode} probe calls {tok}")
        check("gate_regex_accepts_both",
              _re.match(_pat, "reify_design: x emitted, 3 sources, 4 bindings") is not None
              and _re.match(_pat, "reify_design_named: x emitted, 3 sources, 4 bindings")
                  is not None,
              "and the gate parser accepts either reifier's emitted line")

        # ---- 4. Lean: the audit must REFUSE sorryAx and ofReduceBool ----------
        # Synthetic theorems only, no certificate: these run whether or not the
        # fixture exists. An early return here used to discard them whenever it
        # was absent, which removed the suite's proof that the axiom gate
        # refuses at all. Section 5, which does need the fixture, skips itself.

        env = dict(os.environ)
        env["PATH"] = "/WORKROOT/.elan/bin:" + env.get("PATH", "")
        env["TMPDIR"] = str(tmp)

        def run_lean(name, text, timeout=900):
            f = tmp / f"{name}.lean"
            f.write_text(text, encoding="utf-8")
            p = subprocess.run(["lake", "env", "lean", str(f)], cwd=str(LEAN_DIR),
                               env=env, capture_output=True, text=True, timeout=timeout)
            return p

        head = "import LeanSemanticPrimitives.Compiler.ReifyProof\nopen Compiler\n"
        p = run_lean("sorry_case", head
                     + "theorem bogus : (1:Nat) = 1 := by sorry\n"
                     + "d3_proof_gate bogus\n")
        out = p.stdout + p.stderr
        check("lean_refuses_sorryAx",
              p.returncode != 0 and "DISALLOWED" in out and "sorryAx" in out
              and "D3GATE proof=1" not in out,
              "a sorry-backed theorem is refused AND prints no marker", out[-300:])

        p = run_lean("native_case", head
                     + "theorem bogus2 : (List.range 5).length = 5 := by native_decide\n"
                     + "d3_proof_gate bogus2\n")
        out = p.stdout + p.stderr
        check("lean_refuses_ofReduceBool",
              p.returncode != 0 and "DISALLOWED" in out
              and "D3GATE proof=1" not in out,
              "native_decide's axiom is refused AND prints no marker", out[-300:])

        # ---- 5. Lean: the real design, end to end ----------------------------
        if not CERT.is_file():
            skip("lean_proves_real_design",
                 f"no fixture certificate at {CERT} (set D3_PROOF_TEST_CERT)")
            skip("lean_axioms_are_the_allowed_three", "no fixture certificate")
            skip("runner_credits_the_real_proof", "no fixture certificate")
            hits = []
        else:
            p = run_lean("real_case",
                         sweep.make_proof_probe(CERT, CERT_MODULE,
                                                reifier=CERT_REIFIER))
            out = p.stdout + p.stderr
            hits = re.findall(sweep.PROOF_GATE_RE, out, re.M)
            check("lean_proves_real_design",
                  p.returncode == 0 and len(hits) == 1,
                  f"the generated proof probe for {CERT_MODULE} exits 0 with exactly "
                  f"one marker ({len(hits)})", out[-400:])
        if hits:
            check("lean_axioms_are_the_allowed_three",
                  set(re.findall(r"\w+(?:\.\w+)*", hits[0][1]))
                  <= {"propext", "Classical", "choice", "Classical.choice",
                      "Quot", "sound", "Quot.sound"},
                  f"and depends on nothing outside the allowed set: {hits[0][1]}")
            # The row the runner would write from that log.
            r = agree_row()
            sweep.extract_proof_gate(r, out, p.returncode, expect_module=CERT_MODULE)
            check("runner_credits_the_real_proof", r["proof"] == "1",
                  "and the runner's parser credits proof=1 from it", str(r)[:200])
    finally:
        pass

    print()
    if fails:
        print(f"PROOF-TEST FAILED: {fails}  [{time.time() - t0:.1f}s]")
        return 1
    print(f"PROOF-TEST OK{f' ({len(skipped)} skipped)' if skipped else ''}"
          f"  [{time.time() - t0:.1f}s]")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
