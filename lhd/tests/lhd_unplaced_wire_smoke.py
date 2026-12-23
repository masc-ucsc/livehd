#!/usr/bin/env python3
"""Check unplaced wire estimates and cache identity through the synthesis CLI."""
import json
import math
import os
import re
import subprocess
from pathlib import Path

root = Path(os.environ['TEST_TMPDIR'])
tech = Path('tech/lhdfake2n/base')
liberty = root / 'cells.lib'
design = root / 'dut.v'
design.write_text('module dut(input a, b, c, output y); assign y = (a ^ b) & c; endmodule\n')
original = (tech / 'cells.lib').read_text()
no_curve = re.sub(r'default_wire_load\s*:[^;]+;', '', original)
with_node = no_curve.replace('{', '{\n technology_node_nm : 20;', 1)


def run(*settings, warning=False, invalid=False):
    if any(setting.startswith('lef=') for setting in settings):
        settings += ('rcx_rules=',)
    report = root / 'result.json'
    diagnostics = root / 'diagnostics.jsonl'
    diagnostics.unlink(missing_ok=True)
    proc = subprocess.run(['lhd/lhd', 'synth', str(design), '--top', 'dut',
                           '--workdir', str(root / 'work'), '--result-json', str(report),
                           '--emit', f'diagnostics:{diagnostics}', '--set', f'synth.liberty={liberty}',
                           *[arg for setting in settings for arg in ('--set', 'synth.' + setting)], '-q'],
                          capture_output=True, text=True)
    if invalid:
        assert proc.returncode == 2, proc
        assert 'synth.wire_spread' in proc.stderr + report.read_text()
        return
    assert proc.returncode == 0, (proc.stderr[-2000:], report.read_text()[-2000:])
    messages = [json.loads(line) for line in diagnostics.read_text().splitlines()] if diagnostics.exists() else []
    assert sum(m.get('code') == 'unplaced-wire-estimate' for m in messages) == int(warning), messages
    result = json.loads(report.read_text())
    design_report = result['qor']['sta']['designs'][0]
    return design_report['parasitics'], design_report['max_delay'], result['incremental']['sta']


liberty.write_text(with_node)
small, small_delay, _ = run('wire_rc=10,2', warning=True)
large, large_delay, cache = run('wire_rc=10,2', 'tech_node_nm=40', warning=True)
assert small['model'] == large['model'] == 'node_scaled_footprints'
assert math.isclose(large['reference_area_um2'], 4 * small['reference_area_um2'])
assert large_delay > small_delay and cache['misses'] == 1
assert run('wire_rc=10,2', 'tech_node_nm=40', warning=True)[2]['hits'] == 1

rc_file = root / 'wires.tcl'
layers = ('set_cmd_units -resistance ohm -capacitance ff\n'
          'set_layer_rc -layer local_h -resistance 4 -capacitance 2\n'
          'set_layer_rc -layer local_v -resistance 8 -capacitance 6\n')
rc_file.write_text(layers)
mean, _, _ = run(f'wire_rc={rc_file}', warning=True)
assert (mean['resistance_ohm_um'], mean['capacitance_ff_um']) == (6, 4)
rc_file.write_text(layers + 'set_wire_rc -signal -layer local_v\n')
signal, _, _ = run(f'wire_rc={rc_file}', warning=True)
assert (signal['resistance_ohm_um'], signal['capacitance_ff_um']) == (8, 6)

nominal, _, _ = run(warning=True)
assert nominal['rc_source'] == 'nominal_local_metal' and nominal['capacitance_ff_um'] > 0
assert run('wire_rc=0')[0]['model'] == 'disabled'
run('wire_rc=0', 'wire_spread=typo', invalid=True)
run('wire_spread=typo', invalid=True)
lefs = f'lef={tech}/tech.lef,{tech}/cells.lef'
physical, delay, _ = run(lefs)
assert physical['model'] == 'lef_footprints' and physical['rc_source'] == 'LEF'
assert run(lefs, 'place.utilization=0.75')[1] < delay
assert run(lefs, 'tech_node_nm=80')[1] == delay
wider = root / 'wide.lef'
wider.write_text(re.sub(r'(\bSIZE\s+)([.\d]+)(\s+BY\s+)', lambda m: m[1] + str(4 * float(m[2])) + m[3],
                        (tech / 'cells.lef').read_text()))
assert run(f'lef={tech}/tech.lef,{wider}')[1] > delay

# Spread moves only nets with several sinks, and a cached report of the other model is not reused. The region stops at
# the area of all cells, so the shared net needs unrelated ones around it.
single = run(lefs)[1]
design.write_text('module dut(input a, input [7:0] b, input [63:0] c, d, output [7:0] y, output [63:0] z); '
                  'assign y = b & {8{a}}; assign z = c & d; endmodule\n')
packed = run(lefs)[1]
assert run(lefs, 'wire_spread=off')[1] == packed
spread, spread_delay, cache = run(lefs, 'wire_spread=true')
assert spread_delay > packed and cache['misses'] == 1
assert spread['reference_area_um2'] == physical['reference_area_um2']
# A color is one block: every net stretches with the area of the cells around it, and with the size of those cells.
crowded, crowded_delay, cache = run(lefs, 'wire_spread=block')
assert crowded['wire_spread'] == 'block'
assert crowded_delay > packed and cache['misses'] == 1
assert run(f'lef={tech}/tech.lef,{wider}', 'wire_spread=block')[1] > crowded_delay
design.write_text('module dut(input a, input [7:0] b, output [7:0] y); assign y = b & {8{a}}; endmodule\n')
assert run(lefs, 'wire_spread=block')[1] < crowded_delay
design.write_text('module dut(input a, b, c, output y); assign y = (a ^ b) & c; endmodule\n')
assert math.isclose(run(lefs, 'wire_spread=true')[1], single)

liberty.write_text(original)
curve, _, _ = run(warning=True)
assert curve['model'] == curve['rc_source'] == 'liberty_wire_load'
assert curve['capacitance_ff_um'] > 0
liberty.write_text(no_curve)
missing, _, _ = run(warning=True)
assert missing['model'] == missing['rc_source'] == 'unavailable'
block, _, _ = run('wire_spread=block', 'wire_rc=10,2', warning=True)
assert block['model'] == 'liberty_footprints' and block['reference_area_um2'] > 0
