#!/usr/bin/env python3
# This file is distributed under the BSD 3-Clause License. See LICENSE for details.
"""The declared ports of a memory: emitted port count, both source lines of a
conflict, the error|warn choice, and the compile cache."""

import json
import os
import pathlib
import re
import subprocess
import tempfile

LHD = pathlib.Path("lhd/lhd").resolve()

BANK = """pub mod bank(we:Bool, way:U2, a:U5, d:U8, b:U3) -> (q:U32@[0]) {
  reg m:[8]U32:[ports="%s", wensize=4] = nil
  q = 0
  if we { m[a%%8]#[way*8..+8] = d } else { q = m[b] }
}
"""

ROW = """pub mod row(x:Bool, y:Bool, a:U3, d:U16, b:U3) -> (q:U16@[0]) {
  reg m:[8]U16:[ordering="old"] = nil
  if x { m[a]#[0..=7] = d#[0..=7] }
  if y { m[a]#[8..=15] = d#[8..=15] }
  q = m[b]
}
"""

TWO = """pub mod two(x:Bool, y:Bool, a:U3, b:U3, d:U8, r:U3) -> (q:U8@[0]) {
  reg m:[8]U8:[ports="1r1w"] = nil
  if x {
    m[a] = d
  }
  if y {
    m[b] = d
  }
  q = m[r]
}
"""

PICK = """pub comb pick(we:Bool, en:Bool) -> (r:Bool) { r = en%s }
"""

USER = """const pick = import("pick.pick")
pub mod user(we:Bool, en:Bool, a:U3, d:U8) -> (q:U8@[0]) {
  reg m:[8]U8:[ports="1rw"] = nil
  q = %s
  if we { m[a] = d }
  if pick(we=we, en=en) { q = m[a ^ 1] }
}
"""


def lhd(cwd, *args):
    done = subprocess.run([str(LHD), *args], cwd=cwd, text=True, capture_output=True)
    records = []
    for line in (done.stdout + done.stderr).splitlines():
        if line.startswith("{"):
            records.append(json.loads(line))
    ports = [r for r in records if r.get("code", "").startswith("memory-port")]
    return done.returncode, ports, done.stdout + done.stderr


def compile_(cwd, name, *args, workdir=None, ok=True):
    out = f"out_{name}"
    code, ports, text = lhd(cwd, "compile", f"{name}.prp", "--top", f"{name}.{name}", "--emit-dir", f"verilog:{out}", "--workdir",
                            workdir or f"work_{name}", *args)
    assert (code == 0) == ok, text
    verilog = "\n".join(p.read_text() for p in sorted((cwd / out).glob("*.v"))) if ok else ""
    return ports, verilog


def cells(verilog):
    return [(int(r), int(w)) for r, w in re.findall(r"cgen_memory_(?:\w+_)?(\d+)rd_(\d+)wr #", verilog)]


def pin(verilog, name):
    return re.search(rf"\.{name}\(([^)]*)\)", verilog).group(1)


def emitted_ports(d):
    (d / "bank.prp").write_text(BANK % "1rw")
    ports, verilog = compile_(d, "bank")
    assert not ports, ports
    assert cells(verilog) == [(1, 1)], verilog
    assert pin(verilog, "rd_addr_0") == pin(verilog, "wr_addr_0"), verilog
    assert ".WENSIZE(4)" in verilog, verilog
    # The spec travels with the library: the ports are not assigned again.
    code, ports, text = lhd(d, "compile", "bank.prp", "--top", "bank.bank", "--emit-dir", "lg:bank_lg", "--workdir", "work_lg")
    assert code == 0 and not ports, text
    code, ports, text = lhd(d, "compile", "lg:bank_lg", "--top", "bank.bank", "--emit-dir", "verilog:bank_again", "--workdir", "work_again")
    assert code == 0 and not ports, text
    again = "\n".join(p.read_text() for p in (d / "bank_again").glob("*.v"))
    assert cells(again) == [(1, 1)] and pin(again, "rd_addr_0") == pin(again, "wr_addr_0"), again

    (d / "row.prp").write_text(ROW)  # no port spec: one masked write all the same
    _, verilog = compile_(d, "row")
    assert cells(verilog) == [(1, 1)] and ".WENSIZE(2)" in verilog, verilog


def conflict(d):
    (d / "two.prp").write_text(TWO)
    ports, _ = compile_(d, "two", ok=False)
    assert len(ports) == 1, ports
    record = ports[0]
    assert (record["code"], record["category"], record["severity"]) == ("memory-port-limit", "type", "error"), record
    assert 'declares ports="1r1w"' in record["message"] and 'needs ports="1r2w"' in record["message"], record
    assert [n["span"]["start_line"] for n in record["notes"]] == [4, 7], record

    warn = ("--set", "compile.memory_ports=warn")
    cold, verilog = compile_(d, "two", *warn, workdir="cache")
    assert [r["severity"] for r in cold] == ["warning"] and cold[0]["message"] == record["message"], cold
    assert cells(verilog) == [(1, 2)], verilog
    warm, verilog = compile_(d, "two", *warn, workdir="cache")
    assert [(r["message"], r["notes"]) for r in warm] == [(r["message"], r["notes"]) for r in cold], warm
    assert cells(verilog) == [(1, 2)], verilog
    # The severity is part of the cache key.
    compile_(d, "two", workdir="cache", ok=False)


def callee_edit(d):
    (d / "pick.prp").write_text(PICK % " and !we")
    (d / "user.prp").write_text(USER % 0)
    ports, verilog = compile_(d, "user", workdir="user_cache")
    assert not ports and cells(verilog) == [(1, 1)], (ports, verilog)
    (d / "user.prp").write_text(USER % 1)  # the callee is restored
    ports, _ = compile_(d, "user", workdir="user_cache")
    assert not ports, ports
    (d / "pick.prp").write_text(PICK % "")  # only the body the proof read changes
    ports, _ = compile_(d, "user", workdir="user_cache", ok=False)
    assert [r["code"] for r in ports] == ["memory-port-limit"], ports


def main():
    with tempfile.TemporaryDirectory(dir=os.environ.get("TEST_TMPDIR")) as tmp:
        for case in (emitted_ports, conflict, callee_edit):
            where = pathlib.Path(tmp) / case.__name__
            where.mkdir()
            case(where)
    print("PASS")


if __name__ == "__main__":
    main()
