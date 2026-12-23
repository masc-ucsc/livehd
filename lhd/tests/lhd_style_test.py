#!/usr/bin/env python3
# This file is distributed under the BSD 3-Clause License. See LICENSE for details.
"""Source-only style regressions: whole blocks, evidence, recovery, and CLI."""
import json
import os
from pathlib import Path
import subprocess
import tempfile

LHD = os.path.abspath(os.environ.get("LHD", "lhd/lhd"))


with tempfile.TemporaryDirectory(prefix="lhd_style_", dir=os.environ.get("TEST_TMPDIR")) as work:
    root = Path(work)
    serial = 0

    def run_many(sources, *flags, partial=False, min_repeats=3, rule=None):
        """Analyze independent files together; retain per-file diagnostics/checks."""
        global serial
        paths = []
        for source in sources:
            serial += 1
            path = root / f"case_{serial}.prp"
            path.write_text(source)
            paths.append(path)
        threshold = [] if min_repeats is None else ["--min-repeats", str(min_repeats)]
        proc = subprocess.run([LHD, "pyrope", "style", *map(str, paths), "--diag-fmt", "json", *threshold, *flags],
                              text=True, capture_output=True, timeout=30)
        assert proc.returncode in (0, 2), proc.stderr
        codes_all = {"likely-unrolled-loop", "repeated-code", "whole-tuple-copy", "flattened-bundle-arguments",
                     "single-destination-conditional", "hardcoded-reset", "reset-port-type", "clock-port-type", "unneeded-backtick",
                     "narrow-scoped-mut", "compact-bit-packing", "redundant-alias", "register-order"}
        codes = {"likely-unrolled-loop", "repeated-code"}
        if rule == "all":
            codes |= {"whole-tuple-copy", "flattened-bundle-arguments", "single-destination-conditional"}
        elif rule:
            codes = {rule}
        # A file with no suggestions prints nothing (no summary), so records are
        # attributed to files by their own file reference.
        def owner(record):
            if record.get("attrs", {}).get("file"):
                return record["attrs"]["file"]
            for span in [record.get("span")] + [n.get("span") for n in record.get("notes", [])]:
                if span:
                    return span["file"]
            raise AssertionError(record)

        by_file = {str(p): [] for p in paths}
        for line in proc.stderr.splitlines():
            record = json.loads(line)
            assert owner(record) in by_file, record
            by_file[owner(record)].append(record)
        results = []
        for path, source in zip(paths, sources):
            records = by_file[str(path)]
            summaries = [r for r in records if r["code"] == "style-summary"]
            assert len(summaries) <= 1, records
            assert bool(summaries) == any(r["code"] in codes_all for r in records), records
            assert any(r["code"] == "partial-analysis" for r in records) == partial, records
            assert path.read_text() == source, "style must not rewrite input"
            results.append(([r for r in records if r["code"] in codes], records, path))
        # Exit 2 iff any file reported a suggestion (scripts test `$? -ne 0`).
        any_suggestion = any(int(r["attrs"]["total_findings"]) > 0 for _, recs, _ in results for r in recs
                             if r["code"] == "style-summary")
        assert proc.returncode == (2 if any_suggestion else 0), (proc.returncode, proc.stderr)
        return results

    def run(source, *flags, **kwargs):
        return run_many([source], *flags, **kwargs)[0]

    # The default starts reporting at seven copies; smaller explicit thresholds
    # remain supported for the detailed detection fixtures below.
    for copies in (6, 7):
        repeated = "\n".join(f"const lane{i} = data[{i}]" for i in range(copies))
        findings, _, _ = run(repeated, min_repeats=None)
        assert len(findings) == (1 if copies == 7 else 0), findings

    # Three sibling statements are one iteration, including a multi-line if.
    # The generated temporary numbers advance by two, slice offsets by eight.
    def block(i):
        return (f"  const t{2*i} = data#[{8*i}..={8*i+7}]\n"
                f"  const t{2*i+1} = t{2*i} + 1\n"
                f"  if enabled {{\n    out[{i}] = t{2*i+1}\n  }}\n")

    source = "comb f() -> () {\n" + "  // copy boundary\n".join(block(i) for i in range(4)) + "}\n"
    findings, _, _ = run(source)
    assert len(findings) == 1, findings
    f = findings[0]
    assert f["attrs"]["statements_per_copy"] == "3", f
    assert f["attrs"]["repetitions"] == "4", f
    assert f["span"]["start_line"] == 2 and f["span"]["end_line"] == 24, f
    assert "data#[" in f["attrs"]["template"] and "if enabled" in f["attrs"]["template"], f
    assert "(8 * i)" in f["attrs"]["progression"], f
    assert "(2 * i)" in f["attrs"]["progression"], f
    assert not run(source, "--max-block-statements", "2")[0]
    assert not run(source, "--min-repeats", "5")[0]

    # Decimal/hex spellings match by value; widths and fixed slice bounds stay.
    scalar = "\n".join(f"const walk_{i}__w1 = Unsigned(ptr#[0..=8] == {i if i < 64 else hex(i)})"
                       for i in range(60, 68)) + "\n"
    findings, _, _ = run(scalar)
    assert len(findings) == 1 and findings[0]["attrs"]["repetitions"] == "8", findings
    assert "ptr#[0..=8]" in findings[0]["attrs"]["template"], findings
    assert "walk_{p0}__w1" in findings[0]["attrs"]["template"], findings

    # Statement boundaries, not source lines; formatting/comments do not matter.
    semis = "const lane0 = data[0]; const lane1=data[1]; /* gap */ const lane2 = data[2]\n"
    findings, _, _ = run(semis)
    assert len(findings) == 1 and findings[0]["attrs"]["repetitions"] == "3", findings

    # Nested repeated statement bodies count as whole subtrees.
    nested = "\n".join(f"if enabled {{\n  out[{i}] = data[{i}]\n  valid[{i}] = true\n}}" for i in range(3))
    findings, _, _ = run(nested)
    assert len(findings) == 1 and findings[0]["attrs"]["statements_per_copy"] == "1", findings
    assert "valid[" in findings[0]["attrs"]["template"], findings

    # Distinct module ports cannot become a loop index without changing the IO.
    # Check inputs, outputs, ref arguments, nested bodies, and all lambda kinds.
    interface_cases = []
    for kind in ("comb", "mod", "pipe[1]", "fluid"):
        timing = "@[0]" if kind == "mod" else ""
        ports = ", ".join(f"io_foo{i}:U8" for i in range(1, 4))
        inputs = "\n".join(f"const lane{i} = io_foo{i} + {i}" for i in range(1, 4))
        outputs = "\n".join(f"io_foo{i} = data#[{i}]" for i in range(1, 4))
        interface_cases.append(f"{kind} f({ports}) -> () {{\n{inputs}\n}}\n")
        out_ports = ", ".join(f"io_foo{i}:U8{timing}" for i in range(1, 4))
        interface_cases.append(f"{kind} f(data:U8) -> ({out_ports}) {{\n{outputs}\n}}\n")
        interface_cases.append(f"{kind} f({ports}) -> () {{\nif true {{\n{inputs}\n}}\n}}\n")
    for case_source, (findings, _, _) in zip(interface_cases, run_many(interface_cases)):
        assert not findings, case_source
    ref_ports = ", ".join(f"ref io_foo{i}:U8" for i in range(1, 4))
    assert not run(f"comb f({ref_ports}) -> () {{\n{outputs}\n}}\n")[0]
    assert not run(f"comb outer({ports}) -> () {{\ncomb inner() -> () {{\n{inputs}\n}}\n}}\n")[0]

    # The same port may still be indexed; its numeric suffix stays literal.
    indexed = "\n".join(f"out2#[{i}] = io_foo1#[{i}]" for i in range(3))
    findings, _, _ = run(f"comb f(io_foo1:U8) -> (out2:U3) {{\n{indexed}\n}}\n")
    assert len(findings) == 1 and findings[0]["code"] == "likely-unrolled-loop", findings
    assert "out2#[{p0}] = io_foo1#[{p0}]" in findings[0]["attrs"]["template"], findings

    # IO names are scoped, not inferred from a naming convention or collected
    # globally. Unrelated locals, including names used in defaults, still vary.
    locals_source = "\n".join(f"const io_foo{i} = {i}" for i in range(1, 4))
    for prefix in ("", f"comb other({ports}) -> () {{}}\n"):
        findings, _, _ = run(prefix + f"comb f() -> () {{\n{locals_source}\n}}\n")
        assert len(findings) == 1, findings
    findings, _, _ = run(f"comb f(data:U8=io_foo1) -> () {{\n{locals_source}\n}}\n")
    assert len(findings) == 1, findings

    # Comparing entire lambda statements must also preserve their interfaces.
    modules = "\n".join(f"comb f{i}(io_foo{i}:U8) -> () {{}}" for i in range(1, 4))
    assert not run(modules)[0]

    # After an import, Tree-sitter may put the module body beside its lambda
    # signature. RenameTable's output adapter must still keep exact IO names.
    imported = 'const table = import("rename_table.rename_table")\n\n'
    out_ports = ", ".join(f"io_readPorts_{i}_data:U8@[]" for i in range(3))
    adapter = "\n".join(f"io_readPorts_{i}_data = data#[{8*i} ..+ 8]" for i in range(3))
    for gap in (" ", " // output adapter\n"):
        assert not run(imported + f"pub mod RenameTable(data:U24) -> ({out_ports}){gap}{{\n{adapter}\n}}\n")[0]
    assert not run(imported + f"comb f({ports}) -> () {{\n{inputs}\n}}\n")[0]
    findings, _, _ = run(imported + f"comb f(io_foo1:U8) -> (out2:U3) {{\n{indexed}\n}}\n")
    assert len(findings) == 1 and "io_foo1#[{p0}]" in findings[0]["attrs"]["template"], findings
    # Attaching a body must not leak its ports into a following module.
    findings, _, _ = run(imported + f"comb f({ports}) -> () {{\n{inputs}\n}}\n"
                        + f"comb g() -> () {{\n{locals_source}\n}}\n")
    assert len(findings) == 1 and "const io_foo{p0}" in findings[0]["attrs"]["template"], findings

    # Constant copies are lower-specificity repetition, not inferred unrolling.
    findings, _, _ = run("out = data\n" * 4)
    assert len(findings) == 1 and findings[0]["code"] == "repeated-code", findings

    findings, _, _ = run("\n".join(f"wrap out[{i}] = data[{i}]" for i in range(3)))
    assert len(findings) == 1 and findings[0]["attrs"]["template"].startswith("wrap "), findings

    # Alternating strides distinguish a two-statement block even when every
    # individual statement has the same normalized syntax shape.
    alternating = "\n".join(f"const t{10*i+j} = data[{10*i+j}]" for i in range(4) for j in (0, 2))
    findings, _, _ = run(alternating)
    assert len(findings) == 1 and findings[0]["attrs"]["statements_per_copy"] == "2", findings
    assert findings[0]["attrs"]["repetitions"] == "4", findings

    negatives = [
        "const a0 = in0 + 1\nconst a1 = in1 - 1\nconst a2 = in2 * 1\n",
        "const a0:U8 = in0\nconst a1:U9 = in1\nconst a2:U10 = in2\n",
        "const a0 = in0\nconst a1 = in1\nconst a2 = in7\n",  # inconsistent stride
        "const a0 = alpha\nconst a1 = beta\nconst a2 = gamma\n",  # distinct external names
        'const a0 = "s0"\nconst a1 = "s1"\nconst a2 = "s2"\n',
        "comb f() -> () { out[0] = data[0] }\ncomb g() -> () { out[1] = data[1] }\n"
        "comb h() -> () { out[2] = data[2] }\n",  # no joining across scopes
        "wrap out[0] = data[0]\nsat out[1] = data[1]\nwrap out[2] = data[2]\n",
    ]
    for case_source, (findings, _, _) in zip(negatives, run_many(negatives)):
        assert not findings, case_source

    # Damaged siblings break sequences, but intact scopes still get analyzed.
    broken = source + "comb broken( -> () {\n"
    findings, records, _ = run(broken, partial=True)
    assert any(f["attrs"]["statements_per_copy"] == "3" for f in findings), records
    assert any(r["code"] == "partial-analysis" for r in records), records

    # Ranking, overlap suppression, and max-findings apply per file.
    two = scalar + "const unrelated = stop\n" + "out = data\n" * 4
    findings, records, _ = run(two, "--max-findings", "1")
    assert len(findings) == 1 and findings[0]["attrs"]["repetitions"] == "8", findings
    summary = next(r for r in records if r["code"] == "style-summary")
    assert summary["attrs"]["total_findings"] == "2", summary

    # Large repeated scope should not enumerate all pairs or overlapping windows.
    large = "\n".join(f"const lane{i} = data[{i}]" for i in range(10000))
    findings, _, _ = run(large)
    assert len(findings) == 1 and findings[0]["attrs"]["repetitions"] == "10000", findings

    # New rules have their own structural thresholds, independent of repeats.
    tuple_rule = "whole-tuple-copy"
    argument_rule = "flattened-bundle-arguments"
    conditional_rule = "single-destination-conditional"
    # A whole-record replacement must cover the leaves of both endpoints.
    def copies(source, target):
        return f"""type Packet = (x:U8, y:U8, valid:U1)
comb copy(a:{source}) -> (b:{target}) {{
  b.x = a.x
  b.y = a.y
}}
"""
    pair = "(x:U8, y:U8)"
    assert len(run(copies(pair, pair), rule=tuple_rule)[0]) == 1
    for s_type, t_type in [(pair, "Packet"), ("Packet", pair), ("Packet", "Packet"), (pair, "(x:U8, y:U12)")]:
        assert not run(copies(s_type, t_type), rule=tuple_rule)[0]

    # Register ordering is opt-in. A register's own RHS precedes its write.
    order = "register-order"
    pipeline = """mod pipe_step(data:U8) -> (out:U8) {
  reg q:U8 = 0
  q = data
  out = q
}
"""
    assert not run(pipeline, rule=order)[0]
    for attr, mode in [("", "program"), (':[ordering="old"]', "old")]:
        findings = run(pipeline.replace("q:U8", "q:U8" + attr), "--register-order", rule=order)[0]
        assert len(findings) == 1 and findings[0]["attrs"]["ordering"] == mode, findings
        assert findings[0]["span"]["start_line"] == 4
        assert [n["span"]["start_line"] for n in findings[0]["notes"]] == [3, 2]
    assert run(pipeline.replace("q = data\n  out = q", "if data != 0 { q = data; out = q }"), "--register-order", rule=order)[0]
    for body in ["out = q\n  q = data", "out = data\n  q = q ^ data", "if data != 0 { q = data } else { out = q }"]:
        assert not run(pipeline.replace("q = data\n  out = q", body), "--register-order", rule=order)[0]

    tuple_source = "dst.ctrl.valid = src.ctrl.valid\n// boundary\ndst.ctrl.data = src.ctrl.data\n"
    findings, _, _ = run(tuple_source, "--min-repeats", "100", rule=tuple_rule)
    assert len(findings) == 1, findings
    f = findings[0]
    assert f["attrs"]["destination"] == "dst.ctrl" and f["attrs"]["source"] == "src.ctrl", f
    assert f["attrs"]["field_count"] == "2", f
    assert f["span"]["start_line"] == 1 and f["span"]["end_line"] == 3, f
    assert "complete compatible bundle" in f["hint"] and "LEC" in f["hint"], f
    # A shared bundle can contain several subbundles, or have asymmetric roots.
    for body, dst, src in [
        ("dst.a.x = src.a.x\ndst.b.y = src.b.y\n", "dst", "src"),
        ("dst.x = src.ctrl.x\ndst.y = src.ctrl.y\n", "dst", "src.ctrl"),
        ("dst . x = src . x; /* gap */ dst . y = src . y\n", "dst", "src"),
    ]:
        findings, _, _ = run(body, rule=tuple_rule)
        assert len(findings) == 1, findings
        assert findings[0]["attrs"]["destination"] == dst and findings[0]["attrs"]["source"] == src, findings
    negatives = [
        "dst.a = src.a\n",  # only one field
        "dst.a = src.a\ndst.b = src.c\n",  # renamed field
        "dst.a = src.a\ndst.b = other.b\n",  # different producer
        "dst.a = src.a\nother.b = src.b\n",  # different destination
        "dst.a = src.a\nconst separator = 0\ndst.b = src.b\n",
        "dst.a = src.a\nwrap dst.b = src.b\n",
        "dst.a = src.a\nsat dst.b = src.b\n",
        "dst.a = src.a\ndst.b += src.b\n",
        "dst.a = src.a\ndst.b = Unsigned(src.b)\n",
        "dst.a = src.a\ndst.b:U8 = src.b\n",
        "dst.a = src.a\ndst.a = src.a\n",  # duplicate
        "dst.a = src.a\ndst.a.b = src.a.b\n",  # ancestor/descendant
        "dst.a.b = src.a.b\ndst.a = src.a\n",  # reverse overlap
        "dst.a.x = src.b.x\ndst.c.y = src.c.y\n",  # broadened suffixes differ
        "dst[i].a = src[i].a\ndst[i].b = src[i].b\n",
        "dst.a = src.a[0]\ndst.b = src.b[0]\n",
        "obj.dst.a = obj.src.a\nobj.dst.b = obj.src.b\n",  # same root
        "`dst.a` = `src.a`\n`dst.b` = `src.b`\n",  # not tuple fields
        "const dst = (const a=src.a, const b=src.b)\n",  # already structured
        "if cond { dst.a = src.a } else { dst.b = src.b }\n",  # separate scopes
        "const dst = src\n",  # already a whole copy
    ]
    for case_source, (findings, _, _) in zip(negatives, run_many(negatives, rule=tuple_rule)):
        assert not findings, case_source

    flat_source = "const result = child(\n  `io_in.control.enable`=enabled,\n  `io_out.ready`=ready,\n  `io_in.data`=data)\n"
    findings, _, _ = run(flat_source, rule=argument_rule)
    assert len(findings) == 2, findings
    by_bundle = {f["attrs"]["bundle"]: f for f in findings}
    assert by_bundle["io_in"]["attrs"]["argument_count"] == "2", findings
    assert by_bundle["io_out"]["attrs"]["argument_count"] == "1", findings
    assert by_bundle["io_in"]["span"]["start_line"] == 2, findings
    assert "callee interface" in by_bundle["io_in"]["hint"], findings
    findings, _, _ = run('child(`io_in.data`=data)\nchild(`io_in.data`=next_data)\n', rule=argument_rule)
    assert len(findings) == 2, findings  # separate calls never merge
    negatives = [
        "child(io_in.data=data)\n",  # ordinary dotted argument
        "child(io_in_data=data)\n",
        "child(io_in=bundle)\n",
        "child(io_in=(const data=data))\n",
        "child(`ordinary`=data)\n",
        "child(`arbitrary. name`=data)\n",
        "child(`a..b`=data)\n",
        "child(`a.`=data)\n",
        "child(`.a`=data)\n",
        "const value = (const `io_in.data`=data)\n",  # tuple literal, not call
    ]
    for case_source, (findings, _, _) in zip(negatives, run_many(negatives, rule=argument_rule)):
        assert not findings, case_source

    conditional_source = "if select {\n out.value = a\n} elif other {\n out.value = b\n} elif last {\n out.value = c\n} else {\n out.value = d\n}\n"
    findings, _, _ = run(conditional_source, "--min-repeats", "100", rule=conditional_rule)
    assert len(findings) == 1, findings
    f = findings[0]
    assert f["attrs"]["destination"] == "out.value" and f["attrs"]["branch_count"] == "4", f
    assert f["span"]["start_line"] == 1 and f["span"]["end_line"] == 9, f
    assert "branch order" in f["hint"], f
    assert len(run("if select { out = a + 1; } else { /* gap */ out = b - 1; }\n", rule=conditional_rule)[0]) == 1
    # A `match` is always exhaustive, so no `else` is needed; arms may share one wrap/sat.
    match_source = "match op {\n == 0 { wrap r = a + b }\n == 1 { wrap r = a - b }\n}\n"
    findings, _, _ = run(match_source, rule=conditional_rule)
    assert len(findings) == 1, findings
    f = findings[0]
    assert f["attrs"]["destination"] == "r" and f["attrs"]["branch_count"] == "2", f
    assert f["span"]["start_line"] == 1 and f["span"]["end_line"] == 4, f
    assert "wrap r = match" in f["hint"] and "arm order" in f["hint"], f
    for positive in [
        "match op { == 0 { r = a } == 1 { r = b } }\n",
        "match op { == 0 { r = a } else { r = b } }\n",
        "match op { == 0 { out.v = a } == 1 { out.v = b } == 2 { out.v = c } else { out.v = d } }\n",
        "match op { == 0 { sat r = a } == 1 { sat r = b } }\n",
    ]:
        assert len(run(positive, rule=conditional_rule)[0]) == 1, positive
    match_negatives = [
        "match op { == 0 { r = a } }\n",  # one arm
        "match op { == 0 { r = a } == 1 { s = b } }\n",  # different destinations
        "match op { == 0 { wrap r = a } == 1 { r = b } }\n",  # mixed modifiers
        "match op { == 0 { wrap r = a } == 1 { sat r = b } }\n",
        "match op { == 0 { r = a; r = b } == 1 { r = c } }\n",
        "match op { == 0 { const t = a; r = t } == 1 { r = b } }\n",
        "match op { == 0 { r += a } == 1 { r += b } }\n",
        "match op { == 0 { r = child(a) } == 1 { r = b } }\n",
        "match op { == 0 { r[i] = a } == 1 { r[i] = b } }\n",
        "match const c = op; c { == 0 { r = a } == 1 { r = b } }\n",
        "r = match op { == 0 { a } == 1 { b } }\n",  # already an expression
        "wrap r = match op { == 0 { a } == 1 { b } }\n",
    ]
    for case_source, (findings, _, _) in zip(match_negatives, run_many(match_negatives, rule=conditional_rule)):
        assert not findings, case_source
    assert run("// prp-style-allow single-destination-conditional\n" + match_source, rule=conditional_rule)[0] == []
    # Hand-written resets: an input used only as a reset should be a structural
    # reset_pin (hardcoded-reset) and typed Reset (reset-port-type).
    hard, rtype = "hardcoded-reset", "reset-port-type"

    def mod(body, port="rst:U1", extra=""):
        return f"pub mod m(clk:Clock, {port}, din:U7{extra}) -> (dout:U7@[]) {{\n  reg q:U7 = nil\n  dout = q\n{body}}}\n"

    findings, _, _ = run(mod("  if rst_ni == 0 { q = 0 } else { q = din }\n", "rst_ni:U1"), rule=hard)
    assert len(findings) == 1, findings
    f = findings[0]
    assert f["attrs"]["polarity"] == "active-low" and f["attrs"]["registers"] == "q" and f["attrs"]["value"] == "0", f
    assert f["attrs"]["port_type"] == "U1" and "reset_pin=" in f["hint"] and "negreset=true" in f["hint"], f
    assert "reg q:U7:[reset_pin=" in f["hint"], f
    for cond, pol in [("rst", "active-high"), ("!rst", "active-low"), ("not rst", "active-low"), ("~rst", "active-low"),
                      ("(rst)", "active-high"), ("rst == 1", "active-high"), ("rst != 0", "active-high"),
                      ("rst != 1", "active-low"), ("rst == true", "active-high")]:
        findings, _, _ = run(mod(f"  if {cond} {{ q = 0 }} else {{ q = din }}\n"), rule=hard)
        assert len(findings) == 1 and findings[0]["attrs"]["polarity"] == pol, (cond, findings)
    # The clear may be the else arm (reset when the condition is false) or have no other arm.
    findings, _, _ = run(mod("  if rst { q = din } else { q = 0 }\n"), rule=hard)
    assert len(findings) == 1 and findings[0]["attrs"]["polarity"] == "active-low", findings
    assert len(run(mod("  if rst { q = 0 }\n"), rule=hard)[0]) == 1
    assert len(run(mod("  q = din\n  if rst { q = 0 }\n"), rule=hard)[0]) == 1
    # Several registers cleared by one `if`; the port may serve many clears.
    two_regs = "pub mod m(clk:Clock, rst:U1, din:U7) -> (dout:U7@[]) {\n  reg a:U7 = nil\n  reg b:U7 = nil\n  dout = a\n" \
               "  if rst { a = 0; b = 1 } else { a = din; b = a }\n}\n"
    findings, _, _ = run(two_regs, rule=hard)
    assert len(findings) == 1 and findings[0]["attrs"]["registers"] == "a, b", findings
    assert "value" not in findings[0]["attrs"]
    assert [n["message"] for n in findings[0]["notes"]] == ["register reset value: 0", "register reset value: 1"]
    # A Reset-typed port still gets the structural suggestion but not the type one.
    assert len(run(mod("  if rst { q = 0 } else { q = din }\n", "rst:Reset"), rule=hard)[0]) == 1
    assert run(mod("  if rst { q = 0 } else { q = din }\n", "rst:Reset"), rule=rtype)[0] == []
    findings, _, _ = run(mod("  if rst { q = 0 } else { q = din }\n"), rule=rtype)
    assert len(findings) == 1 and findings[0]["attrs"]["port"] == "rst" and findings[0]["attrs"]["declared_type"] == "U1", findings
    assert len(run(mod("  if rst { q = 0 } else { q = din }\n", "rst:Bool"), rule=rtype)[0]) == 1
    # Already structural: only the type is left to improve.
    structural = "pub mod m(clk:Clock, rst:U1, din:U7) -> (dout:U7@[]) {\n  reg q:U7:[reset_pin=rst] = 0\n  dout = q\n  q = din\n}\n"
    assert run(structural, rule=hard)[0] == [] and len(run(structural, rule=rtype)[0]) == 1
    assert run(structural.replace("rst:U1", "rst:Reset"), rule=rtype)[0] == []
    # A qualified exception is sampled only while the transaction is completing.
    # A reset_pin on q would also act when the outer condition is false.
    qualified = mod("  if din == 1 { if fault { q = 1 } else { q = din } }\n", "fault:Bool")
    assert run(qualified, rule=hard)[0] == [] and run(qualified, rule=rtype)[0] == []
    # State declared locally still admits a structural reset in its own scope.
    local = mod("  if din == 1 { reg local_q:U7 = nil; if fault { local_q = 1 }; dout = local_q }\n", "fault:Bool")
    assert len(run(local, rule=hard)[0]) == 1
    hard_negatives = [
        mod("  if rst { q = 0 } else { q = din }\n  dout = q + rst\n"),        # also used as data
        mod("  if rst { q = 0 } else { q = din }\n", "rst:U8"),                 # not a 1-bit control
        mod("  if rst { q = 0 } else { q = din }\n  q = 1\n"),                  # a later write beats the clear
        mod("  if rst { q = 0 } else { q = 1 }\n"),                              # both arms constant: a data mux
        mod("  if rst { q = din + 1 } else { q = din }\n"),                      # no constant clear
        mod("  if rst { q = 0; dout = 1 } else { q = din }\n"),                  # clear arm also drives non-registers
        mod("  if rst { q = 0 } elif rst == 0 { q = din }\n"),                   # port used again in the chain
        mod("  if rst == 2 { q = 0 } else { q = din }\n"),                       # not a 0/1 test
        mod("  if rst { q = 0 } else { q = din }\n  if rst { q = 1 }\n  q = din\n"),
        mod("  if din == 0 { q = 0 } else { q = din }\n"),                       # a data input, not 1 bit port
        mod("  if rst and din { q = 0 } else { q = din }\n"),
        mod("  wire w = 0\n  if rst { w = 0 } else { w = 1 }\n"),             # not a register
        "pub mod m(clk:Clock, rst:U1, din:U7) -> (o:U7@[]) {\n  reg a:[4]U7 = nil\n  o = a[0]\n  if rst { a = 0 } else { a[0] = din }\n}\n",  # memory
        mod("  reg l:U7:[latch=true] = nil\n  if rst { l = 0 } else { l = din }\n"),  # latch
        mod("  reg k:U7:[reset_pin=other] = 0\n  if rst { k = 0 } else { k = din }\n", extra=", other:Reset"),  # already has a reset_pin
        mod("  reg k:U7 = 0\n  if rst { k = 0 } else { k = din }\n"),  # initial value binds the implicit reset
        "pub comb f(rst:U1, din:U7) -> (o:U7) {\n  if rst { o = 0 } else { o = din }\n}\n",
    ]
    for case_source, (findings, _, _) in zip(hard_negatives, run_many(hard_negatives, rule=hard)):
        assert findings == [], (case_source, findings)
    for case_source, (findings, _, _) in zip(hard_negatives[:1], run_many(hard_negatives[:1], rule=rtype)):
        assert findings == [], (case_source, findings)
    # Untyped parameters have no type node (regression: null-node field lookup crashed).
    assert run("pub mod m(clk:Clock, rst, din) -> (dout) {\n  reg q = nil\n  dout = q\n  if rst { q = 0 } else { q = din }\n}\n"
               "comb dox(a) -> (foo, c) { foo = (bar = a + 1) }\n", rule=hard)[0] == []
    # Both rules honor prp-style-allow (the port's rule from before the module).
    allowed = "// prp-style-allow hardcoded-reset, reset-port-type\n" + mod("  if rst { q = 0 } else { q = din }\n")
    assert run(allowed, rule=hard)[0] == [] and run(allowed, rule=rtype)[0] == []

    # clock-port-type / reset-port-type are warnings (an untyped clock/reset is
    # likely wrong hardware); every other rule is an info suggestion.
    ctype = "clock-port-type"
    def ports(sig, body="  dout = din\n", kind="mod"):
        return f"pub {kind} m({sig}, din:U7) -> (dout:U7) {{\n{body}}}\n"
    findings, _, _ = run(ports("clock:U1, reset:Reset"), rule=ctype)
    assert len(findings) == 1 and findings[0]["severity"] == "warning" and findings[0]["attrs"]["port"] == "clock", findings
    findings, _, _ = run(ports("clk:Clock, reset:u1"), rule=rtype)  # legacy lower-case spelling
    assert len(findings) == 1 and findings[0]["severity"] == "warning" and findings[0]["attrs"]["declared_type"] == "u1", findings
    assert run(mod("  if rst { q = 0 } else { q = din }\n"), rule=hard)[0][0]["severity"] == "info"
    # A hand-cleared control NOT named like a reset: still reset-port-type, but info.
    clr = mod("  if clear { q = 0 } else { q = din }\n", "clear:U1")
    assert [f["severity"] for f in run(clr, rule=rtype)[0]] == ["info"], run(clr, rule=rtype)[0]
    for sig in ["clk_i:U1", "core_clock:U1", "gclk:Bool", "io_clock:bool"]:
        assert len(run(ports(sig + ", rst:Reset"), rule=ctype)[0]) == 1, sig
    for sig in ["rst_ni:U1", "reset:Bool", "io_reset:U1", "arst:U1"]:
        assert len(run(ports("clk:Clock, " + sig), rule=rtype)[0]) == 1, sig
    # Forwarded unchanged to a call (named or positional); the argument NAME is not a use.
    fwd = "  dout = child(clock=clock, reset=reset, din)\n"
    findings, _, _ = run(ports("clock:U1, reset:U1", fwd), rule=ctype)
    assert len(findings) == 1 and findings[0]["attrs"]["forwarded"] == "1", findings
    assert len(run(ports("clock:U1, reset:U1", fwd), rule=rtype)[0]) == 1
    assert len(run(ports("clock:U1, reset:U1", "  dout = child(clock, reset)\n"), rule=ctype)[0]) == 1
    # Functional: any 1-bit port used only as clock_pin=, whatever its name.
    pin = "pub mod m(strobe:U1, din:U7) -> (dout:U7@[]) {\n  reg q:U7:[clock_pin=strobe] = 0\n  dout = q\n  q = din\n}\n"
    findings, _, _ = run(pin, rule=ctype)
    assert len(findings) == 1 and findings[0]["attrs"]["clock_pins"] == "1", findings
    clock_negatives = [
        ports("clock:Clock, reset:Reset", fwd),
        ports("clock:U1, rst:Reset", "  dout = din + clock\n"),         # used as data
        ports("clock:U8, rst:Reset"),                                   # not 1 bit
        ports("clk_en:U1, rst:Reset"),                                  # clock word not last
        ports("tl_clock_xing_out_ready:U1, rst:Reset"),                 # a bundle name containing "clock"
        ports("clock:U1", kind="comb"),                                 # a comb has no registers
        ports("strobe:U1, rst:Reset"),                                  # unused, not named like a clock
    ]
    for case_source, (findings, _, _) in zip(clock_negatives, run_many(clock_negatives, rule=ctype)):
        assert findings == [], (case_source, findings)
    reset_negatives = [
        ports("clk:Clock, reset:Reset", fwd),
        ports("clk:Clock, reset:U1", "  dout = din + reset\n"),          # used as data
        ports("clk:Clock, reset_vector:U1"),                            # a data word in the name
        ports("clk:Clock, preset:U1"),                                  # not a reset word
        ports("reset:U1", kind="comb"),
    ]
    for case_source, (findings, _, _) in zip(reset_negatives, run_many(reset_negatives, rule=rtype)):
        assert findings == [], (case_source, findings)
    allowed = "// prp-style-allow clock-port-type\n" + ports("clock:U1, rst:Reset")
    assert run(allowed, rule=ctype)[0] == []
    # A backticked `reset` is still named reset (old style; see unneeded-backtick).
    assert len(run(ports("clk:Clock, `reset`:U1"), rule=rtype)[0]) == 1

    # unneeded-backtick: `clock`/`reset` are ordinary names since the upper-case
    # type rule (types Clock/Reset); one warning per word, at its first use.
    tick = "unneeded-backtick"
    findings, _, _ = run(ports("`clock`:Clock, `reset`:Reset", "  dout = child(`clock`=`clock`, din)\n"), rule=tick)
    assert sorted((f["attrs"]["name"], f["attrs"]["uses"], f["severity"]) for f in findings) == \
        [("clock", "3", "warning"), ("reset", "1", "warning")], findings
    assert run(ports("clock:Clock, reset:Reset", "  dout = child(`io.a`=din, `clocks`=din)\n"), rule=tick)[0] == []
    assert run("// prp-style-allow unneeded-backtick\n" + ports("`clock`:Clock"), rule=tick)[0] == []
    # Warnings rank ahead of suggestions, so --max-findings 1 still shows one.
    many = "\n".join(f"const lane{i} = data[{i}]" for i in range(8)) + "\nconst `reset` = 1\n"
    findings, records, _ = run(many, "--max-findings", "1", min_repeats=None, rule=tick)
    assert len(findings) == 1, records

    # `// prp-style-allow CODE[, CODE]` silences those codes for the rest of the
    # enclosing scope only; leaving the scope (tree pop) ends the allow.
    two_ifs = "if a { out = x } else { out = y }\n"
    allow = "// prp-style-allow single-destination-conditional\n"
    assert len(run(two_ifs, rule=conditional_rule)[0]) == 1
    assert run(allow + two_ifs, rule=conditional_rule)[0] == []  # file scope, rest of file
    assert run("/* prp-style-allow other-code, single-destination-conditional */\n" + two_ifs, rule=conditional_rule)[0] == []
    assert len(run("// prp-style-allow other-code\n" + two_ifs, rule=conditional_rule)[0]) == 1  # code must match
    assert len(run("// prp-style-allowed single-destination-conditional\n" + two_ifs, rule=conditional_rule)[0]) == 1
    assert len(run("// prp-style-allow\n" + two_ifs, rule=conditional_rule)[0]) == 1  # no codes
    assert len(run(two_ifs + allow, rule=conditional_rule)[0]) == 1  # only what follows the comment
    nested = "pub comb f(a:U1) -> (out:U1) {\n  if a {\n    " + allow + "    " + two_ifs + "  } else { out = 1 }\n  " + two_ifs + "}\n"
    assert [f["span"]["start_line"] for f in run(nested, rule=conditional_rule)[0]] == [6], nested  # inner arm allowed, popped after it
    # A clean file prints no summary at all (scripts treat any output as a finding).
    proc = subprocess.run([LHD, "pyrope", "style", str(run(allow + two_ifs)[2])], capture_output=True, text=True)
    assert proc.returncode == 0 and proc.stderr == "", (proc.returncode, proc.stderr)
    negatives = [
        "if enabled { out = data }\n",  # enable/hold, not exhaustive
        "if a { out = x } elif b { out = y }\n",
        "if a { out = x } else {}\n",
        "if a { out = x } else { other = y }\n",
        "if a { out = x; out = y } else { out = z }\n",
        "if a { const tmp = x; out = tmp } else { out = y }\n",
        "if a { const out = x } else { const out = y }\n",
        "if a { out += x } else { out += y }\n",
        "if a { wrap out = x } else { wrap out = y }\n",
        "if a { wrap out = x } else { sat out = y }\n",
        "if a { out[i] = x } else { out[i] = y }\n",
        "if a { out:U8 = x } else { out:U8 = y }\n",
        "if a { out = child(x) } else { out = y }\n",
        "if a { out = child(x).value } else { out = y }\n",
        "if a { out = child::[name=instance](x).value } else { out = y }\n",
        "if a { out = if b { x } else { y } } else { out = z }\n",
        "unique if a { out = x } else { out = y }\n",
        "if const c = a; c { out = x } else { out = y }\n",
        "if a { out = x } elif const c = b; c { out = y } else { out = z }\n",
        "out = if a { x } else { y }\n",  # already an expression
    ]
    for case_source, (findings, _, _) in zip(negatives, run_many(negatives, rule=conditional_rule)):
        assert not findings, case_source

    # Intact scopes remain useful beside damaged input. Evidence includes
    # related source locations, and no new rule synthesizes repetition attrs.
    combined = tuple_source + flat_source + conditional_source
    findings, records, _ = run(combined + "comb broken( -> () {\n", rule="all", partial=True)
    assert {f["code"] for f in findings} >= {tuple_rule, argument_rule, conditional_rule}, records
    for f in findings:
        if f["code"] in (tuple_rule, argument_rule, conditional_rule):
            assert "repetitions" not in f["attrs"], f
            assert f.get("notes") and all("span" in note for note in f["notes"]), f
    # A malformed region itself must not produce a new suggestion.
    for body, rule in [
        ("dst.a = src.a\ndst.b = src.b +\n", tuple_rule),
        ("child(`io_in.data`=)\n", argument_rule),
        ("if a { out = } else { out = y }\n", conditional_rule),
    ]:
        assert not run(body, rule=rule, partial=True)[0], body

    # Large structural runs retain accurate counts but bounded evidence.
    many_copies = "".join(f"dst.f{i} = src.f{i}\n" for i in range(10000))
    findings, _, _ = run(many_copies, rule=tuple_rule)
    assert len(findings) == 1 and findings[0]["attrs"]["field_count"] == "10000", findings
    assert len(findings[0]["notes"]) == 8, findings
    many_arguments = "child(" + ",".join(f"`io_in.f{i}`=data" for i in range(100)) + ")\n"
    findings, _, _ = run(many_arguments, rule=argument_rule)
    assert len(findings) == 1 and findings[0]["attrs"]["argument_count"] == "100", findings
    assert len(findings[0]["notes"]) == 8, findings

    # Distinct rules can report the same source region. Limiting the output
    # retains the same total count, and ties/order remain deterministic.
    overlapping = "".join(f"dst.f{i} = src.f{i}\n" for i in range(8))
    findings, _, _ = run(overlapping, rule="all")
    assert {f["code"] for f in findings} == {tuple_rule, "likely-unrolled-loop"}, findings
    all_findings, records, _ = run(combined, rule="all")
    limited, limited_records, _ = run(combined, "--max-findings", "1", rule="all")
    assert len(limited) == 1 and limited[0]["code"] == all_findings[0]["code"], limited
    summary = next(r for r in limited_records if r["code"] == "style-summary")
    assert int(summary["attrs"]["total_findings"]) == len(all_findings), summary
    again, _, _ = run(combined, rule="all")
    assert [(f["code"], f["span"]["start_line"]) for f in again] == [(f["code"], f["span"]["start_line"]) for f in all_findings]
    _, _, path = run(combined, rule="all")
    proc = subprocess.run([LHD, "pyrope", "style", str(path), "--diag-fmt", "pretty"], capture_output=True, text=True)
    assert proc.returncode == 2, proc.stderr
    for message in ("matching field copies", "flattened named arguments", "exhaustive branches"):
        assert message in proc.stderr, proc.stderr

    alias_rule = "redundant-alias"

    def alias_case(body):
        return f"comb decode(bus:(opcode:U4), data:U4) -> (out:U4) {{\n{body}\n}}\n"

    cases = [
        ("const x = bus.opcode; out = x", "x", 1),
        ("const opcode = bus.opcode; out = opcode", "opcode", 1),
        ("mut x = bus.opcode; out = x + x", "x", 2),
        ("const copy_opcode = bus.opcode; out = copy_opcode + copy_opcode + copy_opcode", "copy_opcode", 3),
        ("const x = bus.opcode; out = child(x=x, other=bus.x).out", "x", 1),
    ]
    for (body, name, count), (findings, _, _) in zip(cases, run_many([alias_case(c[0]) for c in cases], rule=alias_rule)):
        assert len(findings) == 1, (body, findings)
        attrs = findings[0]["attrs"]
        assert (attrs["alias"], attrs["source"], int(attrs["reads"])) == (name, "bus.opcode", count), attrs
    negatives = [
        "const x = bus.opcode; out = data",
        "const x = bus.opcode; out = x + x + x",
        "const same = data; out = same + same + same",
        "const x:U2 = data; out = x",
        "const x = bus.opcode + 1; out = x",
        "const x = bus.opcode#[0]; out = x",
        "mut x = data; x += 1; out = x",
        "mut src = bus; const x = src.opcode; src.opcode = 0; out = x",
        "mut src = data; const x = src; child(ref src); out = x",
        "mut src = data; const x = src; for src in 0..<4 { out = x }",
        "const x = data; child(ref x); out = x",
        "const x = data; out = child(x).out",  # bare actual can bind by name
        "const x = data; out = child<x>().out",
        "mut src = data; const x = src; `src` = 0; out = x",
        "mut x = data; `x` = 0; out = x",
        "const x = data; comb inner() -> (y) { y = x }; out = data",
        "// prp-style-allow redundant-alias\nconst x = data; out = x",
    ]
    for body, (findings, _, _) in zip(negatives, run_many([alias_case(n) for n in negatives], rule=alias_rule)):
        assert not findings, (body, findings)
    siblings = alias_case("const x = data; out = x")
    assert len(run(siblings + siblings.replace("decode(", "other("), rule=alias_rule)[0]) == 2

    # Single-assignment temps can become const only inside their actual home
    # scope, retaining explicit types and rejecting every escape/early read.
    narrow_rule = "narrow-scoped-mut"
    narrow = """comb f(a:U2, en:Bool) -> (out:U2) {
  mut tmp:U2 = 0
  if en {
    tmp = if a == 0 { U2(1) } else { a }
    out = tmp
  }
}
"""
    findings, _, _ = run(narrow, rule=narrow_rule)
    assert len(findings) == 1, findings
    assert findings[0]["span"]["start_line"] == 2, findings
    assert findings[0]["attrs"]["variable"] == "tmp", findings
    assert "const tmp:U2" in findings[0]["hint"], findings
    assert findings[0]["notes"][0]["span"]["start_line"] == 4, findings
    narrow_negatives = [
        narrow.replace("    out = tmp", "    tmp = a\n    out = tmp"),  # two writes
        narrow.replace("    out = tmp", "    tmp#[0] = a#[0]\n    out = tmp"),
        narrow.replace("    out = tmp", "    tmp += 1\n    out = tmp"),
        narrow.replace("    out = tmp", "    (tmp, other) = pair\n    out = tmp"),
        narrow.replace("    tmp = if", "    out = tmp\n    tmp = if"),  # initializer read
        narrow.replace("  }\n}", "  }\n  out = tmp\n}"),  # outside the branch
        narrow.replace("    out = tmp", "    touch(ref tmp)\n    out = tmp"),
        narrow.replace("    out = tmp", "    comb capture() -> (r) { r = tmp }\n    out = tmp"),
        narrow.replace("    tmp = if", "    wrap tmp = if"),
        narrow.replace("    tmp = if", "    wrap /* policy */ tmp = if"),
        narrow.replace("mut tmp:U2 = 0", "mut tmp:U2:[foo=1] = 0"),
        narrow.replace("mut tmp:U2 = 0", "mut tmp:U2@[0] = 0"),
        narrow.replace("mut tmp:U2 = 0", "comptime mut tmp:U2 = 0"),
        narrow.replace("mut tmp:U2 = 0", "reg tmp:U2 = 0"),
        narrow.replace("mut tmp:U2 = 0", "mut tmp:U2 = initialize()"),
        narrow.replace("mut tmp:U2 = 0", "mut tmp:Custom = 0"),
        narrow.replace("    out = tmp", "    out = tmp.[bits]"),  # metadata needs elaboration
        narrow.replace("    out = tmp", "    out = record.tmp"),  # field names are not local reads
        narrow.replace("    out = tmp", "    out = child(tmp=a).r"),  # argument labels are not reads
        narrow.replace("    out = tmp", "    out = a"),  # unused
        narrow + "comb g() -> (r) { mut tmp = 0; r = tmp }\n",  # ambiguous binding
        "comb f(a:U2) -> (out:U2) { mut tmp = 0; tmp = a; out = tmp }\n",
    ]
    for case_source, (findings, _, _) in zip(narrow_negatives, run_many(narrow_negatives, rule=narrow_rule)):
        assert not findings, case_source
    assert not run(narrow.replace("  mut tmp", "  // prp-style-allow narrow-scoped-mut\n  mut tmp"), rule=narrow_rule)[0]
    assert not run(narrow + "const broken = (\n", rule=narrow_rule, partial=True)[0]

    # Packing preserves declared lane widths and low-to-high order. Both array
    # packing and explicitly sized expressions work below the loop threshold.
    packing_rule = "compact-bit-packing"
    array_pack = """comb f(a:[4]U16) -> (out:U64) {
  mut packed = 0
  packed#[0..<16] = a[0]
  packed#[16..<32] = a[1]
  packed#[0x20..<0x30] = a[2]
  packed#[0x30..<0x40] = a[3]
  out = packed
}
"""
    findings, _, _ = run(array_pack, rule=packing_rule, min_repeats=None)
    assert len(findings) == 1, findings
    assert findings[0]["attrs"]["packing"] == "a#[..]", findings
    assert findings[0]["attrs"]["bits"] == "64", findings
    assert findings[0]["attrs"]["lane_count"] == "4", findings
    assert "const packed:U64" in findings[0]["hint"], findings
    assert findings[0]["span"]["start_line"] == 2 and findings[0]["span"]["end_line"] == 6, findings
    typed_pack = array_pack.replace("mut packed = 0", "mut packed:U64 = 0")
    assert "const packed:U64 = a#[..]" in run(typed_pack, rule=packing_rule)[0][0]["hint"]
    tuple_pack = """comb f(a:Bool, b:Bool, initial:U2) -> (out:U2) {
  mut packed = initial
  packed#[0] = U1(a)
  packed#[1..=1] = U1(b)
  out = packed
}
"""
    findings, _, _ = run(tuple_pack, rule=packing_rule)
    assert len(findings) == 1 and findings[0]["attrs"]["packing"] == "(U1(a), U1(b))#[..]", findings
    assert "const packed:U2" in findings[0]["hint"], findings
    # Partial/reversed array order can still form a tuple, never the whole array.
    reversed_pack = array_pack.replace("a[0]", "a[3]").replace("a[1]", "a[2]")
    assert run(reversed_pack, rule=packing_rule)[0][0]["attrs"]["packing"].startswith("(a[3], a[2]"), reversed_pack
    partial_array = array_pack.replace("a:[4]U16", "a:[5]U16")
    assert run(partial_array, rule=packing_rule)[0][0]["attrs"]["packing"].startswith("(a[0],"), partial_array
    mixed_widths = "comb f(a:U2,b:U3) -> (out:U5) { mut packed = 0; packed#[0..<2] = a; packed#[2..<5] = b; out = packed }\n"
    assert run(mixed_widths, rule=packing_rule)[0][0]["attrs"]["packing"] == "(a, b)#[..]"
    packing_negatives = [
        array_pack.replace("0x20..<0x30", "0x40..<0x50").replace("0x30..<0x40", "0x50..<0x60"),  # gap
        array_pack.replace("16..<32", "15..<31"),  # overlap
        array_pack.replace("16..<32", "32..<16"),  # reversed
        array_pack.replace("0..<16", "1..<17"),  # low bits retained
        array_pack.replace("a:[4]U16", "a:[4]U8"),  # unequal widths
        array_pack.replace("a:[4]U16", "a:[4]S16"),  # signed lanes
        array_pack.replace("a:[4]U16", "a:[4]Custom"),
        array_pack.replace("mut packed = 0", "mut packed:U65 = 0"),  # high bit retained
        array_pack.replace("mut packed = 0", "mut packed = 1"),  # untyped unknown width
        array_pack.replace("mut packed = 0", "mut packed = -1"),
        array_pack.replace("mut packed = 0", "mut packed = initialize()"),
        array_pack.replace("mut packed = 0", "reg packed:U64 = 0"),
        array_pack.replace("mut packed = 0", "mut packed:U64:[foo=1] = 0"),
        array_pack.replace("packed#[0..<16] =", "wrap packed#[0..<16] ="),
        array_pack.replace("packed#[0..<16] =", "packed#sext[0..<16] ="),
        array_pack.replace("a[0]", "packed#[0..<16]"),  # reads intermediate value
        array_pack.replace("a[0]", "make_word()"),  # unknown width/side effects
        array_pack.replace("a[0]", "U16(touch(ref a))"),
        array_pack.replace("a[0]", "U16(make_word())"),
        array_pack.replace("packed#[0..<16]", "packed#[i..<(i+16)]"),
        array_pack.replace("  out = packed", "  packed#[0] = 0\n  out = packed"),  # later write
        array_pack.replace("  out = packed", "  touch(ref packed)\n  out = packed"),
        array_pack.replace("  out = packed", "  comb capture() -> (r) { r = packed }\n  out = packed"),
        array_pack.replace("  packed#[16", "  out = packed\n  packed#[16"),  # intermediate read
        array_pack.replace("  packed#[16", "  a[0] = a[1]\n  packed#[16"),  # source changes
        array_pack.replace("  out = packed", "  out = packed.[bits]"),
        array_pack.replace("a[0]", "U0x10(make_word())"),  # an ordinary function, never a sized cast
        array_pack.replace("  out = packed", "  out = record.packed"),
        array_pack.replace("  out = packed", "  out = child(packed=a).r"),
        array_pack.replace("  out = packed", "  out = 0"),  # unused
        tuple_pack.replace("initial:U2", "initial:U3"),  # initializer's high bit
        mixed_widths.replace("b:U3", "b:U4"),
    ]
    for case_source, (findings, _, _) in zip(packing_negatives, run_many(packing_negatives, rule=packing_rule)):
        assert not findings, case_source
    assert not run(array_pack.replace("  mut packed", "  // prp-style-allow compact-bit-packing\n  mut packed"), rule=packing_rule)[0]
    assert not run(array_pack + "const broken = (\n", rule=packing_rule, partial=True)[0]

    # Shared diagnostics output, pretty rendering, metadata, and failure paths.
    output = root / "style.jsonl"
    _, _, path = run(source, "--emit", f"diagnostics:{output}")
    assert any(json.loads(s)["code"] == "likely-unrolled-loop" for s in output.read_text().splitlines())
    proc = subprocess.run([LHD, "pyrope", "style", str(path), "--min-repeats", "3", "--diag-fmt", "pretty"], capture_output=True, text=True)
    assert proc.returncode == 2 and "3 statements per copy, repeated 4 times" in proc.stderr, proc.stderr
    assert "template:" in proc.stderr and "first copy" in proc.stderr, proc.stderr
    for args in [["describe", "pyrope style"], ["pyrope", "style", "--help"], ["help", "pyrope", "style"]]:
        proc = subprocess.run([LHD, *args, "--diag-fmt", "json"], capture_output=True, text=True)
        assert proc.returncode == 0, proc.stderr
        metadata = json.loads(proc.stdout)
        assert metadata["name"] == "pyrope style", proc.stdout
        for description in ("whole-tuple copy", "flattened bundle arguments", "single-destination conditionals"):
            assert description in metadata["description"], proc.stdout
        threshold = next(arg for arg in metadata["args"]["optional"] if arg["name"] == "min-repeats")
        assert threshold["default"] == 7 and threshold["min"] == 3, threshold
    for args in [[], [str(root / "missing.prp")], [str(path), "--min-repeats", "2"],
                 [str(path), "--max-block-statements", "0"], [str(path), "--max-findings", "oops"]]:
        proc = subprocess.run([LHD, "pyrope", "style", *args], capture_output=True, text=True)
        assert proc.returncode != 0, args
    # One missing file must not prevent later inputs from being checked.
    proc = subprocess.run([LHD, "pyrope", "style", str(root / "missing.prp"), str(path), "--min-repeats", "3", "--diag-fmt", "json"],
                          capture_output=True, text=True)
    assert proc.returncode == 1 and '"likely-unrolled-loop"' in proc.stderr, proc.stderr

print("Pyrope style checks passed")
