#!/usr/bin/env python3
# This file is distributed under the BSD 3-Clause License. See LICENSE for details.
"""Verilog high impedance and shared nets, checked against something the reader did not produce.

A fixture NAME.sv holds small top modules, and NAME_ref.prp a handwritten Pyrope model of each, with `0ub?` on every bit
that is released or in conflict. A `// wrong: TEXT` comment in a model gives one more model, with TEXT as that line.
Headers of a fixture: `// :set: K=V` is a setting for each compile, `// :not_icarus: TOP` a module that Icarus cannot parse
or that keeps a z where lhd does not.

  models F.sv...        LEC proves source and model equal in both directions with formal.lec.impl_x=free, so they are
                        unknown on the same inputs, and refutes every wrong model. The saved ln: gives the same Verilog
                        with verilog_origin cleared; a module with state proves its exported Pyrope instead. With
                        LHD_EXTERNAL_SIM=1, Icarus compares the source with the emitted Verilog on every input.
  forms F.sv:TOP...     The source, its ln:, lg: and exported Pyrope give the same verdicts as the LEC reference: they
                        accept the model with every unknown bit 0, and with every one 1, and refute a wrong model. The
                        mapped netlist proves too.
  known F.sv            Known outputs: `lhd sim` runs F_tb.prp on the lg: of the fixture.
  origin F.sv           The control of the ln: check: a source that needs verilog_origin fails once it is cleared.
  rejects F.sv...       Each file has `// :code: CODE` and `// :message: REGEX`. The compile fails with that error, or
                        with `// :warning:` instead of `// :message:`, passes with that warning. `// :slang: ARG` passes
                        ARG to slang.
"""

import concurrent.futures
import json
import os
import pathlib
import random
import re
import shutil
import subprocess
import sys

LHD = os.path.abspath(os.environ.get("LHD", "lhd/lhd"))
WORK = pathlib.Path(os.environ.get("TEST_TMPDIR", "."), "release").absolute()
POOL = concurrent.futures.ThreadPoolExecutor(8)
EXTERNAL = bool(os.environ.get("LHD_EXTERNAL_SIM"))


class Fail(Exception):
    pass


def run(cmd, log, ok=(0,)):
    with open(log, "w") as out:
        code = subprocess.run([str(c) for c in cmd], stdout=out, stderr=subprocess.STDOUT).returncode
    if ok and code not in ok:
        raise Fail(f"exit {code}: {' '.join(str(c) for c in cmd)}\n{pathlib.Path(log).read_text()[-2000:]}")
    return code


def headers(path, key):
    return re.findall(rf"^//\s*:{key}:\s*(.*\S)", pathlib.Path(path).read_text(), re.M)


class Fixture:
    def __init__(self, path):
        self.sv = pathlib.Path(path)
        self.name = self.sv.stem
        self.dir = WORK / self.name
        shutil.rmtree(self.dir, ignore_errors=True)
        self.dir.mkdir(parents=True)
        self.settings = [x for s in headers(path, "set") for x in ("--set", s)]
        self.models = {}  # top -> the text of its model
        ref = self.sv.with_name(self.name + "_ref.prp")
        if ref.exists():
            for text in re.split(r"^(?=pub (?:mod|comb) )", ref.read_text(), flags=re.M)[1:]:
                self.models[re.match(r"pub \w+ (\w+)", text)[1]] = text
        missing = set(self.models) - set(re.findall(r"^module (\w+)", self.sv.read_text(), re.M))
        if missing:
            raise Fail(f"{ref}: no module for {sorted(missing)}")

    def compile(self):
        """Every form lhd stores the fixture in, all modules at once."""
        cmd = [LHD, "compile", self.sv, "--reader", "slang", *self.settings, "--workdir", self.dir / "w", "-q"]
        for kind in ("ln", "lg", "pyrope", "verilog"):
            cmd += ["--emit-dir", f"{kind}:{self.dir / kind}/"]
        run(cmd, self.dir / "compile.log")
        return self

    def has_state(self, top):
        text = self.models.get(top) or (self.dir / "pyrope" / f"{top}.prp").read_text()  # a child has no model
        return re.search(r"^\s*reg ", text, re.M) is not None

    def equal(self, top):
        """The verdict of an equal model. The induction does not know which words of a memory are unknown."""
        return "proven-full|proven-bounded" if re.search(r"^\s*reg \w+:\[", self.models[top], re.M) else "proven-full"

    def right(self, top):
        return re.sub(r"\s*// wrong: .*", "", self.models[top])

    def wrong(self, top):
        """The model once per wrong line."""
        lines = self.models[top].split("\n")
        out = []
        for at, line in enumerate(lines):
            if m := re.match(r"(\s*).*// wrong: (.*)", line):
                out.append(re.sub(r"\s*// wrong: .*", "", "\n".join([*lines[:at], m[1] + m[2], *lines[at + 1 :]])))
        if not out:
            raise Fail(f"{self.name}: the model {top} has no wrong line")
        return out

    def write(self, name, text):
        path = self.dir / name
        path.write_text(text)
        return path


def lec(fix, tag, ref, impl, *extra):
    """The verdict of one proof."""
    out = fix.dir / f"lec_{tag}"
    result = fix.dir / f"lec_{tag}.json"
    cmd = [LHD, "lec", "--ref", ref, "--impl", impl, "--set", "formal.effort=proof", "--set", "formal.simfail=false"]
    run([*cmd, *fix.settings, *extra, "--workdir", out, "--result-json", result], f"{out}.log", ok=())
    verdict = json.loads(result.read_text()).get("lec", {}).get("verdict") if result.exists() else None
    shutil.rmtree(out, ignore_errors=True)
    return verdict, f"{out}.log"


def expect(fix, tag, want, ref, impl, *extra):
    verdict, log = lec(fix, tag, ref, impl, *extra)
    if verdict not in want.split("|"):
        raise Fail(f"{fix.name} {tag}: {verdict}, expected {want}\n{pathlib.Path(log).read_text()[-1500:]}")


# ── models ──────────────────────────────────────────────────────────────────────────────────────────────────────────


def check_models(fix):
    free = ("--set", "formal.lec.impl_x=free")
    saved = f"lg:{fix.dir / 'lg'}/"  # what the first proof of each top reads from the source, without starting slang again
    jobs = []
    for top in fix.models:
        good = fix.write(f"{top}.prp", fix.right(top))
        jobs.append((fix, f"{top}.source", fix.equal(top), good, fix.sv, "--top", top, *free))
        jobs.append((fix, f"{top}.model", fix.equal(top), saved, good, "--top", top, *free))
        for n, text in enumerate(fix.wrong(top)):
            bad = fix.write(f"{top}_wrong{n}.prp", text)
            jobs.append((fix, f"{top}.wrong{n}", "refuted-cex", saved, bad, "--top", top))
        if fix.has_state(top):
            jobs.append((fix, f"{top}.pyrope", fix.equal(top), fix.dir / "pyrope" / f"{top}.prp", saved, "--top", top, *free))
    return [POOL.submit(expect, *job) for job in jobs]


def check_origin(fix):
    """The saved ln: of the combinational units, with and without the flag. unit_kind is `comb` in both, because the
    upass runner skips a reloaded `mod`."""
    printed = []
    for origin in ("true", "false"):
        where = fix.dir / f"ln_{origin}"
        shutil.copytree(fix.dir / "ln", where)
        manifest = json.loads((where / "manifest.json").read_text())
        for unit in manifest["units"]:
            if fix.has_state(unit["name"]):
                continue
            unit["verilog_origin"] = origin == "true"
            unit["unit_kind"] = "comb"
        (where / "manifest.json").write_text(json.dumps(manifest))
        out = fix.dir / f"from_ln_{origin}"
        run([LHD, "compile", f"ln:{where}/", "--emit-dir", f"verilog:{out}/", "--workdir", fix.dir / f"wln_{origin}", "-q"],
            fix.dir / f"from_ln_{origin}.log")
        printed.append({p.name: p.read_text() for p in out.glob("*.v")})
    if printed[0] != printed[1] or not printed[0]:
        names = sorted(n for n in printed[0] if printed[0][n] != printed[1].get(n))
        raise Fail(f"{fix.name}: clearing verilog_origin changes the Verilog of {names}")


def ports_of(verilog, top):
    """[(direction, name, width)] of a module lhd printed: one port per line."""
    head = re.search(rf"^module {top}\(\n(.*?)\n\);", verilog, re.M | re.S)
    out = []
    for line in head[1].split("\n"):
        m = re.fullmatch(r"\s*,?(input|output|inout)\s+(?:reg\s+)?(?:signed\s+)?(?:\[(\d+):0\]\s*)?(\w+)\s*", line)
        if m is None:
            raise Fail(f"cannot read the port `{line}` of {top}")
        out.append((m[1], m[3], int(m[2] or 0) + 1))
    return out


def bench(top, ports, vectors, width, clocked):
    """Applies each vector and prints every output. The pins of an inout get a value and an enable."""
    fields, wires = [], []
    for direction, name, bits in ports:
        if direction == "input":
            wires.append(f"reg [{bits - 1}:0] {name};")
            if name != "clk":
                fields.append(name)
        elif direction == "output":
            wires.append(f"wire [{bits - 1}:0] {name};")
        else:
            wires.append(f"wire [{bits - 1}:0] {name}; reg [{bits - 1}:0] {name}__v, {name}__e;")
            wires += [f"assign {name}[{i}] = {name}__e[{i}] ? {name}__v[{i}] : 1'bz;" for i in range(bits)]
            fields += [f"{name}__v", f"{name}__e"]
    seen = [name for direction, name, _ in ports if direction != "input"]
    show = f'$display("{" ".join("%b" for _ in seen)}", {", ".join(seen)});'
    tick = f"clk = 1; #5 {show} clk = 0; #5" if clocked else ""
    return "\n".join([
        "module tb__;", *wires, f"{top} dut__(.*);", f"reg [{width - 1}:0] mem__[0:{len(vectors) - 1}]; integer at__;",
        "initial begin", '$readmemh("vectors", mem__);', "clk = 0; #5" if clocked else "",
        f"for (at__ = 0; at__ < {len(vectors)}; at__ = at__ + 1) begin {{{', '.join(fields)}}} = mem__[at__]; #5 {show} {tick}; end",
        "end", "endmodule", ""])


def simulate(fix, top):
    """A source 0 or 1 stays, and a source z stays z. A source x may become anything. Where a pin of the top floats, only
    the pins are compared: lhd counts the outside of a pin as driving."""
    printed = "".join(p.read_text() for p in sorted((fix.dir / "verilog").glob("*.v")))
    ports = ports_of(printed, top)
    clocked = any(name == "clk" for _, name, _ in ports)
    width = sum(bits * (2 if direction == "inout" else 1) for direction, name, bits in ports if direction != "output" and name != "clk")
    if width <= 12 and not clocked:
        vectors = range(1 << width)
    else:
        rng = random.Random(top)
        vectors = [rng.getrandbits(width) for _ in range(3000)]
    traces = []
    source = fix.sv.read_text()
    for skipped in headers(fix.sv, "not_icarus"):
        source = re.sub(rf"^module {skipped}\b.*?^endmodule", "", source, flags=re.M | re.S)
    for side, text in (("source", source), ("printed", printed)):
        at = fix.dir / f"sim_{top}_{side}"
        at.mkdir()
        (at / "vectors").write_text("".join(f"{v:x}\n" for v in vectors))
        (at / "dut.sv").write_text(text)
        (at / "tb.sv").write_text(bench(top, ports, vectors, width, clocked))
        run(["iverilog", "-g2012", "-s", "tb__", "-o", at / "sim", at / "tb.sv", at / "dut.sv"], at / "build.log")
        with open(at / "trace", "w") as out:
            subprocess.run(["vvp", "-n", "sim"], cwd=at, stdout=out, stderr=subprocess.STDOUT, check=True)
        traces.append((at / "trace").read_text().splitlines())
    source, impl = traces
    steps = 2 if clocked else 1
    if len(source) != len(vectors) * steps or len(impl) != len(source):
        raise Fail(f"{fix.name} {top}: {len(source)} and {len(impl)} lines for {len(vectors)} vectors")
    seen = [direction for direction, _, _ in ports if direction != "input"]
    for n, (s, i) in enumerate(zip(source, impl)):
        words = list(zip(seen, s.split(), i.split()))
        floats = any(direction == "inout" and "z" in word for direction, word, _ in words)
        if any(a != b for direction, *pair in words if direction == "inout" or not floats for a, b in zip(*pair) if a != "x"):
            raise Fail(f"{fix.name} {top}: input {vectors[n // steps]:x} gives {s} in the source and {i} in the Verilog of lhd")
    if not any(c in "01" for line in source for c in line):
        raise Fail(f"{fix.name} {top}: the source never gives a known output")


def models(paths):
    jobs = []
    for path in paths:
        fix = Fixture(path).compile()
        skipped = headers(path, "not_icarus")
        jobs += check_models(fix)
        jobs.append(POOL.submit(check_origin, fix))
        if EXTERNAL:
            jobs += [POOL.submit(simulate, fix, top) for top in fix.models if top not in skipped]
    return jobs


# ── the other checks ────────────────────────────────────────────────────────────────────────────────────────────────


def forms(designs):
    liberty = pathlib.Path(os.environ.get("LHDFAKE2N", "tech/lhdfake2n/base"), "cells.lib").absolute()
    cells = WORK / "cells"
    WORK.mkdir(parents=True, exist_ok=True)
    run([LHD, "pass", "liberty", "gensim", liberty, "--emit-dir", f"lg:{cells}", "--workdir", WORK / "gensim", "-q"], WORK / "gensim.log")
    fixtures, jobs = {}, []

    def netlist(fix, top):
        net = fix.dir / f"{top}_net.v"
        run([LHD, "synth", fix.sv, "--reader", "slang", "--top", top, *fix.settings, "--set", f"synth.liberty={liberty}", "--emit",
             f"verilog:{net}", "--workdir", fix.dir / f"synth_{top}", "-q"], fix.dir / f"{top}_synth.log")
        expect(fix, f"{top}.netlist", "proven-full", fix.sv, net, "--top", top, "--lib", f"lg:{cells}")
        shutil.rmtree(fix.dir / f"synth_{top}")

    for design in designs:
        path, top = design.rsplit(":", 1)
        fix = fixtures.get(path) or fixtures.setdefault(path, Fixture(path).compile())
        right = fix.right(top)
        # An unknown bit accepts both values: a reference that lost one refutes the other.
        impls = {}
        for digit in "01":
            # A raw register keeps its unknown power-on value: without a reset it takes no other one.
            text = "\n".join(line if "reset_pin=false" in line else re.sub(r"0ub[01?]*\?[01?]*", lambda m: m[0].replace("?", digit), line)
                             for line in right.split("\n"))
            impls[f"legal{digit}"] = ("proven-full", fix.write(f"{top}_legal{digit}.prp", text))
        impls["wrong"] = ("refuted-cex", fix.write(f"{top}_wrong.prp", fix.wrong(top)[0]))
        refs = {"verilog": fix.sv, "ln": f"ln:{fix.dir / 'ln'}/", "lg": f"lg:{fix.dir / 'lg'}/", "pyrope": f"pyrope:{fix.dir / 'pyrope' / top}.prp"}
        for form, ref in refs.items():
            for kind, (want, impl) in impls.items():
                jobs.append(POOL.submit(expect, fix, f"{top}.{form}.{kind}", want, ref, impl, "--top", top))
        jobs.append(POOL.submit(netlist, fix, top))
    return jobs


def known(paths):
    def one(path):
        fix = Fixture(path).compile()
        result = fix.dir / "sim.json"
        log = fix.dir / "sim.log"
        run([LHD, "sim", f"lg:{fix.dir / 'lg'}", fix.sv.with_name(fix.name + "_tb.prp"), "--workdir", fix.dir / "sim", "--result-json", result, "-q"],
            log, ok=())
        tests = json.loads(result.read_text()).get("tests", []) if result.exists() else []
        if not tests or any(t.get("status") != "pass" for t in tests):
            raise Fail(f"{fix.name}: expected passing tests, got {json.dumps(tests)[:1500]}\n{log.read_text()[-1500:]}")

    return [POOL.submit(one, path) for path in paths]


def origin(paths):
    def one(path):
        fix = Fixture(path).compile()
        try:
            check_origin(fix)
        except Fail as failure:
            if "`~` needs an operand of known type" in str(failure):
                return
            raise
        raise Fail(f"{path}: compiles with verilog_origin cleared, so this check cannot see a construct that needs the flag")

    return [POOL.submit(one, path) for path in paths]


def rejects(paths):
    def one(path):
        name = pathlib.Path(path).stem
        at = WORK / name
        at.mkdir(parents=True)
        settings = [x for s in headers(path, "set") for x in ("--set", s)]
        code = run([LHD, "compile", "--reader", "slang", *settings, "--emit", f"verilog:{at / 'out.v'}", "--emit",
                    f"diagnostics:{at / 'diag.jsonl'}", "--workdir", at / "w", "-q", "--", *headers(path, "slang"), path], at / "log", ok=())
        # An uncrashed compile error exits with 6 or 7.
        warns = headers(path, "warning")
        messages = warns or headers(path, "message")
        codes = headers(path, "code")
        if len(codes) != 1 or not messages:
            raise Fail(f"{path}: needs one :code: header and a :message: or a :warning:")
        if code not in ((0,) if warns else (6, 7)):
            raise Fail(f"{name}: exit {code}\n{(at / 'log').read_text()[-1500:]}")
        severity = "warning" if warns else "error"
        diags = [json.loads(line) for line in (at / "diag.jsonl").read_text().splitlines() if line.strip()]
        found = [d.get("message", "") for d in diags if d.get("severity") == severity and d.get("code") == codes[0]]
        for want in messages:
            if not any(re.search(want, m) for m in found):
                raise Fail(f"{name}: no {severity} {codes[0]} matches `{want}`: {[(d.get('code'), d.get('message')) for d in diags]}")
        if not warns and (at / "out.v").exists():
            raise Fail(f"{name}: a refused design left an output")

    return [POOL.submit(one, path) for path in paths]


def main():
    mode, *args = sys.argv[1:]
    shutil.rmtree(WORK, ignore_errors=True)
    if EXTERNAL and mode == "models":
        for tool in ("iverilog", "vvp"):
            if shutil.which(tool) is None:
                raise Fail(f"LHD_EXTERNAL_SIM is set but {tool} is not on PATH")
    jobs = {"models": models, "forms": forms, "known": known, "origin": origin, "rejects": rejects}[mode](args)
    failed = 0
    for job in concurrent.futures.as_completed(jobs):
        if (error := job.exception()) is not None:
            failed += 1
            print(f"FAIL: {error}" if isinstance(error, Fail) else f"FAIL: {error!r}", file=sys.stderr)
    if mode == "models" and not EXTERNAL:
        print("note: external-simulator leg skipped (set LHD_EXTERNAL_SIM=1)")
    print(f"{'FAILED' if failed else 'PASSED'}: {mode}, {len(jobs) - failed} of {len(jobs)} checks")
    return 1 if failed else 0


if __name__ == "__main__":
    try:
        sys.exit(main())
    except Fail as failure:
        sys.exit(f"FAIL: {failure}")
