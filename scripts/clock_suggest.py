#!/usr/bin/env python3
# This file is distributed under the BSD 3-Clause License. See LICENSE for details.
"""Suggest clock-related Pyrope edits offline. Never edit the input or launch this from synthesis."""

from __future__ import annotations

import argparse
import csv
import difflib
import hashlib
import json
import re
import shlex
import subprocess
import tempfile
from dataclasses import dataclass
from pathlib import Path

IDENT = r"[a-zA-Z_][a-zA-Z_0-9]*"
COMMENT = re.compile(r"/\*.*?\*/|//[^\n]*", re.DOTALL)


def digest(path):
    h = hashlib.sha256()
    with path.open("rb") as stream:
        for block in iter(lambda: stream.read(1 << 20), b""):
            h.update(block)
    return h.hexdigest()


def mask_comments(text):
    return COMMENT.sub(lambda match: re.sub(r"[^\n]", " ", match[0]), text)


@dataclass(frozen=True)
class Register:
    name: str
    bits: int
    src: str
    data: str
    clock: str
    enable: str
    reset: str


class Graph:
    """Use the elaborated driver of each flop pin, including the merged enable."""

    def __init__(self, records):
        nodes = {}
        widths = {}
        self.inputs = {}
        self.readers = {}
        self.modules = set()
        for record in records:
            self.modules.add(record["mod"])
            if record["t"] == "node":
                nodes[record["nid"]] = record
            elif record["t"] == "pin":
                widths[record["nid"]] = record["bits"]
            elif record["t"] == "edge":
                src, sink = record["from"], record["to"]
                self.readers.setdefault(src, set()).add(sink)
                key, _, pin = sink.rpartition(".p")
                if key:
                    self.inputs.setdefault(key, {})[pin] = src
        self.registers = {}
        for nid, node in nodes.items():
            name = node["name"]
            if node["kind"] != "flop" or not name or not re.fullmatch(IDENT, name):
                continue
            pins = self.inputs.get(f"flop_{nid}:{name}", {})
            # Flop ports are clock_pin, din, enable and reset_pin.
            self.registers[name] = Register(
                name,
                widths.get(nid),
                node["src"],
                pins.get("3"),
                pins.get("2"),
                pins.get("4"),
                pins.get("7"),
            )

    def terms(self, pin):
        if pin is None:
            return set()
        key = pin.rpartition(".p")[0]
        if key.startswith("and_"):
            return set(self.inputs.get(key, {}).values())
        return {pin}

    def optional(self, reg):
        clock = self.registers[reg].clock
        key = (clock or "").rpartition(".p")[0]
        return key.startswith("clock_cell_") and "7" in self.inputs.get(key, {})


def port(pin):
    return pin and pin.startswith("$") and re.fullmatch(IDENT, pin[1:])


def rewrite(text, changes):
    end = len(text)
    for start, stop, value in sorted(changes, reverse=True):
        if stop > end:
            raise ValueError("overlapping source edits")
        text = text[:start] + value + text[stop:]
        end = start
    return text


@dataclass(frozen=True)
class Candidate:
    reg: Register
    guard: Register | None
    advance: str
    kind: str
    start: int
    stop: int
    before: str
    after: str
    dtype: str
    bound_only: bool

    def edit(self, draw=None):
        replacement = self.after if draw is None else self.after.replace("0b?", draw)
        return self.start, self.stop, replacement

    def describe(self, source, module, text, samples):
        name, data = self.reg.name, self.reg.data[1:]
        permit = self.guard.data[1:] if self.guard else f"{data} != {name}"
        line = text.count("\n", 0, self.start) + 1
        span = {
            "line": line,
            "column": self.start - text.rfind("\n", 0, self.start),
            "end_line": text.count("\n", 0, self.stop) + 1,
            "end_column": self.stop - text.rfind("\n", 0, self.stop),
        }
        suppressed = None
        if samples is not None:
            suppressed = 0
            try:
                for sample in samples:
                    if self.reg.reset and int(sample[self.reg.reset[1:]], 0):
                        continue
                    if self.advance and not int(sample[self.advance], 0):
                        continue
                    opens = (
                        int(sample[permit], 0)
                        if self.guard
                        else int(sample[data], 0) != int(sample[name], 0)
                    )
                    suppressed += int(not opens)
            except (ValueError, TypeError, KeyError):
                suppressed = None
        return {
            "file": str(source),
            "span": span,
            "declaration": self.reg.src,
            "occurrence": module,
            "register": name,
            "stage": 0,
            "bits": [0, self.reg.bits - 1],
            "kind": self.kind,
            "hold_unless": self.advance or "true",
            "open_when": permit,
            "reset_override": self.reg.reset[1:] if self.reg.reset else None,
            "guard_register": self.guard.name if self.guard else None,
            "suppressed_word_edges": suppressed,
            "bound_only": self.bound_only,
        }


def candidates(text, graph, source, compare_data, generated):
    """Use source spelling only to locate an unambiguous, direct input write.

    An existing one-bit state on the same clock supplies a possible validity
    predicate. Its name is immaterial. The whole design proof checks the guess.
    """
    code = mask_comments(text)
    ambiguous = (
        generated
        or len(re.findall(r"\bmod\s+" + IDENT, code)) != 1
        or len(graph.modules) != 1
    )
    ambiguous |= bool(
        re.search(
            r"\b(auto[- ]?generated|do not edit|generated by)\b", text, re.IGNORECASE
        )
    )
    lines = code.splitlines()
    for reg in graph.registers.values():
        if not (reg.bits and reg.src and port(reg.clock) and port(reg.data)) or (
            reg.reset and not port(reg.reset)
        ):
            continue
        name, data = reg.name, reg.data[1:]
        file, _, lineno = reg.src.rpartition(":")
        if (
            not lineno.isdigit()
            or not 1 <= int(lineno) <= len(lines)
            or Path(file).name != source.name
        ):
            continue
        declaration = lines[int(lineno) - 1]
        decl = re.search(rf"\breg\s+{name}\s*:\s*(Bool|[US]\d+)\b", declaration)
        if not decl or re.search(
            r"negreset|posclk|async|pipe_min|pipe_max", declaration
        ):
            continue
        # Never remove a guard from a sibling statement or another driver.
        writes = list(re.finditer(rf"\b{name}\s*=(?!=)", code))
        if not writes:
            continue
        bound_only = ambiguous or len(writes) != 1
        start = writes[0].start()
        assign = re.compile(rf"{name}[ \t]*=[ \t]*{data}(?=[ \t]*(?:\n|\}}|$))").match(
            code, start
        )
        if not assign or text[start : assign.end()] != assign[0]:
            continue
        stop = assign.end()
        for flag in graph.registers.values():
            if (
                flag == reg
                or flag.bits != 1
                or not port(flag.data)
                or flag.clock != reg.clock
                or flag.reset != reg.reset
            ):
                continue
            if flag.enable and not port(flag.enable):
                continue
            advance = flag.enable[1:] if flag.enable else ""
            valid = flag.data[1:]
            if not re.search(rf"\b{valid}\s*:\s*Bool\b", code):
                continue
            lhs = f"{name} = if {valid} {{ {data} }} else {{ 0b? }}"
            a, b = start, stop
            if reg.enable == flag.enable:
                kind = "masked-load"
            elif graph.terms(reg.enable) == {flag.data} | graph.terms(flag.enable):
                # Match only an if with a single assignment and no else.
                guard = (
                    rf"(?:{advance}\s+and\s+{valid}|{valid}\s+and\s+{advance})"
                    if advance
                    else valid
                )
                head = re.search(
                    rf"(?m)^[ \t]*(?P<stmt>if\s+{guard}\s*\{{\s*)\Z", code[:start]
                )
                tail = re.match(r"\s*\}(?!\s*else\b)", code[stop:])
                if not head or not tail:
                    continue
                a, b = head.start("stmt"), stop + tail.end()
                if code[a:b] != text[a:b]:
                    continue
                if advance:
                    lhs = f"if {advance} {{ {lhs} }}"
                kind = "mixed-guard"
            else:
                continue
            yield Candidate(
                reg, flag, advance, kind, a, b, text[a:b], lhs, decl[1], bound_only
            )
        if compare_data and (not reg.enable or port(reg.enable)):
            # D == Q is a required hold. Declaring an unknown there would
            # instead authorize an observable change to Q.
            lhs = f"if {data} != {name} {{ {name} = {data} }}"
            yield Candidate(
                reg,
                None,
                reg.enable[1:] if reg.enable else "",
                "equal-data",
                start,
                stop,
                assign[0],
                lhs,
                decl[1],
                bound_only,
            )


class Analysis:
    def __init__(self, args, work):
        self.args = args
        self.work = work
        self.text = args.source.read_bytes().decode()
        self.ref, self.graph = self.compile(work, "reference", args.source, "off")

    def run(self, path, tag, *args):
        result = path / (tag + ".json")
        cmd = [self.args.lhd, *args, "--top", self.args.top, "--workdir", path / tag]
        if args[0] != "tool":
            cmd.extend(["--result-json", result])
        (path / (tag + ".cmd")).write_text(shlex.join(map(str, cmd)) + "\n")
        proc = subprocess.run(cmd, capture_output=True, text=True, check=False)
        log = path / (tag + ".log")
        log.write_text(proc.stdout + proc.stderr)
        if args[0] == "tool" and not proc.returncode:
            return Graph(json.loads(line) for line in proc.stdout.splitlines())
        if not result.exists() or (proc.returncode and args[0] != "lec"):
            raise ValueError(f"command failed, see {log}")
        report = json.loads(result.read_text())
        if args[0] == "lec":
            proof = report.get("lec", {})
            witness = next(
                (
                    line.strip()
                    for line in log.read_text().splitlines()
                    if "counterexample:" in line
                ),
                None,
            )
            full = (
                not proc.returncode
                and proof.get("verdict") == "proven-full"
                and proof.get("bounded") is False
            )
            return {
                "full": full,
                "verdict": proof.get("verdict", "inconclusive"),
                "witness": witness,
                "recipe": report.get("recipe", []),
                "log": str(log.relative_to(self.work)),
            }

    def compile(self, path, tag, source, mode):
        lg = "lg:" + str(path / (tag + "_lg"))
        self.run(
            path,
            tag,
            "compile",
            source,
            "--set",
            "compile.clock.optional_gates=" + mode,
            "--emit-dir",
            lg,
        )
        graph = self.run(
            path, tag + "_cat", "tool", "cat", lg, "--diag-fmt", "jsonl", "--max", "0"
        )
        return lg, graph

    def attempt(self, path, edits, proofs):
        path.mkdir()
        proposed = path / self.args.source.name
        proposed.write_text(rewrite(self.text, [e.edit() for e in edits]))
        fills = [e for e in edits if e.guard]
        payloads = {e.reg.name for e in fills}
        # A payload cannot also be an exact guard. For a cycle try the
        # stronger, unconditional state relation and still run BMC.
        pairs = [
            e.reg.name + ":" + e.guard.name
            for e in fills
            if e.guard.name not in payloads
        ]
        settings = [
            "--set",
            "formal.effort=proof",
            "--set",
            "formal.lec.hier=false",
            "--set",
            "formal.lec.cones=false",
        ]
        if pairs:
            settings.extend(["--set", "formal.lec.state_guards=" + ",".join(pairs)])

        def compare(tag, ref, impl, *extra):
            proofs[tag] = self.run(
                path,
                "proof_" + tag,
                "lec",
                "--ref",
                ref,
                "--impl",
                impl,
                *settings,
                *extra,
            )

        for mode in ("off", "bypass", "keep"):
            impl, graph = self.compile(path, mode, proposed, mode)
            compare(mode, self.ref, impl)
            for edit in edits:
                name = edit.reg.name
                reg = graph.registers.get(name)
                if not reg or reg.bits != edit.reg.bits or reg.reset != edit.reg.reset:
                    raise ValueError(f"lost register or reset on {name}")
                if (
                    edit.guard
                    and mode != "off"
                    and (
                        graph.optional(name) != (mode == "keep")
                        or reg.enable != edit.guard.enable
                    )
                ):
                    raise ValueError(f"unexpected optional clock or hold on {name}")
                if not edit.guard and (not reg.enable or reg.enable == edit.reg.enable):
                    raise ValueError(f"no new required hold on {name}")
        if fills:
            compare("free", self.ref, impl, "--set", "formal.lec.free_bypass=true")
            if not any(
                re.search(r"free_bypass:[1-9]", step)
                for step in proofs["free"]["recipe"]
            ):
                raise ValueError("no independent clock choices")
            # 'x refinement alone does not prove safety for arbitrary new
            # data. Give each edit an independent, full-width input per tick.
            head = re.search(
                rf"\bmod\s+{re.escape(self.args.top)}\s*\(", mask_comments(self.text)
            )
            if not head or "lhd_draw_" in self.text:
                raise ValueError("no unambiguous module input insertion point")
            names = {e: f"lhd_draw_{i}" for i, e in enumerate(fills)}
            inputs = "".join(f"{name}:{e.dtype}, " for e, name in names.items())
            ports = (head.end(), head.end(), inputs)

            def instrument(tag, changes):
                folder = path / tag
                folder.mkdir()
                source = folder / proposed.name
                source.write_text(rewrite(self.text, [ports, *changes]))
                return self.compile(folder, "draw", source, "off")

            ref, _ = instrument("original", [])
            impl, graph = instrument("modified", [e.edit(names.get(e)) for e in edits])
            if any("$" + name not in graph.readers for name in names.values()):
                raise ValueError("missing independent data input")
            compare("arbitrary_data", ref, impl)
        return all(proof["full"] for proof in proofs.values())

    def analyze(self, samples):
        records, accepted = [], []
        for edit in candidates(
            self.text,
            self.graph,
            self.args.source,
            self.args.compare_data,
            self.args.generated,
        ):
            row = edit.describe(self.args.source, self.args.top, self.text, samples)
            records.append(row)
            if edit.bound_only or re.search(
                r"\b0[sS]?[bB][01_?]*\?", mask_comments(self.text)
            ):
                # A previous fill in the reference could otherwise mask a
                # conflicting second edit through asymmetric X refinement.
                row["bound_only"] = True
                row["status"] = "bound-only"
                continue
            if any(e.reg.name == edit.reg.name for e in accepted):
                row["status"] = "alternative"
                continue
            trial = self.work / f"candidate_{len(records)}"
            trial.mkdir()
            try:
                row["single"] = {}
                if not self.attempt(trial / "single", [edit], row["single"]):
                    row["status"] = "rejected"
                    continue
                if accepted:
                    row["joint"] = {}
                    if not self.attempt(
                        trial / "joint", [*accepted, edit], row["joint"]
                    ):
                        row["status"] = "rejected-joint"
                        continue
                accepted.append(edit)
                row["status"] = "accepted"
            except ValueError as error:
                row.update(status="inconclusive", reason=str(error))
        updated = rewrite(self.text, [e.edit() for e in accepted])
        name = self.args.source.name
        diff = difflib.unified_diff(
            self.text.splitlines(True),
            updated.splitlines(True),
            "a/" + name,
            "b/" + name,
        )
        (self.work / "suggestion.diff").write_text("".join(diff))
        output = self.work / "suggested"
        output.mkdir()
        (output / name).write_text(updated)
        return records


def fingerprints(paths):
    return {str(path): digest(path) for path in paths if path is not None}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("source", type=Path, help="standalone Pyrope module")
    parser.add_argument("--lhd", type=Path, default=Path("bazel-bin/lhd/lhd"))
    parser.add_argument("--top", required=True)
    parser.add_argument("--workdir", type=Path, required=True)
    parser.add_argument(
        "--activity",
        type=Path,
        help="CSV of inputs and old state sampled before each rising edge",
    )
    parser.add_argument(
        "--generated", action="store_true", help="only emit occurrence-bound candidates"
    )
    parser.add_argument(
        "--compare-data",
        action="store_true",
        help="also consider an explicit D != Q enable",
    )
    parser.add_argument(
        "--check",
        action="store_true",
        help="check recorded inputs and outputs for staleness",
    )
    args = parser.parse_args()
    args.source = args.source.resolve()
    args.lhd = args.lhd.resolve()
    args.workdir = args.workdir.resolve()
    if args.activity:
        args.activity = args.activity.resolve()
    args.workdir.mkdir(parents=True, exist_ok=True)
    report = args.workdir / "report.json"
    try:
        files = [args.source, args.lhd, Path(__file__).resolve(), args.activity]
        if args.source.suffix != ".prp" or report.resolve() in files:
            parser.error("expected a .prp file and a separate analysis workdir")
        inputs = {
            "sha256": fingerprints(files),
            "top": args.top,
            "generated": args.generated,
            "compare_data": args.compare_data,
        }
        if args.check:
            previous = json.loads(report.read_text())
            if (
                previous["inputs"] != inputs
                or not previous["artifacts"]
                or previous["artifacts"]
                != fingerprints(map(Path, previous["artifacts"]))
            ):
                parser.error("stale analysis, run again before using this proposal")
            return
        if (
            report.exists()
            and json.loads(report.read_text()).get("tool") != "clock_suggest"
        ):
            parser.error("workdir already contains an unrelated report.json")
        work = Path(tempfile.mkdtemp(prefix="run_", dir=args.workdir))
        samples = None
        if args.activity:
            with args.activity.open(newline="") as stream:
                samples = list(csv.DictReader(stream))
        analysis = Analysis(args, work)
        if re.search(r"\b(import|include)\b", mask_comments(analysis.text)):
            parser.error("standalone source required for reproducible proof")
        records = analysis.analyze(samples)
        if inputs["sha256"] != fingerprints(files):
            parser.error("inputs changed during proof")
        artifacts = [
            work / "suggestion.diff",
            work / "suggested" / args.source.name,
            *work.glob("candidate_*/*/proof_*.json"),
        ]
        result = {
            "tool": "clock_suggest",
            "inputs": inputs,
            "run": str(work),
            "candidates": records,
            "artifacts": fingerprints(artifacts),
            "scope": "whole module after reset, all outputs every cycle, unbounded proofs only",
        }
        temp = work / "report.json"
        temp.write_text(json.dumps(result, indent=2) + "\n")
        temp.replace(report)
        print(report)
        print(work / "suggestion.diff")
    except (KeyError, ValueError, OSError) as error:
        parser.error(str(error))


if __name__ == "__main__":
    main()
