#!/usr/bin/env python3
"""synth.place.window.*: a windowed macro move on a finished lhd.steps=light run (--from final_plan.clock_tree). The
moved run keeps the macro at the requested position through the final clock tree and legalization; its matched control
(place.window.apply=false) leaves the macro where it was; both are legal and report the same box."""
import json
import os
from pathlib import Path
import re
import shutil
import subprocess

root = Path(os.environ['TEST_TMPDIR']) / 'window_edit'
root.mkdir()
data = Path('inou/lefdef/tests/data').absolute()
lhd = str(Path('lhd/lhd').absolute())

library = root / 'cells.lib'
library.write_text((data / 'sky130hd.lib').read_text() + """
library(sram_view) {
 type(DATA) { bit_width: 5; bit_from: 4; bit_to: 0; }
 type(ADDR) { bit_width: 3; bit_from: 2; bit_to: 0; }
 cell(test_sram) {
  area : 256;
  memory() { type: ram; address_width: 3; word_width: 5; }
  pin(CLK) { direction: input; clock: true; capacitance: 0.002; }
  pin(WE) { direction: input; capacitance: 0.002; }
  bus(A) { direction: input; bus_type: ADDR; capacitance: 0.002; }
  bus(D) { direction: input; bus_type: DATA; capacitance: 0.002; }
  bus(Q) { direction: output; bus_type: DATA;
    timing() { related_pin: "CLK"; timing_type: rising_edge;
      cell_rise(scalar) { values("0.2"); } cell_fall(scalar) { values("0.2"); }
      rise_transition(scalar) { values("0.05"); } fall_transition(scalar) { values("0.05"); } }
  }
 }
}
""")
lef = root / 'ram.lef'
pins = [('CLK', 'INPUT', 0, 1), ('WE', 'INPUT', 0, 2)]
pins += [(f'A[{i}]', 'INPUT', 0, 3 + i) for i in range(3)]
pins += [(f'D[{i}]', 'INPUT', 0, 7 + i) for i in range(5)]
pins += [(f'Q[{i}]', 'OUTPUT', 15.8, 2 + i) for i in range(5)]
lef.write_text('VERSION 5.8 ;\nMACRO test_sram\n CLASS BLOCK ; SIZE 16 BY 16 ; SYMMETRY X Y ;\n' + ''.join(
    f' PIN {n}\n  DIRECTION {direction} ; USE SIGNAL ;\n  PORT LAYER met1 ; RECT {x} {y} {x+.1} {y+.1} ; END\n END {n}\n'
    for n, direction, x, y in pins) + 'END test_sram\nEND LIBRARY\n')
source = root / 'top.v'
source.write_text("""module top(input clk, we, input [2:0] a, input [4:0] d, output reg [4:0] q);
 reg [2:0] ra; reg [4:0] rd; reg rwe;
 wire [4:0] mid;
 always @(posedge clk) begin ra <= a; rd <= d ^ {5{we}}; rwe <= we; q <= mid + rd; end
 test_sram ram0(.CLK(clk), .WE(rwe), .A(ra), .D(rd), .Q(mid));
endmodule
""")
sdc = root / 'top.sdc'
sdc.write_text('create_clock -name clk -period 10 [get_ports clk]\n')


def flow(w):
    return [lhd, 'synth', str(source), '--top', 'top', '-q',
            '--set', 'synth.mapper=abc', '--set', f'synth.liberty={library}', '--set', 'synth.rcx_rules=', '--set', f'synth.lef={data}/sky130hd.tlef,{data}/sky130hd.lef,{lef}',
            '--set', f'synth.sdc={sdc}', '--set', 'synth.place=true', '--set', 'synth.place.legalize=true', '--set', 'synth.clock.tree=true',
            '--set', 'synth.place.utilization=0.15', '--set', 'synth.place.density=0.5', '--set', 'synth.place.halo_tracks=0.5',
            '--set', 'synth.place.grid.density=8', '--set', 'synth.place.iterations=80', '--set', 'lhd.steps=light',
            '--workdir', str(w)]


def run(args, name, code=0):
    result = root / (name + '.json')
    p = subprocess.run(args + ['--result-json', str(result)], capture_output=True, text=True, timeout=200, cwd=root)
    value = json.loads(result.read_text()) if result.exists() else {}
    assert p.returncode == code, (name, p.returncode, value.get('error'), p.stderr[-3000:])
    return value


def macro(w):
    text = (w / 'synth/place/out.def').read_text()
    dbu = int(re.search(r'UNITS DISTANCE MICRONS (\d+)', text).group(1))
    m = re.search(r'^\s*- (\S+) test_sram \+ \w+ \( (-?\d+) (-?\d+) \)', text, re.M)
    die = [int(v) / dbu for v in re.search(r'DIEAREA \( (-?\d+) (-?\d+) \) \( (-?\d+) (-?\d+) \)', text).groups()]
    return m.group(1), int(m.group(2)) / dbu, int(m.group(3)) / dbu, die


base = root / 'base'
run(flow(base), 'full')
name, x, y, die = macro(base)
# 4.6 um is a whole number of sites and of met1 tracks: the pins stay on their tracks.
to = x + 4.6 if x + 4.6 + 16 + 1 < die[2] else x - 4.6
move = f'synth.place.window.move={name},{to:.3f},{y:.3f}'


def trial(tag, extra, code=0):
    w = root / tag
    shutil.copytree(base, w, symlinks=True)
    value = run(flow(w) + ['--from', 'final_plan.clock_tree', '--set', move] + extra, tag, code)
    return w, value


moved, value = trial('moved', [])
report = json.loads((moved / 'synth/place/window_edit.json').read_text())
assert report['applied'] and report['macro'] == name, report
_, mx, my, _ = macro(moved)
assert abs(mx - to) < 1e-3 and abs(my - y) < 1e-3, (mx, my, to, y)
assert value['qor']['place']['legal'], value['qor']['place']

control, value = trial('control', ['--set', 'synth.place.window.apply=false'])
other = json.loads((control / 'synth/place/window_edit.json').read_text())
assert not other['applied'] and other['box_um'] == report['box_um'], (other, report)
_, cx, cy, _ = macro(control)
assert abs(cx - x) < 1e-3 and abs(cy - y) < 1e-3, (cx, cy, x, y)
assert value['qor']['place']['legal'], value['qor']['place']

spread, value = trial('spread', ['--set', 'synth.place.window.iterations=1000'])
spread_report = json.loads((spread / 'synth/place/window_edit.json').read_text())
assert spread_report['applied'] and spread_report['box_um'] == report['box_um'], spread_report
_, sx, sy, _ = macro(spread)
assert abs(sx - to) < 1e-3 and abs(sy - y) < 1e-3, (sx, sy, to, y)
assert value['qor']['place']['legal'], value['qor']['place']

# The edit needs a checkpoint to start from, and a macro to move.
refused = run(flow(root / 'fresh') + ['--set', move], 'fresh', 2)
assert '--from final_plan.clock_tree' in refused['error']['hint'], refused['error']
w = root / 'unknown'
shutil.copytree(base, w, symlinks=True)
refused = run(flow(w) + ['--from', 'final_plan.clock_tree', '--set', 'synth.place.window.move=nothing,1,1'], 'unknown', 7)
assert 'nothing' in refused['error']['message'], refused['error']
print('ok')
