#!/usr/bin/env python3
# This file is distributed under the BSD 3-Clause License. See LICENSE for details.
"""A run without --workdir removes its scratch directory, unless it names an output there."""

import os
import shutil
import subprocess
from pathlib import Path

root = Path(os.environ["TEST_TMPDIR"])
scratch = root / "scratch"
scratch.mkdir()
good = root / "good.prp"
good.write_text("pub mod t(a:U4) -> (q:U4@[0]) {\n  q = a\n}\n")
other = root / "other.prp"
other.write_text("pub mod t(a:U4) -> (q:U4@[0]) {\n  q = a ^ 1\n}\n")
checked = root / "checked.prp"
checked.write_text('pub mod t(a:U4) -> (q:U4@[0]) {\n  q = a\n  assert(q == a, "same")\n}\n')


def run(*args):
    out = subprocess.run(["lhd/lhd", *map(str, args)], env={**os.environ, "TMPDIR": str(scratch)}, text=True,
                         stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
    return out.returncode, out.stdout, [str(p) for p in scratch.iterdir()]


for name, passes, args in (
    ("compile", True, ("compile", good, "--top", "t")),
    ("missing file", False, ("compile", root / "none.prp", "--top", "t")),
    ("lec", True, ("lec", "--ref", good, "--impl", good, "--top", "t.t")),
    ("refuted lec", False, ("lec", "--ref", good, "--impl", other, "--top", "t.t")),
):
    code, text, left = run(*args)
    assert (code == 0) == passes, f"{name}: {code}\n{text}"
    assert not left, f"{name} left {left}"

code, text, left = run("formal", "verify", checked, "--top", "t.t")
assert len(left) == 1 and left[0] in text, f"formal verify names its report: {left}\n{text}"
assert (Path(left[0]) / "formal_report.json").is_file(), left
shutil.rmtree(left[0])

# A cross-check that does not decide names its log.
checker = root / "lgcheck.sh"
checker.write_text("#!/bin/sh\necho undecided\nexit 3\n")
checker.chmod(0o755)
os.environ["LHD_LGCHECK"] = str(checker)
code, text, left = run("lec", "--ref", good, "--impl", good, "--top", "t.t", "--set", "formal.effort=proof", "--set", "formal.solver=lgyosys")
assert code != 0 and len(left) == 1 and left[0] in text, f"the cross-check names its log: {code} {left}\n{text}"
