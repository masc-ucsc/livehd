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
from collections import Counter, defaultdict
from dataclasses import dataclass, field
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


# A guard is an AND of clauses. Each clause is an OR of input literals.
# Keep this representation bounded by the existing gates. Never distribute
# operators or infer an edit from the source spelling alone.
Condition = tuple[tuple[str, ...], ...]
LITERAL = rf"!?{IDENT}"
CLAUSE = rf"(?:{LITERAL}|\(\s*{LITERAL}(?:\s+or\s+{LITERAL})+\s*\))"
GUARD = rf"{CLAUSE}(?:\s+and\s+{CLAUSE})*"


def clause(terms):
    return tuple(sorted(set(terms), key=lambda term: (term.startswith("!"), term)))


def render(condition):
    return " and ".join(
        terms[0] if len(terms) == 1 else "(" + " or ".join(terms) + ")"
        for terms in condition
    )


def source_condition(guard):
    return {
        clause(re.split(r"\s+or\s+", part.strip("() \t\r\n")))
        for part in re.split(r"\s+and\s+", guard)
    }


class Graph:
    """Use the elaborated driver of each flop pin, including the merged enable."""

    def __init__(self, records):
        nodes = {}
        widths = {}
        self.inputs = {}
        self.readers = {}
        self.children = []
        for record in records:
            if record["t"] == "node":
                nodes[record["nid"]] = record
                if record["kind"] == "sub":
                    self.children.append(record)
            elif record["t"] == "pin":
                widths[record["nid"]] = record["bits"]
            elif record["t"] == "edge":
                src, sink = record["from"], record["to"]
                self.readers.setdefault(src, set()).add(sink)
                key, _, pin = sink.rpartition(".p")
                if key:
                    self.inputs.setdefault(key, {})[pin] = src
        self.conditions = {}
        self.registers = {}
        for nid, node in nodes.items():
            name = node["name"]
            if node["kind"] in {"and", "or", "eq"} and widths.get(nid) == 1:
                key = f"{node['kind']}_{nid}" + (f":{name}" if name else "")
                self.conditions[key] = node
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

    def factors(self, pin, kind):
        pending, seen = [pin], set()
        while pending:
            src = pending.pop()
            key = src.rpartition(".p")[0]
            node = self.conditions.get(key)
            if not node or node["kind"] != kind:
                yield src
                continue
            inputs = self.inputs.get(key, {})
            if key in seen or node["consts"] or not inputs:
                yield None
                return
            seen.add(key)
            pending.extend(inputs.values())

    def literal(self, src):
        if not src:
            return None
        if port(src):
            return src[1:]
        key = src.rpartition(".p")[0]
        node = self.conditions.get(key)
        inputs = self.inputs.get(key, {})
        if (
            node
            and node["kind"] == "eq"
            and node["consts"] == "p1=0"
            and node["const_bits"] == "p1=1"
            and port(inputs.get("0"))
            and len(inputs) == 1
        ):
            return "!" + inputs["0"][1:]
        return None

    def condition(self, pin):
        if pin is None:
            return ()
        clauses = set()
        for factor in self.factors(pin, "and"):
            if not factor:
                return None
            terms = [self.literal(src) for src in self.factors(factor, "or")]
            if None in terms:
                return None
            clauses.add(clause(terms))
        return tuple(sorted(clauses, key=lambda c: (c[0].startswith("!"), c)))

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
class Site:
    definition: str
    file: Path
    path: tuple[str, ...]
    call_src: str | None = field(default=None, compare=False)

    def signal(self, name):
        return ".".join((*self.path, name))


def hierarchy(graphs, units, top):
    """Visit occurrences from the selected root, keeping node IDs local to each definition."""
    roots = [key for key in graphs if key == top or key.endswith("." + top)]
    if len(roots) != 1:
        raise ValueError(f"expected one elaborated root for {top}")
    sites = {}

    def visit(key, path, src, ancestors):
        if key in ancestors or path in sites:
            raise ValueError(f"recursive or ambiguous occurrence at {path}")
        unit, _, _ = key.rpartition(".")
        if unit not in units:
            raise ValueError(f"missing Pyrope source for {key}")
        sites[path] = Site(key, units[unit], path, src)
        for child in graphs[key].children:
            target = child.get("definition")
            if target not in graphs:
                raise ValueError(
                    f"unresolved instance in {key}, check tool cat definition"
                )
            name = child["name"] or f"sub_{child['nid']}"
            visit(target, (*path, name), child["src"], ancestors | {key})

    visit(roots[0], (), None, set())
    return sites


def module_code(text, definition):
    """Keep absolute source coordinates while isolating a single module."""
    name = definition.rsplit(".", 1)[-1]
    code = mask_comments(text)
    heads = list(re.finditer(rf"\bmod\s+{re.escape(name)}\s*\(", code))
    if len(heads) != 1:
        return None
    head = heads[0]
    depth = 0
    for token in re.finditer(r"[{}]", code[head.end() :]):
        depth += 1 if token[0] == "{" else -1
        if not depth:
            prefix = re.sub(r"[^\n]", " ", code[: head.start()])
            return prefix + code[head.start() : head.end() + token.end()], head.end()
    return None


@dataclass(frozen=True)
class Candidate:
    site: Site
    reg: Register
    data: str
    guard: Register | None
    advance: Condition
    permit: Condition
    kind: str
    start: int
    stop: int
    after: str
    dtype: str
    bound_only: bool

    def edit(self, draw=None):
        replacement = self.after if draw is None else self.after.replace("0b?", draw)
        return self.start, self.stop, replacement

    def describe(self, source, top, text, samples):
        name = self.reg.name
        permit = render(self.permit) if self.guard else comparison(self.data, name)
        din = self.reg.data[1:] if port(self.reg.data) else name + ".din"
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

            def high(sample, term):
                value = sample[self.site.signal(term.lstrip("!"))]
                return bool(int(value, 0)) != term.startswith("!")

            def active(sample, condition):
                return all(
                    any(high(sample, term) for term in group) for group in condition
                )

            try:
                for sample in samples:
                    if self.reg.reset and high(sample, self.reg.reset[1:]):
                        continue
                    if not active(sample, self.advance):
                        continue
                    opens = (
                        active(sample, self.permit)
                        if self.guard
                        else (
                            int(sample[self.site.signal(din)], 0)
                            != int(sample[self.site.signal(name)], 0)
                        )
                    )
                    suppressed += int(not opens)
            except (ValueError, TypeError, KeyError):
                suppressed = None
        return {
            "file": str(source),
            "span": span,
            "declaration": self.reg.src,
            "occurrence": ".".join((top, *self.site.path)),
            "definition": self.site.definition,
            "register": name,
            "data_expression": self.data,
            "data_sample": self.site.signal(din),
            "stage": 0,
            "bits": [0, self.reg.bits - 1],
            "kind": self.kind,
            "hold_unless": render(self.advance) or "true",
            "open_when": permit,
            "reset_override": self.reg.reset[1:] if self.reg.reset else None,
            "guard_register": self.guard.name if self.guard else None,
            "suppressed_word_edges": suppressed,
            "bound_only": self.bound_only,
        }


def comparison(data, name):
    operand = data if re.fullmatch(IDENT, data) else f"({data})"
    return f"{operand} != {name}"


def write_expression(code, start, reg, graph):
    """Copy a complete single-line expression, leaving typing and evaluation to Pyrope."""
    prefix = code[code.rfind("\n", 0, start) + 1 : start].rstrip()
    if not reg.data or (prefix and not prefix.endswith("{")):
        return None
    assign = re.compile(rf"{reg.name}[ \t]*=([^}}\n]+)").match(code, start)
    if not assign or re.compile(r"\s*[+*^&|/.#%<>=!-]").match(code, assign.end()):
        return None
    data = assign[1].strip()
    # An operand must be an input, a register or a decimal literal. No
    # calls, control flow or side effects may move into a conditional arm
    # or execute a second time for an equal-data comparison.
    depth = 0
    for part in re.split(r"[+*^&|-]", data):
        atom = re.fullmatch(rf"([ (\t]*)({IDENT}|[0-9_]+)([ )\t]*)", part)
        if not atom:
            return None
        value = atom[2]
        if not (
            value[0].isdigit()
            or "$" + value in graph.readers
            or value in graph.registers
        ):
            return None
        depth += atom[1].count("(") - atom[3].count(")")
        if depth < 0:
            return None
    return (data, start + len(assign[0].rstrip())) if depth == 0 else None


def candidates(text, code, graph, site, compare_data, generated):
    """Use source spelling to locate a write to an elaborated register.

    An existing one-bit state on the same clock supplies a possible validity
    predicate. Its name is immaterial. The whole design proof checks the guess.
    """
    ambiguous = generated or bool(
        re.search(
            r"\b(auto[- ]?generated|do not edit|generated by)\b", text, re.IGNORECASE
        )
    )
    lines = code.splitlines()
    for reg in graph.registers.values():
        if not (reg.bits and reg.src and port(reg.clock)) or (
            reg.reset and not port(reg.reset)
        ):
            continue
        name = reg.name
        file, _, lineno = reg.src.rpartition(":")
        if (
            not lineno.isdigit()
            or not 1 <= int(lineno) <= len(lines)
            or Path(file).name != site.file.name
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
        expression = write_expression(code, start, reg, graph)
        if not expression:
            continue
        data, stop = expression
        if text[start:stop] != code[start:stop]:
            continue
        for flag in graph.registers.values():
            if (
                flag == reg
                or flag.bits != 1
                or flag.clock != reg.clock
                or flag.reset != reg.reset
            ):
                continue
            advance, valid = graph.condition(flag.enable), graph.condition(flag.data)
            if advance is None or not valid:
                continue
            terms = set(advance + valid)
            if not all(
                re.search(rf"\b{term.lstrip('!')}\s*:\s*Bool\b", code)
                for group in terms
                for term in group
            ):
                continue
            lhs = f"{name} = if {render(valid)} {{ {data} }} else {{ 0b? }}"
            a, b = start, stop
            if reg.enable == flag.enable:
                kind = "masked-load"
            elif set(graph.condition(reg.enable) or ()) == terms:
                # Remove only the exact elaborated conjunction around a sole write.
                head = re.search(
                    rf"(?m)^[ \t]*(?P<stmt>if\s+(?P<guard>{GUARD})\s*\{{\s*)\Z",
                    code[:start],
                )
                if not head or source_condition(head["guard"]) != terms:
                    continue
                tail = re.match(r"\s*\}(?!\s*else\b)", code[stop:])
                if not tail:
                    continue
                a, b = head.start("stmt"), stop + tail.end()
                if code[a:b] != text[a:b]:
                    continue
                if advance:
                    lhs = f"if {render(advance)} {{ {lhs} }}"
                kind = "mixed-guard"
            else:
                continue
            yield Candidate(
                site,
                reg,
                data,
                flag,
                advance,
                valid,
                kind,
                a,
                b,
                lhs,
                decl[1],
                bound_only,
            )
        if compare_data and (not reg.enable or port(reg.enable)):
            # D == Q is a required hold. Declaring an unknown there would
            # instead authorize an observable change to Q.
            lhs = f"if {comparison(data, name)} {{ {name} = {data} }}"
            yield Candidate(
                site,
                reg,
                data,
                None,
                graph.condition(reg.enable),
                (),
                "equal-data",
                start,
                stop,
                lhs,
                decl[1],
                bound_only,
            )


PROOF_OPTIONS = (
    "--set",
    "formal.effort=proof",
    "--set",
    "formal.lec.hier=false",
    "--set",
    "formal.lec.cones=false",
)


class Analysis:
    def __init__(self, args, work, isolated=None):
        self.args = args
        self.work = work
        self.entry = isolated or args.source
        self.root = self.entry.parent
        self.specialization = None
        tag = "specialized" if isolated else "reference"
        self.ref, self.graphs = self.compile(work, tag, self.entry, "off")
        self.sites = hierarchy(self.graphs, self.units, args.top)
        self.modules = {}
        for site in self.sites.values():
            if site.definition not in self.modules:
                self.modules[site.definition] = module_code(
                    self.sources[site.file], site.definition
                )

    def inventory(self, work, source):
        # Use the exact transitive import resolution of this compilation.
        # Recheck the bytes used by the compiler, including on every trial.
        inventories = list((work / "incr/scopes/compile").glob("*/inventory.json"))
        if len(inventories) != 1:
            raise ValueError(f"missing compile inventory in {work}")
        inventory = inventories[0]
        sources, units = {}, {}
        for unit in json.loads(inventory.read_text())["units"]:
            path = Path(unit["path"])
            if path.resolve() != path or not path.is_relative_to(source.parent):
                raise ValueError(
                    f"expected a local Pyrope import under {source.parent}: {path}"
                )
            rel = path.relative_to(source.parent)
            snapshot = inventory.parent / "pyrope" / unit["snapshot"]
            raw = snapshot.read_bytes()
            if raw != path.read_bytes():
                raise ValueError(f"source changed during compile: {path}")
            units[unit["name"]] = rel
            sources[rel] = raw.decode()
        if Path(source.name) not in sources:
            raise ValueError(f"missing root source in {inventory}")
        if source == self.entry:
            self.units, self.sources = units, sources
        elif units != self.units:
            raise ValueError("proposed sources changed the import bindings")

    def run(self, path, tag, *args):
        result = path / (tag + ".json")
        cmd = [self.args.lhd, *args, "--workdir", path / tag]
        if args[0] != "tool":
            cmd.extend(["--top", self.args.top, "--result-json", result])
        (path / (tag + ".cmd")).write_text(shlex.join(map(str, cmd)) + "\n")
        proc = subprocess.run(cmd, capture_output=True, text=True, check=False)
        log = path / (tag + ".log")
        log.write_text(proc.stdout + proc.stderr)
        if args[0] == "tool" and not proc.returncode:
            groups = defaultdict(list)
            for line in proc.stdout.splitlines():
                record = json.loads(line)
                groups[record["mod"]].append(record)
            return {name: Graph(records) for name, records in groups.items()}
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
                and report.get("status") == "pass"
                and proof.get("verdict") == "proven-full"
                and proof.get("bounded") is False
                and proof.get("trusted_definitions") == []
                and proof.get("ignored_memories") == []
                and isinstance(report.get("recipe"), list)
                and bool(report["recipe"])
                and all(
                    "trusted:0" in step.split()
                    for step in report["recipe"]
                    if step.startswith("pass.lec hierarchical ")
                )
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
        self.inventory(path / tag, source)
        graph = self.run(
            path, tag + "_cat", "tool", "cat", lg, "--diag-fmt", "jsonl", "--max", "0"
        )
        return lg, graph

    def named_call(self, child):
        parent = self.sites[child.path[:-1]]
        if not self.modules[parent.definition]:
            raise ValueError(f"cannot locate module {parent.definition}")
        code, _ = self.modules[parent.definition]
        call = rf"\bconst\s+{re.escape(child.path[-1])}\s*=\s*(?P<callee>{IDENT}(?:\.{IDENT})*)\s*\("
        matches = list(re.finditer(call, code))
        if len(matches) != 1 or not child.call_src:
            raise ValueError(f"no unique named call to {child.definition}")
        match = matches[0]
        line = code.count("\n", 0, match.start()) + 1
        if not child.call_src.endswith(f":{line}"):
            raise ValueError(f"call location mismatch for {child.definition}")
        return match

    def isolate(self, selected):
        """Give each selected path its own definitions in the proof copy only."""
        if any(re.search(r"\blhd_(occ|call)_", text) for text in self.sources.values()):
            raise ValueError("isolated module name collision")
        prefixes = {path[:n] for path in selected for n in range(1, len(path) + 1)}
        redirects, changes = defaultdict(list), defaultdict(list)
        names = {}
        for i, path in enumerate(sorted(prefixes)):
            child, parent = self.sites[path], self.sites[path[:-1]]
            call = self.named_call(child)
            callee = f"lhd_occ_{i}"
            names[path] = callee
            if child.file != parent.file:
                unit = child.file.relative_to(parent.file.parent).with_suffix("")
                callee = f"lhd_call_{i}"
                alias = f'const {callee} = import("{unit}.{names[path]}")\n'
                changes[parent.file].append((0, 0, alias))
            redirects[parent.path].append((*call.span("callee"), callee))
        for path, name in names.items():
            site = self.sites[path]
            module = self.modules[site.definition]
            if not module:
                raise ValueError(f"cannot isolate module {site.definition}")
            code, pos = module
            body = rewrite(self.sources[site.file][: len(code)], redirects[path])
            # A same-file caller must see the copy before it uses it.
            copy = f"\npub mod {name}(" + body[pos:] + "\n"
            changes[site.file].append((len(code), len(code), copy))

        folder = self.work / "isolated"
        changes[self.sites[()].file].extend(redirects[()])
        for rel, text in self.sources.items():
            target = folder / rel
            target.parent.mkdir(parents=True, exist_ok=True)
            target.write_text(rewrite(text, changes[rel]))
        isolated = Analysis(self.args, self.work, folder / self.entry.name)
        if self.units != isolated.units or self.sites.keys() != isolated.sites.keys():
            raise ValueError("isolation changed imports or instance paths")
        for path, site in self.sites.items():
            expected = site.definition
            if path in names:
                expected = expected.rpartition(".")[0] + "." + names[path]
            if isolated.sites[path].definition != expected:
                raise ValueError(f"unexpected isolated binding at {path}")
        self.specialization = self.run(
            self.work,
            "proof_specialization",
            "lec",
            "--ref",
            self.ref,
            "--impl",
            isolated.ref,
            *PROOF_OPTIONS,
        )
        if not self.specialization["full"]:
            raise ValueError("could not prove the unedited isolated hierarchy")
        # Compare actual proposals directly against the original hierarchy.
        isolated.ref = self.ref
        return isolated

    def materialize(self, folder, edits, draws=None):
        changes = defaultdict(list)
        for edit in edits:
            draw = draws.get(edit) if draws else None
            changes[edit.site.file].append(edit.edit(draw))
        # An independent primary input must reach the actual edited occurrence.
        # Thread it through named calls on the elaborated path, on both sides.
        for edit, name in (draws or {}).items():
            for level in range(len(edit.site.path) + 1):
                site = self.sites[edit.site.path[:level]]
                _, pos = self.modules[site.definition]
                changes[site.file].append((pos, pos, f"{name}:{edit.dtype}, "))
                if level == len(edit.site.path):
                    continue
                child = self.sites[edit.site.path[: level + 1]]
                match = self.named_call(child)
                changes[site.file].append(
                    (match.end(), match.end(), f"{name}={name}, ")
                )
        folder.mkdir()
        for rel, text in self.sources.items():
            target = folder / rel
            target.parent.mkdir(parents=True, exist_ok=True)
            target.write_text(rewrite(text, changes[rel]))
        return folder / self.entry.name

    def attempt(self, path, edits, proofs):
        path.mkdir()
        proposed = self.materialize(path / "src", edits)
        fills = [e for e in edits if e.guard]
        payloads = {e.site.signal(e.reg.name) for e in fills}
        # A payload cannot also be an exact guard. For a cycle try the
        # stronger, unconditional state relation and still run BMC.
        pairs = [
            e.site.signal(e.reg.name) + ":" + e.site.signal(e.guard.name)
            for e in fills
            if e.site.signal(e.guard.name) not in payloads
        ]
        settings = list(PROOF_OPTIONS)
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

        modes = ["off", "bypass", "keep"]
        if len(fills) > 1:
            # Keep may merge identical guards. Prove that implementation,
            # then expose a separate free choice for each proposed word.
            modes.append("split")
        for mode in modes:
            impl, graphs = self.compile(path, mode, proposed, mode)
            sites = hierarchy(graphs, self.units, self.args.top)
            if mode != "split":
                compare(mode, self.ref, impl)
            for edit in edits:
                if sites.get(edit.site.path) != edit.site:
                    raise ValueError(f"changed occurrence {edit.site.path}")
                graph = graphs[edit.site.definition]
                name = edit.reg.name
                reg = graph.registers.get(name)
                if not reg or reg.bits != edit.reg.bits or reg.reset != edit.reg.reset:
                    raise ValueError(f"lost register or reset on {name}")
                if (
                    edit.guard
                    and mode != "off"
                    and (
                        graph.optional(name) != (mode in ("keep", "split"))
                        or graph.condition(reg.enable) != edit.advance
                    )
                ):
                    raise ValueError(f"unexpected optional clock or hold on {name}")
                if not edit.guard and (not reg.enable or reg.enable == edit.reg.enable):
                    raise ValueError(f"no new required hold on {name}")
        if fills:
            compare("free", self.ref, impl, "--set", "formal.lec.free_bypass=true")
            if not any(
                re.search(rf"\bfree_bypass:{len(fills)}\b", step)
                for step in proofs["free"]["recipe"]
            ):
                raise ValueError(f"expected {len(fills)} independent clock choices")
            # 'x refinement alone does not prove safety for arbitrary new
            # data. Give each edit an independent, full-width input per tick.
            if any("lhd_draw_" in text for text in self.sources.values()):
                raise ValueError("independent data input name collision")
            names = {e: f"lhd_draw_{i}" for i, e in enumerate(fills)}

            def instrument(tag, changes):
                folder = path / tag
                folder.mkdir()
                source = self.materialize(folder / "src", changes, names)
                return self.compile(folder, "draw", source, "off")

            ref, _ = instrument("original", [])
            impl, graphs = instrument("modified", edits)
            for edit, name in names.items():
                for level in range(len(edit.site.path) + 1):
                    site = self.sites[edit.site.path[:level]]
                    if "$" + name not in graphs[site.definition].readers:
                        raise ValueError(
                            f"missing independent input on {site.definition}"
                        )
            compare("arbitrary_data", ref, impl)
        if any(p["verdict"] == "refuted-cex" and p["witness"] for p in proofs.values()):
            return False
        incomplete = [mode for mode, proof in proofs.items() if not proof["full"]]
        if incomplete:
            raise ValueError("missing unbounded proof for " + ", ".join(incomplete))
        return True

    def proposals(self):
        counts = Counter(site.definition for site in self.sites.values())
        for site in self.sites.values():
            module = self.modules[site.definition]
            if not module:
                continue
            shared = counts[site.definition] != 1 or any(
                not self.modules[self.sites[site.path[:i]].definition]
                for i in range(len(site.path))
            )
            yield from candidates(
                self.sources[site.file],
                module[0],
                self.graphs[site.definition],
                site,
                self.args.compare_data,
                self.args.generated or shared,
            )

    def proposal_key(self, edit):
        return (
            edit.site.path,
            edit.reg.name,
            edit.reg.bits,
            edit.dtype,
            edit.guard.name if edit.guard else None,
            edit.advance,
            edit.permit,
            edit.kind,
            self.sources[edit.site.file][edit.start : edit.stop],
            edit.after,
        )

    def analyze(self, samples):
        records, accepted = [], []
        previous_fill = any(
            re.search(r"\b0[us]?[bB][01_?]*\?", mask_comments(text), re.IGNORECASE)
            for text in self.sources.values()
        )
        engine = self
        selected = set()
        isolated = defaultdict(list)
        for name in self.args.prove_occurrence:
            top, *parts = name.split(".")
            path = tuple(parts)
            if (
                top != self.args.top
                or not parts
                or path not in self.sites
                or path in selected
            ):
                raise ValueError(
                    f"expected a distinct named occurrence below {self.args.top}: {name}"
                )
            selected.add(path)
        if selected and not previous_fill and not self.args.generated:
            engine = self.isolate(selected)
            for candidate in engine.proposals():
                if candidate.site.path in selected:
                    isolated[engine.proposal_key(candidate)].append(candidate)
        for edit in self.proposals():
            rel = edit.site.file
            row = edit.describe(
                self.root / rel, self.args.top, self.sources[rel], samples
            )
            records.append(row)
            if selected:
                row.update(bound_only=True, status="bound-only")
                if edit.site.path not in selected or engine is self:
                    continue
                matches = isolated[self.proposal_key(edit)]
                if len(matches) != 1:
                    row.update(
                        status="inconclusive", reason="isolated source does not match"
                    )
                    continue
                edit = matches[0]
                row["isolated_definition"] = edit.site.definition
            if edit.bound_only or previous_fill:
                # A previous fill in the reference could otherwise mask a
                # conflicting second edit through asymmetric X refinement.
                row["bound_only"] = True
                row["status"] = "bound-only"
                continue
            if any(
                e.site == edit.site and e.reg.name == edit.reg.name for e in accepted
            ):
                row["status"] = "alternative"
                continue
            trial = self.work / f"candidate_{len(records)}"
            trial.mkdir()
            try:
                row["single"] = {}
                if not engine.attempt(trial / "single", [edit], row["single"]):
                    row["status"] = "rejected"
                    continue
                if accepted:
                    row["joint"] = {}
                    if not engine.attempt(
                        trial / "joint", [*accepted, edit], row["joint"]
                    ):
                        row["status"] = "rejected-joint"
                        continue
                accepted.append(edit)
                row["status"] = "proven-occurrence" if selected else "accepted"
                row["proposal"] = edit.after
            except ValueError as error:
                row.update(status="inconclusive", reason=str(error))
        output = self.work / "suggested"
        self.materialize(output, [] if selected else accepted)
        with (self.work / "suggestion.diff").open("w") as diff:
            for rel, text in sorted(self.sources.items()):
                updated = (output / rel).read_bytes().decode()
                diff.writelines(
                    difflib.unified_diff(
                        text.splitlines(True),
                        updated.splitlines(True),
                        "a/" + str(rel),
                        "b/" + str(rel),
                    )
                )
        return records


def fingerprints(paths):
    return {str(path): digest(path) for path in paths if path is not None}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument(
        "source", type=Path, help="Pyrope entry file with local imports"
    )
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
        "--prove-occurrence",
        action="append",
        default=[],
        metavar="TOP.PATH",
        help="prove selected named instances in a private copy, without emitting edits (repeatable)",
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
            "prove_occurrence": args.prove_occurrence,
        }
        if args.check:
            previous = json.loads(report.read_text())
            imports = previous["inputs"].get("imports", {})
            inputs["imports"] = {
                file: digest(Path(file)) if Path(file).is_file() else None
                for file in imports
            }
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
        inputs["imports"] = {
            str(analysis.root / rel): hashlib.sha256(text.encode()).hexdigest()
            for rel, text in analysis.sources.items()
            if analysis.root / rel != args.source
        }
        if (
            hashlib.sha256(
                analysis.sources[Path(args.source.name)].encode()
            ).hexdigest()
            != inputs["sha256"][str(args.source)]
        ):
            parser.error("entry source changed during compilation")
        records = analysis.analyze(samples)
        if inputs["sha256"] != fingerprints(files) or inputs["imports"] != fingerprints(
            map(Path, inputs["imports"])
        ):
            parser.error("inputs changed during proof")
        artifacts = [
            work / "suggestion.diff",
            *(work / "suggested" / rel for rel in analysis.sources),
            *work.glob("candidate_*/*/proof_*.json"),
            *work.glob("candidate_*/*/src/**/*.prp"),
            *work.glob("candidate_*/*/*/src/**/*.prp"),
        ]
        result = {
            "tool": "clock_suggest",
            "inputs": inputs,
            "run": str(work),
            "candidates": records,
            "scope": "whole design after reset, all outputs every cycle, unbounded proofs only",
        }
        if analysis.specialization:
            result["specialization"] = analysis.specialization
            artifacts.append(work / "proof_specialization.json")
            artifacts.extend(work / "isolated" / rel for rel in analysis.sources)
        result["artifacts"] = fingerprints(artifacts)
        temp = work / "report.json"
        temp.write_text(json.dumps(result, indent=2) + "\n")
        temp.replace(report)
        print(report)
        print(work / "suggestion.diff")
    except (KeyError, ValueError, OSError) as error:
        parser.error(str(error))


if __name__ == "__main__":
    main()
