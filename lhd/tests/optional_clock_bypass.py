#!/usr/bin/env python3
# This file is distributed under the BSD 3-Clause License. See LICENSE for details.
"""Check gate-local choices against every native state sample, including replay."""
import json
import os
import subprocess
from pathlib import Path

root = Path(os.environ["TEST_TMPDIR"])
work = root / "sim_work"
source = "lhd/tests/optional_clock_bypass.prp"
random_mode = ["--set", "sim.clock.random_bypass=true"]
instances = ("left", "right")
data = [f"dut.{instance}.{reg}" for instance in instances for reg in ("hi", "lo", "full")]


def run(tag, *args, seed=1729, probes=data, error=None, inputs=(source,)):
    report = root / (tag + ".json")
    cmd = ["lhd/lhd", "sim", *inputs, "--workdir", work, "--result-json", report, "--seed", str(seed),
           "--set", "sim.init_zero=true", "--set", "sim.checkpoint_every=8", "--set", "sim.checkpoint_max=0",
           "--probe", ",".join(probes), "--probe-from", "0", "--probe-to", "63", *args]
    proc = subprocess.run(cmd, capture_output=True, text=True, check=False)
    if error:
        assert proc.returncode and error in proc.stderr + proc.stdout + report.read_text(), (cmd, proc.stderr)
        return
    assert proc.returncode == 0, (tag, proc.stderr, proc.stdout[-400:])
    result = json.loads(report.read_text())
    if "--setup-only" in args:
        return
    test, = result["tests"]
    assert test["status"] == "pass" and test["sim_cycles"] == 64, test
    if "--restart-cycle" in args:
        assert "restarted from checkpoint cycle 32" in proc.stderr, proc.stderr
    rows = result["debug"]["probe"]["rows"]
    assert [r["cycle"] for r in rows] == list(range(64))
    return rows


def streams():
    desc, = (work / "sim").glob("*.dut.json")
    return ["dut." + f["name"] for f in json.loads(desc.read_text())["fields"] if ".__lhd_bypass_" in f["name"]]


def check(rows, mode, choices=None):
    observable = []
    for instance in instances:
        prefix = "dut." + instance + "."
        q = valid = 0
        holds = loads = 0
        for i, row in enumerate(rows):
            allowed = i % 8 != 3
            advance = i % 8 != 4
            bypass = mode == "bypass"
            if choices and i:
                key = choices[instance]
                prev = rows[i - 1][key]
                # The parent edge clocks the stream, even when advance is low.
                assert row[key] == ((1664525 * prev + 1013904223) % (1 << 32) if allowed else prev)
                bypass = bool(prev >> 31)
            if i in (0, 32):
                valid = q = 0
            elif allowed and advance:
                valid = int(i % 8 in (1, 6))
                if valid or bypass:
                    q = i + 1
                if not valid:
                    loads += int(bypass)
                    holds += int(not bypass)
            assert row[prefix + "full"] == valid, (i, row)
            assert row[prefix + "hi"] == row[prefix + "lo"] == q, (i, q, row)
            observable.append((valid, q if valid else None))
        if choices:
            assert holds and loads
    return observable


run("setup", "--setup-only", *random_mode)
keys = streams()
assert len(keys) == 2, keys
choice = {key.split(".")[1]: key for key in keys}
assert set(choice) == set(instances)
first = run("first", "--run-only", probes=data + keys)
expected = check(first, "random", choice)
assert any(row["dut.left.hi"] != row["dut.right.hi"] for row in first)
assert run("replay", "--run-only", "--restart-cycle", "35", "--set", "lhd.jobs=3", probes=data + keys) == first
second = run("new_seed", "--run-only", seed=17, probes=data + keys)
assert check(second, "random", choice) == expected
assert any(a["dut.left.hi"] != b["dut.left.hi"] for a, b in zip(first, second))
run("wrong_setup", "--run-only", "--set", "sim.clock.random_bypass=false", error="cannot change the optional clock mode")

# Switching modes in the same workdir must invalidate the private kernels.
for mode in ("keep", "bypass"):
    fixed = run(mode, "--set", "compile.clock.optional_gates=" + mode)
    assert not streams()
    assert check(fixed, mode) == expected
assert run("again", *random_mode, probes=data + keys) == first
run("conflict", *random_mode, "--set", "compile.clock.optional_gates=bypass", error="needs the optional gate predicates")

# With a saved DUT there is no X arm left on D. The mode must act on the
# existing P pin without losing the required parent or modifying the input.
body, test = Path(source).read_text().split("test top.choices", 1)
design = root / "banks.prp"
bench = root / "bench.prp"
design.write_text(body)
bench.write_text('const top = import("lg:banks.top")\ntest top.choices' + test)
library = "lg:" + str(root / "banks")
subprocess.run(["lhd/lhd", "compile", design, "--top", "top", "--set", "compile.clock.optional_gates=keep",
                "--emit-dir", library, "--workdir", root / "compile"], check=True)
inputs = (library, bench)
for mode in ("bypass", "keep"):
    fixed = run("import_" + mode, "--set", "compile.clock.optional_gates=" + mode, inputs=inputs)
    assert check(fixed, mode) == expected
run("import_setup", "--setup-only", *random_mode, inputs=inputs)
keys = streams()
assert len(keys) == 2, keys
choice = {key.split(".")[1]: key for key in keys}
imported = run("import_random", "--run-only", probes=data + keys, inputs=inputs)
assert check(imported, "random", choice) == expected

# With independent words only a valid payload must match. A checkpoint
# preserves every stream and the declared grouping of the setup.
split = root / "split.prp"
split.write_text(Path(source).read_text().replace("assert(dut.q#[0..<8] == dut.q#[8..<16])",
                                                 "if dut.valid { assert(dut.q#[0..<8] == dut.q#[8..<16]) }"))
mode = ["--set", "compile.clock.optional_gates=split"]
run("split_setup", "--setup-only", *random_mode, *mode, inputs=(split,))
keys = streams()
assert len(set(keys)) == 4, keys
split_rows = run("split_run", "--run-only", *mode, inputs=(split,), probes=data + keys)
for instance in instances:
    prefix = "dut." + instance + "."
    assert any(row[prefix + "hi"] != row[prefix + "lo"] for row in split_rows)
    for i, row in enumerate(split_rows):
        valid, q = expected[64 * instances.index(instance) + i]
        assert row[prefix + "full"] == valid
        if valid or i in (0, 32):
            assert row[prefix + "hi"] == row[prefix + "lo"] == (q if valid else 0)
        if i % 8 in (3, 4):
            for reg in ("hi", "lo"):
                assert row[prefix + reg] == split_rows[i - 1][prefix + reg]
assert run("split_replay", "--run-only", "--restart-cycle", "35", probes=data + keys, inputs=(split,)) == split_rows
run("split_mismatch", "--run-only", "--set", "compile.clock.optional_gates=keep", inputs=(split,),
    error="cannot change the optional clock mode")

# A payload with a common P can split all the way down to individual
# lanes. Verify the state after each edge and the output at the next settle.
bits = ["--set", "compile.clock.optional_gates=bits"]
outputs = ["dut.q", "dut.other", "dut.valid"]
run("bits_setup", "--setup-only", *random_mode, *bits, inputs=(split,), probes=outputs)
keys = streams()
assert len(set(keys)) == 32, keys
lanes = {instance: [f"dut.{instance}.{reg}[{i}]" for reg in ("lo", "hi") for i in range(8)] for instance in instances}
probes = outputs + keys + lanes["left"] + lanes["right"]
rows = run("bits_run", "--run-only", *bits, *random_mode, inputs=(split,), probes=probes)
for instance, output in zip(instances, outputs[:2]):
    mixed = False
    before = 0
    for i, row in enumerate(rows):
        assert row[output] == before
        assert row["dut.valid"] == (expected[i - 1][0] if i else 0)
        after = sum(row[name] << bit for bit, name in enumerate(lanes[instance]))
        valid, q = expected[i]
        if valid or i in (0, 32):
            assert after == (q * 257 if valid else 0), row
        elif i % 8 in (3, 4):
            assert after == before
        else:
            new = (i + 1) * 257
            assert (before ^ after) & (new ^ after) == 0
            mixed |= (after & 255) not in (before & 255, new & 255)
        before = after
    assert mixed, output
assert run("bits_replay", "--run-only", "--restart-cycle", "35", probes=probes, inputs=(split,)) == rows
run("bits_mismatch", "--run-only", *mode, inputs=(split,), probes=outputs, error="cannot change the optional clock mode")

# Q is observed before the edge. The scalar state probes see the new
# value after it. Check both signed widening and a signed comparison.
signed = ("lhd/tests/optional_clock_signed.prp",)
outputs = ["dut.q", "dut.negative"]
lanes = [f"dut.payload[{i}]" for i in range(8)]
for strategy in ("keep", "bypass", "bits", "random"):
    tag = "signed_" + strategy
    randomized = strategy == "random"
    options = bits + random_mode if randomized else ["--set", "compile.clock.optional_gates=" + strategy]
    probes = outputs + lanes if strategy in ("bits", "random") else outputs
    rows = run(tag, *options, probes=probes, inputs=signed)
    before = -11
    mixed = False
    for i, row in enumerate(rows):
        assert row["dut.q"] == before and row["dut.negative"] == int(before < 0), (tag, i, before, row)
        d = -113 if i % 2 == 0 else 44
        if i in (0, 32):
            after = -11
        elif i % 8 == 4:
            after = before
        elif i % 8 in (1, 6) or strategy == "bypass":
            after = d
        elif randomized:
            after = sum(row[lane] << bit for bit, lane in enumerate(lanes))
            if after & 128:
                after -= 256
            assert (before ^ after) & (d ^ after) == 0, row
            mixed |= after not in (before, d)
        else:
            after = before
        if strategy in ("bits", "random"):
            assert sum(row[lane] << bit for bit, lane in enumerate(lanes)) == (after & 255), row
        before = after
    if randomized:
        assert mixed
        assert run(tag + "_replay", "--run-only", "--restart-cycle", "35", probes=probes, inputs=signed) == rows
