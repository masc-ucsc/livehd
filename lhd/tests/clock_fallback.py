#!/usr/bin/env python3
# This file is distributed under the BSD 3-Clause License. See LICENSE for details.
"""Prove and route one optional and one required bank, including a failed replacement."""

import hashlib
import json
import os
import runpy
import subprocess
import sys
from pathlib import Path
from types import SimpleNamespace

sys.path.insert(0, "lhd/tests")
from clock_fixture import library, placement

root = Path(os.environ["TEST_TMPDIR"])
compiler = Path("lhd/lhd").resolve()
lib, tech, lef = library(root)
source = root / "fill_payload.prp"
sdc = root / "signals.sdc"
sdc.write_text(
    "create_clock -name clk -period 0.24 [get_ports clk]\n"
    "set_input_delay -clock clk 0.04 [get_ports {advance d rst}]\n"
    "set_input_delay -clock clk 0.235 [get_ports valid_in]\n"
    "set_output_delay -clock clk 0.01 [all_outputs]\n"
)
options = [
    f"synth.liberty={lib}",
    f"synth.sdc={sdc}",
    "synth.rcx_rules=",
    f"synth.lef={tech},{lef}",
    "synth.covers=false",
    *placement(),
    "synth.backsynth.calls=10",  # a short search: the winners below depend on single cells
    "synth.clock.gate_min_bits=4",
    "synth.clock.tree.leaf_pull=1",
    "synth.place.grid.density=8",
    "synth.place.pcrs.reset_pipeline=false",
    "synth.dr.hold_max_area_frac=0.8",
]
work = root / "search"
selected = work / "clock_fallback/selected"
optional = "if advance { payload = if valid_in { d } else { 0b? } }"
required = "if advance and valid_in { payload = d }"


def write(condition):
    source.write_text(f"""pub mod top(advance:Bool, clk:Clock, d:U8, rst:Reset, valid_in:Bool) -> (q:U8@[]) {{
  reg payload:U8:[clock_pin=clk, reset_pin=rst, ordering="old"] = 0
  {condition}
  q = payload
}}
""")


def settings(iterations=100):
    return [f"synth.place.iterations={iterations}", *options]


def compare(expect, *args, bits=8, iterations=100):
    proc = subprocess.run(
        [
            compiler,
            "synth",
            "clock-fallback",
            source,
            "--top",
            "top",
            "--workdir",
            work,
            *[item for option in settings(iterations) for item in ("--set", option)],
            *args,
        ],
        cwd=root,
        text=True,
        capture_output=True,
        check=False,
    )
    assert proc.stdout.strip(), proc.stderr
    path = Path(proc.stdout.strip())
    report = json.loads(path.read_text())
    trials = {trial["mode"]: trial for trial in report["trials"]}
    assert proc.returncode == (1 if expect is None else 0), (proc.stderr, report)
    assert report["selected"] == expect, report
    assert trials and all(t.get("proof") == "proven-full" for t in trials.values()), report
    for trial in trials.values():
        if trial["estimated_nets"]:
            assert trial["reject"] == ["rc_estimated_nets"], trial
        else:
            assert len(trial.get("data", [])) == bits, trial
            assert trial["route_verify"] == {"complete": True, "open_nets": 0, "unrouted": 0, "violations": {}}
            assert "verify.json" in trial["sha256"]
    if expect:
        assert selected.resolve() == path.parent / expect
        assert not trials[expect]["reject"]
        for name, sha in trials[expect]["sha256"].items():
            assert hashlib.sha256((selected / name).read_bytes()).hexdigest() == sha
    return trials


if sys.argv[1:] == ["controls"]:
    # The late input can reach a required enable through an inverter. Retain
    # the polarity at D, then try a compound predicate with one PCRS copy.
    work = root / "inverted"
    selected = work / "clock_fallback/selected"
    write(required.replace("and valid_in", "and !valid_in"))
    inverted = compare("short", "--set", "synth.backsynth.replay=off")
    assert inverted["keep"]["control"].endswith(":E")
    assert inverted["short"]["late_loads"] == inverted["short"]["data"]
    assert inverted["short"]["worst_path"][-1].endswith(":D")

    # Reuse placement across a polarity edit. Two output terminals now span
    # separate wire tracks. Their stubs must survive final RC extraction.
    write(required)
    edited = compare("short", "--set", "synth.backsynth.replay=off")
    generation = selected.resolve().parent
    for mode, trial in edited.items():
        result = json.loads((generation / mode / "synth.json").read_text())
        assert "pass.place.seed" in result["recipe"] and not trial["physical_hit"]
        assert trial["placement_seed_reused"]
        assert not trial["estimated_nets"] and trial["sha256"]["route/routed.def"] != inverted[mode]["sha256"]["route/routed.def"]
        proof = json.loads((generation / mode / "proof.json").read_text())
        assert "cache:0" in proof["recipe"][-1]
    repeated = compare("short", "--set", "synth.backsynth.replay=off")
    for mode, trial in repeated.items():
        assert trial["physical_hit"] and trial["sha256"]["route/routed.def"] == edited[mode]["sha256"]["route/routed.def"]
        assert not trial["placement_seed_reused"]
        proof = json.loads((selected.resolve().parent / mode / "proof.json").read_text())
        assert "cache:1" in proof["recipe"][-1]

    work = root / "mixed"
    selected = work / "clock_fallback/selected"
    source.write_text("""pub mod top(advance:Bool, clk:Clock, force_in:Bool, d:U12, rst:Reset, valid_in:Bool) -> (q:U12@[]) {
  reg payload:U12:[clock_pin=clk, reset_pin=rst, ordering="old"] = 0
  if advance and (force_in or !valid_in) { payload = d }
  q = payload
}
""")
    sdc.write_text(
        "create_clock -name clk -period 0.3 [get_ports clk]\n"
        "set_input_delay -clock clk 0.055 [get_ports {advance force_in d rst}]\n"
        "set_input_delay -clock clk 0.245 [get_ports valid_in]\n"
        "set_output_delay -clock clk 0.01 [all_outputs]\n"
    )
    # Two leaves of six registers each: one shared gate may shift their clocks more than the default share of a period. The late
    # input passes more gates here, so the search gets the steps to shorten that path.
    mixed = compare(
        "short",
        *("--set", "synth.backsynth.replay=off", "--set", "synth.backsynth.calls=100"),
        *("--set", "synth.clock.tree.skew_period_fraction=0.2"),
        bits=12,
        iterations=80,
    )
    members = mixed["keep"]["gate_members"]
    assert len(members) == 2 and mixed["keep"]["donor_groups"] == 2
    assert mixed["short"]["late_loads"] == mixed["short"]["data"]
    assert mixed["short"]["restored_checks"] == {pin: [reg + ":D" for reg in regs] for pin, regs in members.items()}
    sys.exit(0)


# The CLI can exit successfully for an inconclusive formal result.
driver = runpy.run_path("lhd/clock_fallback.py")
full_proof = driver["full_proof"]
for verdict, bounded in (("timeout-memory", False), ("proven-full", True), ("refuted-cex", False)):
    try:
        full_proof({"lec": {"verdict": verdict, "bounded": bounded}})
    except ValueError:
        continue
    raise AssertionError((verdict, bounded))
# A reserve in percent follows the critical path delay: the period less the worst slack.
for period, setup, expected in ((400, 100, 3), (4000, 1000, 30), (4000, -1000, 50)):
    assert driver["delay_ps"](driver["delay_option"]("1%"), {"period_ps": period, "setup_ps": setup}) == expected
    assert driver["delay_ps"](driver["delay_option"]("2.5"), {"period_ps": period, "setup_ps": setup}) == 2.5 * expected
for text in ("-1", "-1%", "nan%", "", "ps"):
    try:
        driver["delay_option"](text)
    except ValueError:
        continue
    raise AssertionError(text)
scope = {"verdict": "proven-full", "bounded": False, "trusted_definitions": [], "ignored_memories": []}
for field in ("trusted_definitions", "ignored_memories"):
    for value in (["payload"], None):
        proof = dict(scope)
        if value:
            proof[field] = value
        else:
            del proof[field]
        try:
            full_proof({"lec": proof, "recipe": []})
        except ValueError as error:
            assert "unverified" in str(error)
        else:
            raise AssertionError(proof)
for step in ("pass.lec hierarchical order:top_down defs:2 proven:1 trusted:1 cache:0 semdiff:0", "pass.lec hierarchical order:top_down"):
    try:
        full_proof({"lec": scope, "recipe": [step]})
    except ValueError as error:
        assert "conditional hierarchical proof" in str(error)
    else:
        raise AssertionError(step)

meta = subprocess.check_output([compiler, "describe", "synth", "clock-fallback"], text=True)
assert json.loads(meta)["name"] == "synth clock-fallback"
write(required)
cold = compare("short")
assert list(cold) == ["keep", "short", "ungated"]
assert cold["keep"]["control"] == cold["keep"]["worst_path"][-1]
assert cold["short"]["late"] == "valid_in" and cold["short"]["worst_path"][-1].endswith(":D")
assert cold["short"]["restored_checks"][cold["keep"]["control"]] == cold["short"]["data"]
assert "setup" in cold["keep"]["reject"] and "setup" in cold["ungated"]["reject"]
class DamagedHandoff(driver["Search"]):
    def call(self, folder, label, *args):
        result = super().call(folder, label, *args)
        if self.damage == "replaced" and label == "proof" and folder.name == "short":
            (folder / "proof.json").write_text("{}")
        return result

    def verify_route(self, folder, trial):
        if self.damage == "open" and trial["mode"] == "short":
            # Preserve the net and every named pin, but remove the wires on
            # a non-clock input after the in-memory audit and proof pass.
            path = folder / "route/routed.def"
            prefix, net, rest = path.read_text().partition("\n- d[0] ( PIN d[0] )")
            body, end, suffix = rest.partition(";")
            assert net and end and "+ ROUTED" in body
            path.write_text(prefix + net + body.partition("+ ROUTED")[0] + end + suffix)
        if self.damage == "stale" and trial["mode"] == "ungated":
            # A subsequent trial must not be able to replace the winning proof.
            (self.run / "short/proof.json").write_text("{}")
        if self.damage == "reference" and trial["mode"] == "ungated":
            (self.run / "keep/route/clock_audit.json").write_text("{}")
        if self.damage in ("ref_off/library.txt", "ref_keep/library.txt", "models/library.txt", "choices.json") and trial["mode"] == "ungated":
            (self.run / self.damage).write_text("{}")
        super().verify_route(folder, trial)
        if trial["mode"] == "short":
            if self.damage == "def":
                with (folder / "route/routed.def").open("a") as stream:
                    stream.write("\n")
            if self.damage == "net":
                (folder / "net/unproved.lg").write_text("changed")
            if self.damage == "margin":
                (folder / "pcrs_clock.json").write_text("{}")


args = SimpleNamespace(top="top", source=source, set=settings())
driver["search_options"](compiler, args)
# Both cases start from a published required gate. The optional
# replacement must invalidate it even in the same work directory.
if sys.argv[1:] != ["optional"]:
    first = selected.resolve()
    for _ in range(2):
        warm = compare("short")
        for mode, t in warm.items():
            assert t["physical_hit"] and not cold[mode]["physical_hit"]
            assert not t["placement_seed_reused"] and not cold[mode]["placement_seed_reused"]
            for key in ("setup_ps", "hold_ps", "shift_ps", "worst_path", "reject"):
                assert t[key] == cold[mode][key]
            for file in ("route/routed.def", "route/clock_audit.json", "route/si.json"):
                assert t["sha256"][file] == cold[mode]["sha256"][file]
        assert (first / "route/routed.def").read_bytes() == (selected / "route/routed.def").read_bytes()

    previous = selected.resolve()

    # Swap the two input port names on their existing wires and landings.
    # This passes geometry verification and preserves every clock branch.
    swapped = root / "swapped"
    (swapped / "route").mkdir(parents=True)
    path = swapped / "route/routed.def"
    text = (previous / "route/routed.def").read_text()
    path.write_text(text.replace(" d[0] ", " TEMP ").replace(" d[1] ", " d[0] ").replace(" TEMP ", " d[1] "))
    subprocess.run(
        [compiler, "route", "verify", f"def:{path}", f"lef:{tech}", f"lef:{lef}", "--workdir", "work", "--result-json", "verify.json"],
        cwd=swapped,
        check=True,
        capture_output=True,
    )
    assert json.loads((swapped / "verify.json").read_text())["qor"] == warm["short"]["route_verify"]
    audit = json.loads((previous / "route/clock_audit.json").read_text())
    pins = {name: name + ":K" for name in warm["short"]["clock_drivers"]}
    try:
        driver["routed_nets"](swapped, pins, warm["short"]["clock_drivers"], audit)
    except ValueError as error:
        assert "wrong DEF connections for PIN:d[" in str(error), error
    else:
        raise AssertionError("accepted swapped data inputs")

    for damage in ("open", "def", "net", "stale", "replaced", "reference", "margin"):
        search = DamagedHandoff(compiler, args, selected.parent)
        search.damage = damage
        try:
            search.publish()
        except ValueError as exc:
            expected = "changed before publication" if damage in ("stale", "reference") else "no implementation meets"
            assert expected in str(exc), exc
        else:
            raise AssertionError(f"published {damage} result")
        failed = json.loads((search.run / "selection.json").read_text())
        assert failed["selected"] is None and selected.resolve() == previous
        short = next(t for t in failed["trials"] if t["mode"] == "short")
        assert short["physical_hit"] and short["proof"] == "proven-full"
        if damage == "open":
            assert short["route_verify"]["unrouted"] == 1 and not short["route_verify"]["complete"]
            assert any("failed DEF readback" in reason for reason in short["reject"])
        elif damage in ("def", "net", "replaced", "margin"):
            assert short["route_verify"]["complete"]
            assert any("changed during verification" in reason for reason in short["reject"])

    # With data 100 ps before the clock, a positive setup result after global routing still fails hold: the
    # setup room holds only a part of the delay. The final audit must start SI from the same state as signoff
    # after a repair that kept some rounds and undid one.
    sdc.write_text(sdc.read_text().replace("clk 0.04 ", "clk -0.1 "))
    after_gr = compare(None, "--set", "synth.clock.tree.after_gr=true", "--set", "synth.dr.hold_setup_margin_percent=3.5",
                       "--set", "synth.dr.hold_target_percent=3.5", "--set", "synth.dr.hold_setup_tolerance_percent=0.35")
    assert after_gr["short"]["setup_ps"] > 0 and after_gr["short"]["hold_ps"] < 0
    assert "hold" in after_gr["short"]["reject"] and selected.resolve() == previous
    repair = json.loads((work / "clock_fallback/work/short/synth/synth/route/post_hold.json").read_text())
    assert repair["added_cells"] and {r["kept"] for r in repair["rounds"] if "kept" in r} == {True, False}, repair
    raise SystemExit(0)

write(optional)
tight = compare("bypass")
assert list(tight) == ["keep", "bypass", "ungated"]
assert "arrival" in tight["ungated"]["reject"]
assert not tight["keep"]["physical_hit"] and tight["bypass"]["control"]
previous = selected.resolve()
for damage in ("ref_off/library.txt", "ref_keep/library.txt", "models/library.txt", "choices.json"):
    search = DamagedHandoff(compiler, args, selected.parent)
    search.damage = damage
    try:
        search.publish()
    except ValueError as error:
        assert "changed before publication" in str(error) and damage.split("/")[0] in str(error), error
    else:
        raise AssertionError(f"published with changed {damage}")
    failed = json.loads((search.run / "selection.json").read_text())
    assert failed["selected"] is None and selected.resolve() == previous
    assert all(t["physical_hit"] and t["proof"] == "proven-full" for t in failed["trials"])
late = ["--set", "synth.clock.tree.after_gr=true", "--set", "synth.clock.tree.skew_period_fraction=0.2"]
loose = compare("ungated", *late)
assert loose["ungated"]["control"] is None
assert loose["ungated"]["setup_ps"] > loose["bypass"]["setup_ps"]
previous = selected.resolve()
rejected = compare(None, *late, "--set", "synth.clock.fallback.hold_percent=2000")
assert list(rejected) == list(loose) and all("hold" in t["reject"] and t["physical_hit"] for t in rejected.values())
assert selected.resolve() == previous
# Invert the one-bit validity input. Force rejection even if the new timing closes.
write(optional.replace("if valid_in", "if not valid_in"))
failed = compare(None, *late, "--set", "synth.clock.fallback.hold_percent=2000")
assert not failed["keep"]["physical_hit"]
assert all(t["estimated_nets"] or "hold" in t["reject"] for t in failed.values())
assert selected.resolve() == previous
for name, sha in loose["ungated"]["sha256"].items():
    assert hashlib.sha256((selected / name).read_bytes()).hexdigest() == sha

# Read back the still-published DEF independently of the search's workdirs.
verify = root / "verify.json"
subprocess.run(
    [
        compiler,
        "route",
        "verify",
        "def:" + str(selected / "route/routed.def"),
        "lef:" + str(tech),
        "lef:" + str(lef),
        "--workdir",
        root / "readback",
        "--result-json",
        verify,
    ],
    cwd=root,
    check=True,
    capture_output=True,
)
route = json.loads(verify.read_text())["qor"]
assert route["complete"] and not route["unrouted"] and not route["violations"]
