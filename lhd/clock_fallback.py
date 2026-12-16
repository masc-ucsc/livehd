# This file is distributed under the BSD 3-Clause License. See LICENSE for details.
"""Bounded clock-control search for one self-contained Pyrope register bank."""

import argparse
import fcntl
import hashlib
import json
import math
import os
import re
import shutil
import subprocess
import sys
import tempfile
import time
from pathlib import Path


def require(ok, message):
    if not ok:
        raise ValueError(message)


def read(path):
    return json.loads(path.read_text())


def digest(path):
    sha = hashlib.sha256()
    with path.open("rb") as stream:
        for chunk in iter(lambda: stream.read(1024 * 1024), b""):
            sha.update(chunk)
    return sha.hexdigest()


def finite(value):
    require(type(value) in (int, float) and math.isfinite(value), "missing or nonfinite timing")
    return value


def full_proof(result):
    proof = result["lec"]
    require(proof["verdict"] == "proven-full" and proof["bounded"] is False, f"insufficient proof: {proof['verdict']}")


def far_leaf(folder, trial, minimum):
    """Rank complete leaf nets by the routed placement of driver and ICG."""
    gate = trial["control"].rpartition(":")[0]
    leaves = {}
    for bit, path in trial["clock_drivers"].items():
        driver = path[0].rpartition(":")[0]
        if driver and driver != gate:
            leaves.setdefault(driver, []).append(bit)
    if not leaves:
        return None
    # Only read origins from our own DEF writer. Connectivity comes from
    # the propagated netlist, including changes during routing and repair.
    positions = {}
    component = re.compile(r"^- (\S+) \S+ \+ (?:PLACED|FIXED) \( (-?\d+) (-?\d+) \)")
    for line in (folder / "route/routed.def").read_text().splitlines():
        if line == "END COMPONENTS":
            break
        match = component.match(line)
        if match:
            name, x, y = match.groups()
            require(name not in positions, f"duplicate DEF component {name}")
            positions[name] = (int(x), int(y))
    gx, gy = positions[gate]
    options = []
    for driver, members in leaves.items():
        x, y = positions[driver]
        if len(trial["data"]) - len(members) >= minimum:
            options.append((abs(x - gx) + abs(y - gy), driver, sorted(members)))
    if not options:
        return None
    distance, driver, members = max(options)
    return {"from": trial["mode"], "gate": gate, "driver": driver, "distance_dbu": distance, "bits": members}


def audit_bank(folder, qor, trial):
    """Match a single D per CLK. Never compare extrema of different endpoint sets."""
    route = folder / "route"
    place = qor["place"]
    rc = place["route"]
    require(rc["complete"] and rc["rc_extracted_nets"] > 0 and not place["untied_loads"], "incomplete route")
    for key in ("unrouted", "findings", "rc_estimated_nets", "rc_unrouted_estimated_nets", "rc_fallback"):
        require(not rc[key], key)
    # With a route handoff place.legal describes the provisional frame. Routing owns site assignment.
    stats = read(route / "stats.json")
    for key in ("verify_cell_off_site", "verify_cell_overlap", "verify_open_nets", "verify_short"):
        require(stats[key] == 0, key)
    for key, value in stats.items():
        if key.startswith("verify_"):
            require(value == 0, key)
    audit = read(route / "clock_audit.json")
    require(audit["schema_version"] == 1 and audit["hold_computed"], "incomplete hold analysis")
    for key in [
        "unsupported",
        "unclocked_flops",
        "unclocked_endpoints",
        "untimed_cells",
        "unmapped_nodes",
        "opaque_cells",
        "unresolved_sinks",
        "undriven_sinks",
        "multiple_driver_sinks",
        "slew_violations",
        "capacitance_violations",
        "fanout_violations",
        "unsupported_clock_phase",
        "unchecked_clock_gate",
        "incomplete_inputs",
        "missing_pulse_checks",
        "pulse_violations",
    ]:
        require(not audit[key], key)
    (domain,) = audit["domains"]
    setup, hold = finite(audit["setup_wns_ps"]), finite(domain["hold_wns_ps"])
    require(
        math.isclose(setup, finite(rc["wns_ps"]), rel_tol=1e-12) and setup == domain["setup_wns_ps"], "inconsistent routed setup"
    )
    require(finite(domain["period_ps"]) > 0, "invalid clock period")
    (design,) = read(folder / "timing.json")["designs"]
    require(
        design["module"] == qor["top"]
        and design["constraints_complete"]
        and design["timing_cells_complete"]
        and not design["parasitics"]["approximate"]
        and design["parasitics"]["identity"].endswith(":routed")
        and not design["unsupported"]
        and not design["opaque_logic_nodes"],
        "incomplete final timing",
    )
    worst = design["setup_summary"]["worst_setup"]
    require(math.isclose(finite(worst["slack_ps"]), setup, rel_tol=1e-12), "inconsistent final timing")
    clocks, data, gates, arrivals = set(), set(), set(), {}
    drivers, gate_clocks = {}, set()
    pulse_checks = 0
    corners = None
    for pin in audit["pins"]:
        name = pin["pin"]
        instance, _sep, port = name.rpartition(":")
        require(instance and not pin["violations"], f"invalid pin {name}")
        names = {c["name"] for c in pin["corners"]}
        if corners is None:
            corners = names
        require(names and names == corners and len(names) == len(pin["corners"]), f"incomplete corners at {name}")
        if pin["clock_pin"]:
            require(pin["propagated"] and pin["clock"] == domain["clock"], f"unpropagated clock {name}")
            if pin["gate"]:
                gate_clocks.add(instance)
            else:
                require(instance not in clocks, f"duplicate clock {name}")
                clocks.add(instance)
                drivers[instance] = pin["clock_drivers"]
            for c in pin["corners"]:
                require(c["supported"], f"unsupported clock at {name}")
                checked = False
                for phase in ("high", "low"):
                    wave = c[phase]
                    require(finite(wave["width_ps"]) > 0, f"invalid pulse {name}")
                    if "slack_ps" in wave:
                        require(finite(wave["slack_ps"]) >= 0, f"pulse violation {name}")
                        pulse_checks += 1
                        checked = True
                    if not pin["gate"]:
                        for edge in ("early_ps", "late_ps"):
                            arrivals[name, c["name"], phase, edge] = finite(wave[edge])
                require(checked, f"missing pulse check {name}")
        elif not pin["fixed"]:
            require(pin["complete"], f"incomplete input {name}")
            if pin["gate"]:
                gates.add(name)
            else:
                require(port == "D" and instance not in data, f"expected one D input at {name}")
                data.add(instance)
            for check in ("setup", "hold"):
                slacks = [finite(c[f"{check}_{edge}_ps"]) for c in pin["corners"] for edge in ("rise", "fall")]
                require(math.isclose(min(slacks), finite(pin[check + "_ps"]), rel_tol=1e-12), f"inconsistent {check} at {name}")
                require(min(slacks) >= (setup if check == "setup" else hold) - 1e-9, f"unaccounted {check} at {name}")
    require(pulse_checks == audit["pulse_checks"] and clocks and clocks == data, "incomplete register coverage")
    require(len(gates) <= 1, "multiple gate controls")
    require({name.rpartition(":")[0] for name in gates} == gate_clocks, "unmatched gate clock")
    structure = read(folder / "pcrs_clock_structure.json")
    (physical,) = structure["domains"]
    functions = structure["gating_functions"]
    require(
        structure["flop_clock_pins"] == physical["rising_flop_pins"] == len(clocks)
        and physical["clock_pins"] == len(clocks)
        and physical["root"] == domain["clock"]
        and not structure["pins_without_active_root"]
        and not structure["unresolved_clock_pins"]
        and not structure["state_instances_without_clock_pin"],
        "expected a single rising-edge bank",
    )
    restored = set(trial.get("parent_bits", []))
    require(len(functions) == len(gates) and restored <= clocks, "inconsistent gate or restored clocks")
    require(not restored or (gates and restored < clocks), "missing residual gate")
    if gates:
        (function,) = functions
        (output,) = function["gates"]
        require(output.rpartition(":")[0] == next(iter(gates)).rpartition(":")[0], "changed gate identity")
        require(function["flop_clock_pins"] == len(clocks - restored), "partial gate coverage")
    for instance, chain in drivers.items():
        require(chain and chain[-1] == physical["root"], f"missing clock root at {instance}")
        if gates:
            require(chain.count(output) == int(instance not in restored), f"wrong clock branch at {instance}")
    trial["clock_drivers"] = drivers
    path = (route / "worst_path.txt").read_text().strip().split(" -> ")
    require(len(path) >= 2 and path[0] and path[-1], "missing limiting path")
    require(worst["endpoint"] == path[-1], "inconsistent limiting endpoint")
    trial.update(
        loop_nets=rc["rc_loop_nets"],
        area_um2=finite(design["area"]),
        wire_nm=stats["q_wire_nm"],
        mapped_setup_ps=finite(qor["bsyn"]["selected"]["wns_ps"]),
        setup_ps=setup,
        hold_ps=hold,
        setup_tns_ps=finite(audit["setup_tns_ps"]),
        hold_tns_ps=finite(domain["hold_tns_ps"]),
        worst_path=path,
        control=next(iter(gates), None),
        data=sorted(i + ":D" for i in data),
        pulse_checks=pulse_checks,
        unspecified_phases=audit["unspecified_phases"],
        period_ps=domain["period_ps"],
        clock=domain["clock"],
    )
    trial["limiting_hold"] = min((p["hold_ps"], p["pin"]) for p in audit["pins"] if not p["clock_pin"] and not p["fixed"])
    if path[-1] in gates:
        (control,) = [entry for entry in qor["bsyn"]["clock_controls"] if entry["pin"] == path[-1]]
        require(control["selected"]["checks_complete"], "incomplete BSYN control checks")
    return arrivals


def qualify(trial, arrivals, baseline, original, fraction, reserve):
    for key in ("period_ps", "clock", "data"):
        require(trial[key] == baseline[key], f"changed {key}")
    require(arrivals.keys() == original.keys(), "changed clock pins or corners")
    shift, pin = max((abs(value - original[key]), key) for key, value in arrivals.items())
    trial.update(shift_ps=shift, shift_at=pin)
    # A loop cut for tree extraction is useful for comparing alternatives, but
    # cannot certify either the reference arrivals or a replacement.
    if trial["loop_nets"]:
        trial["reject"].append("rc_loop_nets")
    if baseline["loop_nets"] and baseline is not trial:
        trial["reject"].append("reference_rc_loop_nets")
    if trial["setup_ps"] < 0 or trial["setup_tns_ps"] < 0:
        trial["reject"].append("setup")
    if trial["hold_ps"] < reserve or trial["hold_tns_ps"] < 0:
        trial["reject"].append("hold")
    if shift > fraction * trial["period_ps"]:
        trial["reject"].append("arrival")


def flags(settings):
    return [item for key, value in settings.items() for item in ("--set", f"{key}={value}")]


class Search:
    def __init__(self, binary, args, root):
        self.binary = binary
        self.args = args
        self.root = root
        self.run = Path(tempfile.mkdtemp(prefix="run-", dir=root))
        self.report = {
            "commands": [],
            "schema_version": 1,
            "top": args.top,
            "hold_ps": args.hold_ps,
            "inputs": {},
            "trials": [],
            "selected": None,
        }
        self.settings = {
            "synth.mapper": "bsyn",
            "synth.clock.report": "true",
            "synth.clock.audit": "true",
            "synth.clock.tree": "true",
            "synth.clock.tree.balance": "verified",
            "synth.clock.tree.gated_leaves": "4",
            "synth.clock.tree.skew_period_fraction": "0.05",
            "synth.place.virtual_buffers.after_gr": "true",
            "synth.backsynth.clock_priority": "true",
            "synth.backsynth.predict_clock": "true",
            "synth.place": "true",
            "synth.place.legalize": "true",
            "synth.route": "true",
        }
        self.common = {}
        self.baseline = None
        self.original = None

    def snapshot(self, path):
        path = Path(path).resolve(strict=True)
        sha = digest(path)
        self.report["inputs"][str(path)] = sha
        target = self.root / "inputs" / sha / path.name
        target.parent.mkdir(parents=True, exist_ok=True)
        if not target.exists():
            shutil.copyfile(path, target)
        require(sha == digest(target), f"input changed or snapshot damaged: {path}")
        return str(target)

    def prepare(self):
        require(self.args.source.suffix == ".prp", "expected one Pyrope source")
        self.source = self.snapshot(self.args.source)
        self.report["source"] = self.source
        self.report["compiler"] = digest(self.binary)
        self.report["driver"] = digest(Path(__file__))
        allowed = {
            "synth.liberty",
            "synth.lef",
            "synth.sdc",
            "synth.clock.tree.after_gr",
            "synth.clock.tree.gated_leaves",
            "synth.clock.tree.skew_period_fraction",
            "synth.clock.gate_min_bits",
            "synth.clock.tree.leaf_pull",
            "synth.covers",
            "synth.place.iterations",
            "synth.place.grid.density",
            "synth.place.pcrs.reset_pipeline",
            "synth.route.hold_max_area_frac",
        }
        for flag in self.args.set:
            key, sep, value = flag.partition("=")
            require(sep and value, f"expected KEY=VALUE, got {flag}")
            if key in {"lhd.jobs", "lhd.ram_max_mb", "lhd.incremental"}:
                self.common[key] = value
            else:
                require(key in allowed, f"unsupported clock-fallback setting {key}")
                self.settings[key] = value
        for key in ("synth.liberty", "synth.sdc", "synth.lef"):
            require(key in self.settings, f"missing --set {key}")
            self.settings[key] = ",".join(self.snapshot(file) for file in self.settings[key].split(","))
        self.fraction = finite(float(self.settings["synth.clock.tree.skew_period_fraction"]))
        require(0 <= self.fraction <= 1 and finite(self.args.hold_ps) >= 0, "invalid clock bound")
        self.report.update(settings=self.settings, common=self.common, try_far_leaf=self.args.far_leaf)
        self.call(self.run, "models", "pass", "liberty", "gensim", self.settings["synth.liberty"], "--emit-dir", "lg:models")
        for mode in ("off", "keep"):
            self.call(
                self.run,
                mode,
                "compile",
                self.source,
                "--top",
                self.args.top,
                "--set",
                f"compile.clock.optional_gates={mode}",
                "--emit-dir",
                "lg:ref_" + mode,
            )
        # Ask the prover about actual optional occurrences, including independent choices on every cycle.
        result = self.call(
            self.run,
            "choices",
            "lec",
            "--impl",
            "lg:ref_keep",
            "--ref",
            "lg:ref_off",
            "--top",
            self.args.top,
            "--set",
            "formal.lec.free_bypass=true",
            "--set",
            "formal.effort=proof",
        )
        self.optional = result is not None
        if self.optional:
            full_proof(result)
        self.report["optional"] = self.optional

    def call(self, folder, label, *args):
        result = folder / (label + ".json")
        work = self.root / "work" / (folder.name if folder != self.run else "source") / label
        cmd = [str(self.binary), *args, *flags(self.common), "--workdir", str(work), "--result-json", str(result)]
        (folder / (label + ".argv.json")).write_text(json.dumps(cmd) + "\n")
        with (folder / (label + ".log")).open("w") as log:
            start = time.monotonic()
            with subprocess.Popen(cmd, cwd=folder, stdout=log, stderr=subprocess.STDOUT) as proc:
                _, status, usage = os.wait4(proc.pid, 0)
                proc.returncode = os.waitstatus_to_exitcode(status)
            self.report["commands"].append(
                {
                    "result": str(result.relative_to(self.run)),
                    "seconds": time.monotonic() - start,
                    "exit": proc.returncode,
                    "cpu_seconds": usage.ru_utime + usage.ru_stime,
                    "peak_bytes": usage.ru_maxrss * (1 if sys.platform == "darwin" else 1024),
                }
            )
        require(result.is_file(), f"{label} exited {proc.returncode} without a result, see {folder / (label + '.log')}")
        data = read(result)
        if (
            label == "choices"
            and proc.returncode == 2
            and data["error"]["message"] == "formal.lec.free_bypass found no optional implementation clock gates"
        ):
            return None
        require(proc.returncode == 0 and data["status"] == "pass", f"{label} failed, see {result}")
        return data

    def attempt(self, mode, late=None, leaf=None):
        folder = self.run / mode
        folder.mkdir()
        settings = {
            **self.settings,
            "synth.clock.gate": "false" if mode == "ungated" else "true",
            "compile.clock.optional_gates": ("keep" if mode == "keep" else "bypass") if self.optional else "off",
        }
        if late:
            settings["synth.clock.data_input"] = late
        trial = {"mode": mode, "late": late, "reject": []}
        if leaf:
            trial["parent_bits"] = leaf["bits"]
            settings["synth.clock.parent_bits"] = ",".join(leaf["bits"])
        self.report["trials"].append(trial)
        start = time.monotonic()
        try:
            result = self.call(
                folder, "synth", "synth", self.source, "--top", self.args.top, *flags(settings), "--stats", "--emit-dir", "lg:net"
            )
            place = result["qor"]["place"]
            trial["physical_hit"] = place["incremental"]["hit"]
            trial["estimated_nets"] = place["route"]["rc_estimated_nets"]
            proof = self.call(
                folder,
                "proof",
                "lec",
                "--ref",
                "lg:../ref_off",
                "--impl",
                "lg:net",
                "--lib",
                "lg:../models",
                "--top",
                result["qor"]["top"],
                "--set",
                "formal.effort=proof",
            )
            full_proof(proof)
            trial["proof"] = proof["lec"]["verdict"]
            work = self.root / "work" / mode / "synth" / "synth"
            (folder / "route").mkdir()
            for name in ("routed.def", "stats.json", "clock_audit.json", "worst_path.txt", "findings.tsv", "feedback.tsv"):
                shutil.copy2(work / "route" / name, folder / "route" / name)
            if (work / "route/si.json").is_file() and self.common.get("lhd.incremental", "true") == "true":
                shutil.copy2(work / "route/si.json", folder / "route")
            for name in ("timing.json", "pcrs_clock_structure.json"):
                shutil.copy2(work / name, folder)
            arrivals = audit_bank(folder, result["qor"], trial)
            if mode == "keep":
                self.baseline, self.original = trial, arrivals
            if mode == "ungated":
                require(not trial["control"], "remaining gate on ungated path")
            qualify(trial, arrivals, self.baseline, self.original, self.fraction, self.args.hold_ps)
            trial["restored_checks"] = (
                {self.baseline["control"]: trial["data"]} if mode in {"short", "ungated"} and self.baseline["control"] else {}
            )
            if leaf:
                trial["restored_checks"] = {self.baseline["control"]: [bit + ":D" for bit in leaf["bits"]]}
            trial["sha256"] = {str(p.relative_to(folder)): digest(p) for p in sorted(folder.rglob("*")) if p.is_file()}
            return trial
        except (KeyError, OSError, ValueError, TypeError) as error:
            trial["reject"].append(str(error))
            if mode == "keep":
                raise
            return None
        finally:
            trial["seconds"] = time.monotonic() - start

    def search(self):
        self.prepare()
        keep = self.attempt("keep")
        if keep["control"] == keep["worst_path"][-1]:
            required = self.attempt("bypass") if self.optional else keep
            if required and required["control"] == required["worst_path"][-1]:
                late = required["worst_path"][0]
                if re.fullmatch(r"[a-zA-Z_][a-zA-Z_0-9]*", late):
                    self.attempt("short", late)
                if self.args.far_leaf:
                    try:
                        leaf = far_leaf(
                            self.run / required["mode"], required, int(self.settings.get("synth.clock.gate_min_bits", 16))
                        )
                        self.report["far_leaf"] = leaf
                        if leaf:
                            self.attempt("parent", leaf=leaf)
                    except (ValueError, KeyError, OSError, TypeError) as error:
                        self.report["far_leaf_error"] = str(error)
            self.attempt("ungated")
        viable = [t for t in self.report["trials"] if not t["reject"]]
        require(viable, "no implementation meets proof, timing and routing requirements")
        require(self.report["compiler"] == digest(self.binary) and self.report["driver"] == digest(Path(__file__)), "build changed")
        for path, sha in self.report["inputs"].items():
            require(sha == digest(Path(path)), f"input changed: {path}")
        # Stable trial order keeps the more selective gate on exact timing ties.
        winner = max(viable, key=lambda t: t["setup_ps"])
        self.report["selected"] = winner["mode"]
        return self.run / winner["mode"]

    def publish(self):
        start = time.monotonic()
        try:
            winner = self.search()
            self.report["seconds"] = time.monotonic() - start
            (self.run / "selection.json").write_text(json.dumps(self.report, indent=2) + "\n")
            # Workdirs are mutable. Publish only this generation's independent net, DEF, audit and proof together.
            pending = self.run / "pending"
            pending.symlink_to(winner.relative_to(self.root))
            os.replace(pending, self.root / "selected")
        except (KeyError, ValueError, TypeError, OSError) as error:
            self.report.update(selected=None, error=str(error), seconds=time.monotonic() - start)
            (self.run / "selection.json").write_text(json.dumps(self.report, indent=2) + "\n")
            raise
        finally:
            print(self.run / "selection.json")


def main():
    parser = argparse.ArgumentParser(prog="lhd synth clock-fallback", description=__doc__)
    parser.add_argument("source", type=Path)
    parser.add_argument("--workdir", type=Path, required=True)
    parser.add_argument("--top", required=True)
    parser.add_argument("--far-leaf", action="store_true", help="try restoring the farthest eligible clock leaf to the parent")
    parser.add_argument("--hold-ps", type=float, default=10)
    parser.add_argument("--set", action="append", default=[])
    args = parser.parse_args(sys.argv[2:])
    root = args.workdir.resolve() / "clock_fallback"
    root.mkdir(exist_ok=True, parents=True)
    with (root / "lock").open("a") as lock:
        fcntl.flock(lock, fcntl.LOCK_EX | fcntl.LOCK_NB)
        Search(Path(sys.argv[1]), args, root).publish()


if __name__ == "__main__":
    try:
        main()
    except (KeyError, ValueError, TypeError, OSError) as exc:
        sys.exit(f"lhd synth clock-fallback: {exc}")
