#!/usr/bin/env python3
"""Write a polished revmap search case as synth/qor/revmap/<name>.{prp,v,sdc}.

Usage: python3 synth/qor/revmap_export.py CASE_DIR NAME [DEST]
CASE_DIR is a search case that revmap_polish.py processed (final_ref.v and polish.json).
"""

import json
import sys
from pathlib import Path

case, name = Path(sys.argv[1]), sys.argv[2]
dest = Path(sys.argv[3] if len(sys.argv) > 3 else "synth/qor/revmap")
polish = json.loads((case / "polish.json").read_text())
ref, syn = polish["final"], polish["def"]
netlist = (case / "final_ref.v").read_text().replace("/* verilator lint_off WIDTH */\n", "")
(dest / f"{name}.v").write_text(
    f"// Reference mapping for {name}.prp in lhdfake2n base cells (revmap search {case.name}).\n"
    f"// Reference: area {ref['area']:.6f}, delay {ref['delay'] * 1000:.2f} ps.\n"
    f"// Default synthesis when generated: area {syn['area']:.6f}, delay {syn['delay'] * 1000:.2f} ps "
    f"(area*delay^2 x{syn['adp2'] / ref['adp2']:.2f}).\n" + netlist)
(dest / f"{name}.prp").write_text(f"/*\n:name: {name}\n*/\n" + (case / "top.prp").read_text())
(dest / f"{name}.sdc").write_text((case / "top.sdc").read_text())
