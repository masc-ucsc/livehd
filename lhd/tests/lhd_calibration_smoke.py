#!/usr/bin/env python3
"""A GR calibration probe can seed a real run but cannot count as a routed design."""
import json
import os
from pathlib import Path
import subprocess

work = Path(os.environ['TEST_TMPDIR']) / 'calibration'
work.mkdir()
src = work / 'add.v'
src.write_text('''module add(input clk, input [7:0] a, b, output reg [8:0] y);
  reg [7:0] ra, rb;
  always @(posedge clk) begin
    ra <= a; rb <= b;
    y <= ra + rb;
  end
endmodule
''')
sdc = work / 'add.sdc'
sdc.write_text('create_clock -name clk -period 3.6 [get_ports clk]\n')
data = Path('inou/lefdef/tests/data')
args = ['lhd/lhd', 'synth', str(src), '--top', 'add', '--workdir', str(work), '-q',
        '--result-json', str(work / 'result.json')]
for opt in [f'liberty={data}/sky130hd.lib', 'rcx_rules=', f'lef={data}/sky130hd.tlef,{data}/sky130hd.lef',
            f'sdc={sdc}', 'place=true', 'route=true', 'place.calibrate=true', 'place.grid.density=8',
            'place.iterations=80', 'place.legroute.area_restarts=0', 'place.legroute.plan.tile_rounds=1',
            'place.legroute.real_share=0.8', 'place.area_search.start=0.6', 'place.area_search.max=0.7']:
    args += ['--set', 'synth.' + opt]


def run(*extra):
    subprocess.run(args + list(extra), check=True)
    profile = json.loads((work / 'place_calibration.json').read_text())
    result = json.loads((work / 'result.json').read_text())
    return profile, result


probe, partial = run('--until', 'global_router', '--set', 'synth.place.calibrate.extra=1')
assert 'detail_router.route' not in partial['recipe']
assert not probe['reused'] and len(probe['trials']) in (2, 3), probe
assert all(t['passed'] and not t['dr'] for t in probe['trials']), probe
assert any(c['pins'] for c in probe['colors'].values()), probe
full, result = run()
assert full['reused'] and full['trials'][:-1] == probe['trials'], full
assert full['trials'][-1]['dr'] and full['trials'][-1]['passed'], full
assert result['qor']['place']['route']['complete']
assert (work / 'synth/route/routed.def').is_file()
# A different timing target must discard both the curve and local hints.
sdc.write_text('create_clock -name clk -period 4.0 [get_ports clk]\n')
changed, _ = run('--until', 'global_router')
assert not changed['reused'] and len(changed['trials']) == 1, changed
assert changed['identity'] != full['identity']
cold, _ = run('--until', 'global_router', '--set', 'lhd.incremental=false')
assert not cold['reused'] and len(cold['trials']) == 1, cold
