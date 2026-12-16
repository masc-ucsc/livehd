# This file is distributed under the BSD 3-Clause License. See LICENSE for details.
"""Synthetic, renamed Liberty cells and full-netlist checks for direct generation."""

import os
from pathlib import Path

from compare import measure


def pair(name, pins, functions, forbidden=False):
    cell = f"cell({name}) {{ area: 1;\n"
    if forbidden:
        cell += "dont_use: true;\n"
    for pin in pins:
        cell += f"pin({pin}) {{ direction: input; capacitance: 0.002; }}\n"
    for out, function in functions:
        cell += f'pin({out}) {{ direction: output; function: "{function}";\n'
        for pin in pins:
            cell += f'timing() {{ related_pin: "{pin}"; timing_sense: non_unate;\n'
            for table in ["cell_rise", "cell_fall", "rise_transition", "fall_transition"]:
                cell += f'{table}(ware_test) {{ values("0.1, 0.2", "0.2, 0.3"); }}\n'
            cell += "}\n"
        cell += "}\n"
    return cell + "}\n"


root = Path(os.environ["TEST_TMPDIR"])
base = Path("inou/lefdef/tests/data/sky130hd.lib")
lib = root / "test.lib"
text = base.read_text().rstrip()[:-1] + """
lu_table_template(ware_test) {
  variable_1: input_net_transition;
  variable_2: total_output_net_capacitance;
  index_1("0.01, 0.1");
  index_2("0.001, 0.1");
}
"""
# A single-output library with only clearable registers. A plain write or
# synchronous read requires the otherwise unused active-low clear to be high.
single = root / "single.lib"
single.write_text(text.replace('ff ("IQ","IQ_N") {', 'pin (RN) { direction: input; } ff ("IQ","IQ_N") { clear: "!RN";')
                  + pair("combine", "pqr", [("w", "p | (q & r)")]) + "}\n")
half = [("hi", "x & y"), ("lo", "x ^ y")]
full = [("par", "!(x ^ y ^ z)"), ("next", "!((x&y)|(y&z)|(x&z))")]
text += pair("forbidden", "xy", half, True)
text += pair("two", "xy", half)
text += pair("three", "zxy", full)
no_lookahead = root / "pairs_only.lib"
no_lookahead.write_text(text + "}\n")
text += pair("either", "pqr", [("w", "!(p | (q & r))")])
text += pair("both", "pqr", [("w", "!(p & (q | r))")])
lib.write_text(text + "}\n")


def check(mapper, kind, expected, *extra, library=lib, rtl=None):
    result = measure("lhd/lhd", root, library, mapper, kind, 4, True, verify=True, extra=extra, text=rtl)
    assert result[0] == expected, result[:5]
    net = (root / f"{mapper}_{kind}4_1.mapped.v").read_text()
    assert "forbidden" not in net
    if expected.startswith("paired"):
        assert "three " in net, net[:400]
        if rtl is None or "a-b" not in rtl and "+a_cin" not in rtl:
            assert "two " in net, net[:400]
    if expected != "fallback":
        assert "input_fanout=1" in result[-1], result[-1][-800:]
    return net
