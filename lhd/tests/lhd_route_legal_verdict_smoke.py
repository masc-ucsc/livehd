#!/usr/bin/env python3
"""synth.place.legroute.verdict_frame=legal: the stop judges the frame the router gets.

Right before the detailed route the router's own legalizer seats every cell of the handed-over frame (in memory, no
wire) and one plan at real capacity on that legal placement decides. A tiny design: with the real share at 80% the
legal frame passes and the flow routes (route/legal_verdict.json reports both frames); with 5% of the tracks the legal
frame fails, the gate's verdict is only reported, and the flow stops before pass 0 with error class unroutable."""
import json
import os
from pathlib import Path
import subprocess

root = Path(os.environ['TEST_TMPDIR']) / 'route_legal_verdict'
root.mkdir()
data = Path('inou/lefdef/tests/data')
source = root / 'dut.v'
source.write_text('''module dut(input clk, input [7:0] a, input [7:0] b, output reg [8:0] y);
  reg [7:0] ra, rb;
  always @(posedge clk) begin
    ra <= a; rb <= b;
    y <= ra + rb;
  end
endmodule
''')
sdc = root / 'dut.sdc'
sdc.write_text('create_clock -name clk -period 3.6 [get_ports clk]\n')
base = ['lhd/lhd', 'synth', str(source), '--top', 'dut', '-q',
        '--set', f'synth.liberty={data}/sky130hd.lib', '--set', f'synth.lef={data}/sky130hd.tlef,{data}/sky130hd.lef',
        '--set', f'synth.sdc={sdc}', '--set', 'synth.place=true', '--set', 'synth.route=true',
        '--set', 'synth.place.grid.density=8', '--set', 'synth.place.iterations=80',
        '--set', 'synth.place.legroute.area_restarts=0', '--set', 'synth.place.legroute.plan.tile_rounds=1',
        '--set', 'synth.place.legroute.verdict_frame=legal']


def run(name, extra=(), code=0):
    result = root / (name + '.json')
    command = base + list(extra) + ['--workdir', str(root / name), '--result-json', str(result),
                                    '--emit-dir', f'def:{root / name}_def']
    p = subprocess.run(command, capture_output=True, text=True, timeout=180)
    value = json.loads(result.read_text() if result.exists() else p.stdout)
    assert p.returncode == code, (name, p.returncode, value.get('error'), p.stderr[-3000:])
    return value


passes = run('passes', ['--set', 'synth.place.legroute.real_share=0.8'])
assert 'detail_router.route' in passes['recipe'], passes.get('error')
verdict = json.loads((root / 'passes/synth/route/legal_verdict.json').read_text())
assert not verdict['legal_frame']['failure']['failed'], verdict['legal_frame']['failure']
assert verdict['legal_frame']['failure']['model'] == 'real, legal frame', verdict['legal_frame']['failure']
assert verdict['gate_frame']['failure']['model'] == 'real, gate frame', verdict['gate_frame']['failure']
assert verdict['settled'] > 0 and verdict['unsettled'] == 0, verdict
assert (root / 'passes/synth/route/routed.def').is_file()

# 5% of the tracks at real capacity: the gate frame fails too, but with verdict_frame=legal only the legal frame stops.
stopped = run('stopped', ['--set', 'synth.place.legroute.real_share=0.05'], code=13)
assert stopped['status'] == 'fail' and stopped['error']['class'] == 'unroutable', stopped.get('error')
message = stopped['error']['message']
assert 'legal frame' in message and 'legal_verdict.json' in message, message
assert 'continue_on_failure=true' in stopped['error']['hint'], stopped['error']
assert 'detail_router.route' not in stopped['recipe'], stopped['recipe']
work = root / 'stopped/synth'
verdict = json.loads((work / 'route/legal_verdict.json').read_text())
assert verdict['legal_frame']['failure']['failed'], verdict['legal_frame']['failure']
assert json.loads((work / 'route/unroutable.json').read_text())['failed']
assert not (work / 'route/routed.def').exists(), 'nothing is routed'
place_qor = json.loads((work / 'place/qor.json').read_text())
assert place_qor['route']['stopped'] == 'unroutable' and place_qor['route']['verdict_frame'] == 'legal', place_qor['route']

# Force pressure in the conservative plan. A previous fit can save rounds, but
# the router must always check the real capacity, even on a hit.
history = root / 'history'
history_base = [arg.replace('plan.tile_rounds=1', 'plan.tile_rounds=8') for arg in base]
for attempt, share in enumerate(['0.8', '0.8', '0.9']):
    command = history_base + ['--workdir', str(history), '--until', 'global_router',
                              '--set', 'synth.place.legroute.capacity_share=0.05',
                              '--set', 'synth.place.legroute.plan.history=true',
                              '--set', f'synth.place.legroute.real_share={share}']
    if attempt == 1:
        # Restart at the same placement. Repeating GP may change the seed.
        command.extend(['--from', 'global_router'])
    p = subprocess.run(command, capture_output=True, text=True, timeout=180)
    assert p.returncode == 0, p.stderr[-1500:]
    plan = json.loads((history / 'synth/place/final/legroute_plan_selection.json').read_text())
    assert plan['history_hit'] == (attempt == 1), plan['gate']
    assert plan['failure']['model'] == 'real' and not plan['failure']['failed'], plan['failure']
    if attempt == 0:
        cold = plan
    elif attempt == 1:
        assert plan['rounds_run'] < cold['rounds_run'], plan['gate']
        assert plan['selected_round'] == cold['selected_round'], plan['gate']
print('ok')
