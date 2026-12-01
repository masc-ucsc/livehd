#!/usr/bin/env python3
"""synth.route: routing as the last stage of lhd synth, from the placement's wished positions (3p-pnrflow)."""
import json
import os
from pathlib import Path
import re
import subprocess

root = Path(os.environ['TEST_TMPDIR']) / 'route_stage'
root.mkdir()
data = Path('inou/lefdef/tests/data')
source = root / 'dut.v'
source.write_text('''module dut(input clk, input [15:0] a, input [15:0] b, input [15:0] c, output reg [16:0] y, output reg p,
           output [3:0] k);
  reg [15:0] ra, rb, rc;
  wire [16:0] s = ra + rb + (rc ^ {rb[7:0], ra[15:8]});
  always @(posedge clk) begin
    ra <= a; rb <= b; rc <= c;
    y <= s;
    p <= ^(s[15:0] & rc) | (ra == rb);
  end
  assign k = 4'b0101;  // constant outputs: tie cells, which must sit beside their load
endmodule
''')
sdc = root / 'dut.sdc'
sdc.write_text('create_clock -name clk -period 3.6 [get_ports clk]\n'
               'set_input_delay -clock clk 0.1 [all_inputs]\n'
               'set_output_delay -clock clk 0.1 [all_outputs]\n')
base = ['lhd/lhd', 'synth', str(source), '--top', 'dut', '-q',
        '--set', f'synth.liberty={data}/sky130hd.lib', '--set', f'synth.lef={data}/sky130hd.tlef,{data}/sky130hd.lef',
        '--set', f'synth.sdc={sdc}', '--set', 'synth.place=true',
        # A coarse density grid and a short GP keep each run a few seconds; routing is what this test checks.
        '--set', 'synth.place.grid.density=8', '--set', 'synth.place.iterations=80']


def run(name, extra=(), success=True, emit=True):
    result = root / (name + '.json')
    command = base + list(extra) + ['--workdir', str(root / name), '--result-json', str(result)]
    if emit:
        command += ['--emit-dir', f'def:{root / name}_def']
    p = subprocess.run(command, capture_output=True, text=True, timeout=180)
    value = json.loads(result.read_text() if result.exists() else p.stdout)
    assert (p.returncode == 0) == success, (name, value.get('error'), p.stderr[-2000:])
    return value


# Without routing: the placed DEF is the deliverable and nothing is routed.
plain = run('plain')
assert 'route' not in plain['qor']['place'] and 'pass.route' not in plain['recipe'], plain['recipe']

# With routing: one command, one routed and complete DEF, wires in it, cells still on sites.
routed = run('routed', ['--set', 'synth.route=true'])
route = routed['qor']['place']['route']
assert route['complete'] and route['unrouted'] == 0 and route['findings'] == 0, route
# Tie cells beside their load: a far tie is a long wire for a constant (it once made Sky130HD routing 20 times slower).
assert route['ties'] >= 1 and route['ties_far'] == 0, route
assert 'pass.route' in routed['recipe'], routed['recipe']
delivered = (root / 'routed_def/out.def').read_text()
assert delivered == Path(route['routed_def']).read_text(), 'the emitted DEF is the routed one'
assert ' ROUTED ' in delivered and 'NEW met' in delivered, 'no wires in the delivered DEF'
# The clock tree is built before routing: the router sees the buffers the placement made, not a bare clock net.
assert '__pcrs_clk_' in delivered, 'routing turned the native clock tree on'
# The placement handed over wished positions: the placed DEF of the same run is not required to be legal.
placed_def = (root / 'routed/synth/place/out.def').read_text()
assert placed_def != delivered

# A physical cache hit must export the same route after the generated DEF has been removed.
Path(route['routed_def']).unlink()
(root / 'routed_def/out.def').unlink()
warm = run('routed', ['--set', 'synth.route=true'])
assert 'pass.place.restore' in warm['recipe'], warm['recipe']
assert delivered == (root / 'routed_def/out.def').read_text() == Path(route['routed_def']).read_text()
assert warm['qor']['place']['route'] == route

# The opt-in pricing and siting rules of 3p-pnrflow 0.2 / 0.4 (span layer pricing, cell metal in the global capacity,
# margin 0 with its fallback, the met2-exit site penalty) still route the design completely and cleanly.
opts = run('opts', ['--set', 'synth.route=true', '--set', 'synth.route.span_um=10', '--set', 'synth.route.span_gcells=3',
                    '--set', 'synth.place.legroute.cell_metal_charge=1', '--set', 'synth.route.gcell_cell_margin=0',
                    '--set', 'synth.route.gcell_margin_fallback=true', '--set', 'synth.route.joint_access_m2=1'], emit=False)
opts_route = opts['qor']['place']['route']
assert opts_route['complete'] and opts_route['unrouted'] == 0 and opts_route['findings'] == 0, opts_route

# Wave 1 (3p-pnrflow 2.3): the clock stage with a critical slice routes completely, and the slice is kept with the clock.
# A slice without the clock stage is a usage error.
wave = run('wave1', ['--set', 'synth.route=true', '--set', 'synth.route.clock_stage=true', '--set', 'synth.route.crit_slice_frac=0.15'],
           emit=False)
wave_route = wave['qor']['place']['route']
assert wave_route['complete'] and wave_route['unrouted'] == 0 and wave_route['findings'] == 0, wave_route
assert 'pass.route.crit_slice.nets=' in str(wave['recipe']), wave['recipe']
bad = run('slice_alone', ['--set', 'synth.route=true', '--set', 'synth.route.crit_slice_frac=0.05'], success=False, emit=False)
assert bad['error']['class'] == 'usage' and 'clock stage' in bad['error']['message'], bad

# One legalization without routing (synth.place.wished): wished positions through the optimization steps, and a legal
# placed DEF at the end. Every placed cell is on a row and on the site grid.
wished = run('wished', ['--set', 'synth.place.wished=true'])
assert wished['qor']['place']['legal'] is True and 'route' not in wished['qor']['place'], wished['qor']['place']
wished_def = (root / 'wished_def/out.def').read_text()
rows = {int(m[2]): (int(m[1]), int(m[3])) for m in re.finditer(r'^ROW \S+ \S+ (\d+) (\d+) \S+ DO \d+ BY \d+ STEP (\d+) ', wished_def, re.M)}
cells = re.findall(r'^- \S+ \S+ \+ PLACED \( (\d+) (\d+) \)', wished_def, re.M)
assert rows and len(cells) > 100, (len(rows), len(cells))
for x, y in cells:
    assert int(y) in rows and (int(x) - rows[int(y)][0]) % rows[int(y)][1] == 0, ('cell off its site', x, y)
assert ' ROUTED ' not in wished_def.split('\nNETS ')[1], 'a placement-only run delivers no wires'

# Routing needs placement, timing and the clock tree.
command = ['lhd/lhd', 'synth', str(source), '--top', 'dut', '-q', '--set', f'synth.liberty={data}/sky130hd.lib',
           '--set', f'synth.lef={data}/sky130hd.tlef,{data}/sky130hd.lef', '--set', f'synth.sdc={sdc}', '--set', 'synth.route=true',
           '--result-json', str(root / 'no_place.json')]
subprocess.run(command, capture_output=True, text=True, timeout=180)
bad = json.loads((root / 'no_place.json').read_text())
assert bad['status'] == 'fail' and bad['error']['class'] == 'usage' and 'synth.route' in bad['error']['message'], bad
for flag in ('false', '0'):
    bad = run('no_clock', ['--set', 'synth.route=true', '--set', f'synth.place.pcrs.clock={flag}'], success=False, emit=False)
    assert bad['error']['class'] == 'usage' and 'clock' in bad['error']['message'], bad
print('ok')
