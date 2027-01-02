#!/usr/bin/env python3
"""synth.route: routing as the last stage of lhd synth, from the placement's wished positions."""
import json
import os
from pathlib import Path
import re
import subprocess
import time
import urllib.request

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
default_lefs = f'{data}/sky130hd.tlef,{data}/sky130hd.lef'
base = ['lhd/lhd', 'synth', str(source), '--top', 'dut', '-q',
        '--set', f'synth.liberty={data}/sky130hd.lib',
        '--set', f'synth.sdc={sdc}', '--set', 'synth.place=true',
        # A coarse density grid and a short GP keep each run a few seconds; routing is what this test checks.
        '--set', 'synth.place.utilization=0.40', '--set', 'synth.place.area_restarts=0',
        '--set', 'synth.place.grid.density=8', '--set', 'synth.place.iterations=80']


def run(name, extra=(), success=True, emit=True, lefs=default_lefs):
    result = root / (name + '.json')
    command = base + ['--set', 'synth.rcx_rules=', '--set', f'synth.lef={lefs}'] + list(extra) + ['--workdir', str(root / name), '--result-json', str(result)]
    if emit:
        command += ['--emit-dir', f'def:{root / name}_def']
    p = subprocess.run(command, capture_output=True, text=True, timeout=180)
    value = json.loads(result.read_text() if result.exists() else p.stdout)
    assert (p.returncode == 0) == success, (name, value.get('error'), p.stderr[-2000:])
    return value


# Without routing: the placed DEF is the deliverable and nothing is routed.
plain = run('plain')
assert 'route' not in plain['qor']['place'] and 'detail_router.route' not in plain['recipe'], plain['recipe']
assert not plain['qor']['place']['cells_legalized'], plain['qor']['place']

# With routing: one command, one routed and complete DEF, wires in it, cells still on sites.
routed = run('routed', ['--set', 'synth.route=true'])
route = routed['qor']['place']['route']
assert route['complete'] and route['unrouted'] == 0 and route['findings'] == 0, route
# Tie cells beside their load: a far tie is a long wire for a constant (it once made Sky130HD routing 20 times slower).
assert route['ties'] >= 1 and route['ties_far'] == 0, route
assert 'detail_router.route' in routed['recipe'], routed['recipe']
delivered = (root / 'routed_def/out.def').read_text()
assert delivered == Path(route['routed_def']).read_text(), 'the emitted DEF is the routed one'
assert ' ROUTED ' in delivered and 'NEW met' in delivered, 'no wires in the delivered DEF'
# The clock tree is built before routing: the router sees the buffers the placement made, not a bare clock net.
assert '__pcrs_clk_' in delivered, 'routing turned the native clock tree on'
# The placement handed over wished positions: the placed DEF of the same run is not required to be legal.
placed_def = (root / 'routed/synth/place/out.def').read_text()
assert placed_def != delivered
# Every cell has a legal site before the guides and the first wire, so the router seats none for a net.
stats = json.loads((root / 'routed/synth/route/stats.json').read_text())
assert stats.get('settle_cells', 0) == 0, stats

# A physical cache hit must export the same route after the generated DEF has been removed.
Path(route['routed_def']).unlink()
(root / 'routed_def/out.def').unlink()
warm = run('routed', ['--set', 'synth.route=true'])
assert 'physical_cache.lookup' in warm['recipe'], warm['recipe']
assert delivered == (root / 'routed_def/out.def').read_text() == Path(route['routed_def']).read_text()
assert warm['qor']['place']['route'] == route

# Route the staged clock and signals with colored li1 ports in this library.
colored_tech = root / 'colored.tlef'
colored_cells = root / 'colored.lef'
tech_text = (data / 'sky130hd.tlef').read_text().replace('VERSION 5.7', 'VERSION 5.8')
cell_text = (data / 'sky130hd.lef').read_text().replace('VERSION 5.7', 'VERSION 5.8')
tech_text, layers = re.subn(r'(LAYER li1\s+TYPE ROUTING ;)', r'\1\n  MASK 2 ;', tech_text)
cell_text, rects = re.subn(r'(PORT\s+LAYER li1 ;\s+RECT) ', r'\1 MASK 2 ', cell_text)
assert layers == 1 and rects > 0
colored_tech.write_text(tech_text)
colored_cells.write_text(cell_text)
clock = run('clock_stage', ['--set', 'synth.route=true', '--set', 'synth.clock.route_stage=true'],
            emit=False, lefs=f'{colored_tech},{colored_cells}')
clock_route = clock['qor']['place']['route']
assert clock_route['complete'] and clock_route['unrouted'] == 0 and clock_route['findings'] == 0, clock_route
assert 'global_router.clock_route.cells=' in str(clock['recipe']), clock['recipe']

# One legalization without routing (synth.place.wished): wished positions through the optimization steps, and a legal
# placed DEF at the end. Every placed cell is on a row and on the site grid.
wished = run('wished', ['--set', 'synth.place.wished=true', '--set', 'synth.place.legalize=true'])
assert wished['qor']['place']['legal'] is True and 'route' not in wished['qor']['place'], wished['qor']['place']
wished_def = (root / 'wished_def/out.def').read_text()
rows = {int(m[2]): (int(m[1]), int(m[3])) for m in re.finditer(r'^ROW \S+ \S+ (\d+) (\d+) \S+ DO \d+ BY \d+ STEP (\d+) ', wished_def, re.M)}
cells = re.findall(r'^- \S+ \S+ \+ PLACED \( (\d+) (\d+) \)', wished_def, re.M)
assert rows and len(cells) > 100, (len(rows), len(cells))
for x, y in cells:
    assert int(y) in rows and (int(x) - rows[int(y)][0]) % rows[int(y)][1] == 0, ('cell off its site', x, y)
assert ' ROUTED ' not in wished_def.split('\nNETS ')[1], 'a placement-only run delivers no wires'

# Pre-routing needs legal cell sites: refused as a usage error unless the cells are legalized before it.
refused = run('preroute_unlegalized', ['--set', 'synth.place.preroute=true', '--set', 'synth.place.pg=auto'], success=False,
              emit=False)
assert refused['error']['class'] == 'usage' and 'synth.place.legalize=true' in refused['error']['hint'], refused['error']

# Routing needs placement, timing and the clock tree.
command = ['lhd/lhd', 'synth', str(source), '--top', 'dut', '-q', '--set', f'synth.liberty={data}/sky130hd.lib',
           '--set', 'synth.rcx_rules=',
           '--set', f'synth.lef={data}/sky130hd.tlef,{data}/sky130hd.lef', '--set', f'synth.sdc={sdc}', '--set', 'synth.route=true',
           '--result-json', str(root / 'no_place.json')]
subprocess.run(command, capture_output=True, text=True, timeout=180)
bad = json.loads((root / 'no_place.json').read_text())
assert bad['status'] == 'fail' and bad['error']['class'] == 'usage' and 'synth.route' in bad['error']['message'], bad
for flag in ('false', '0'):
    bad = run('no_clock', ['--set', 'synth.route=true', '--set', f'synth.clock.tree={flag}'], success=False, emit=False)
    assert bad['error']['class'] == 'usage' and 'clock' in bad['error']['message'], bad

# The GUI pauses before handing wished positions to the router, then shows the delivered placement.
gui_log = root / 'gui.log'
with gui_log.open('w') as log:
    # The GUI keeps a fixed placement without the headless learning trials. Give the router
    # enough search budget to finish repairing blocked pins on that placement.
    proc = subprocess.Popen(base + ['--set', 'synth.rcx_rules=', '--set', f'synth.lef={default_lefs}', '--set', 'synth.route=true', '--gui-interactive', '--gui-no-open',
                                    '--set', 'synth.dr.recover_expansion_ratio=3',
                                    '--set', 'synth.place.gui.break=route', '--workdir', str(root / 'gui'),
                                    '--result-json', str(root / 'gui.json')], stdout=log, stderr=log)
try:
    def wait(probe, timeout=45):
        deadline = time.monotonic() + timeout
        while time.monotonic() < deadline:
            if value := probe():
                return value
            assert proc.poll() is None, gui_log.read_text()[-3000:]
            time.sleep(0.025)
        raise AssertionError(gui_log.read_text()[-3000:])

    url = wait(lambda: re.search(r'http://127\.0\.0\.1:\d+/\?t=\S+', gui_log.read_text())).group(0)
    host, token = url.split('/?t=')

    def request(path, command=None):
        body = None if command is None else json.dumps(command).encode()
        with urllib.request.urlopen(f'{host}/{path}?t={token}', data=body, timeout=10) as response:
            return json.load(response)

    def state_matches(predicate):
        state = request('state')
        assert state['state'] != 'failed', state
        return state if predicate(state) else None

    def send(cmd, **fields):
        assert request('cmd', dict(cmd=cmd, **fields))['ok'], (cmd, fields)

    gate = wait(lambda: state_matches(lambda state: state['state'] == 'gate' and state['gate'] == 'route'))
    assert gate['stop'] == 'route' and gate['reason'] == 'breakpoint', gate
    assert not gate['legalize_available'], gate
    assert not (root / 'gui/synth/route/routed.def').exists()
    send('continue')
    wait(lambda: state_matches(lambda state: state['finished']))
    assert request('design')['phase'] == 'routed'
    send('finish')
    assert proc.wait(timeout=20) == 0, gui_log.read_text()[-3000:]
    result = json.loads((root / 'gui.json').read_text())
    assert result['qor']['place']['route']['complete'], result.get('error', result['qor']['place']['route'])
finally:
    if proc.poll() is None:
        proc.kill()
        proc.wait(timeout=10)
print('ok')
