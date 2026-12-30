#!/usr/bin/env python3
"""Carry a grouped synthesis request through PCRS and recheck real data paths."""
import json
import os
from pathlib import Path
import shutil
import subprocess

root = Path(os.environ['TEST_TMPDIR'])
data = Path('tech/lhdfake2n/base')
source = root / 'pipe.v'
source.write_text('''
module pipe(input clk, input [15:0] a,b,c,d, output reg [15:0] q);
  reg [15:0] x,y,z,w,m,n,t;
  always @(posedge clk) begin
    x <= a; y <= b; z <= c; w <= d;
    m <= (x ^ y) ^ ((x & z) | (y ^ w));
    n <= m; t <= n; q <= t;
  end
endmodule
''')
sdc = root / 'pipe.sdc'
sdc.write_text('create_clock -name clk -period 0.034 [get_ports clk]\n'
               'set_input_delay -clock clk 0 [get_ports {a* b* c* d*}]\n'
               'set_output_delay -clock clk 0 [all_outputs]\n')
settings = []
for setting in ('synth.mapper=bsyn', f'synth.liberty={data}/cells.lib', f'synth.sdc={sdc}',
                'synth.fanout.max=8', 'lhd.incremental=false', 'synth.backsynth.arrival_credit=true',
                'synth.backsynth.retime=true', 'synth.rcx_rules=', f'synth.lef={data}/tech.lef,{data}/cells.lef',
                'synth.place=true', 'synth.place.utilization=0.30', 'synth.route=true', 'synth.place.pcrs=true',
                'synth.clock.tree=true', 'synth.place.virtual_buffers.after_gr=true',
                'synth.place.virtual_buffers.repeaters=true', 'synth.place.virtual_buffers.gcell_plan=true',
                'synth.clock.tree.after_gr=true', 'synth.dr.gcell_repair=true', 'lhd.steps=light'):
    settings.extend(['--set', setting])


def run(work, *extra):
    """The result of the flow in `work`, what its clock tree reports about the schedule, and the routed design."""
    result = work.with_suffix('.json')
    subprocess.run(['lhd/lhd', 'synth', str(source), '--top', 'pipe', '--workdir', str(work), '--result-json', str(result), *settings, *extra],
                   check=True)
    clock = json.loads((work / 'synth/place/pcrs_clock.json').read_text())['useful_skew']
    return json.loads(result.read_text()), clock, (work / 'synth/route/routed.def').read_bytes()


work = root / 'physical'
d, clock, routed = run(work)
bsyn = d['qor']['bsyn']
assert bsyn['cover_calls'] > 0 and bsyn['calls'] <= bsyn['call_limit']
plan = bsyn['path_schedule']
assert plan['complete'] and plan['credited_pins'] > 1
# A stage on a port chain can miss setup even though that chain's
# period bound is already below the aim. Preserve the worst path's turn.
assert plan['free_lower_bound_ps'] < plan['period_ps']
assert any(p['limiting'] and p['setup_ps'] < 0 for p in plan['paths'])
assert not any(p['blocks_aim'] for p in plan['paths'])
assert plan['reserved'] and any(r['setup_ps'] > 0 for r in plan['reserved'])
assert all(r['setup_ps'] >= 0 and r['hold_ps'] >= 0 for r in plan['reserved'])
assert any(p['credit_ps'] and not p['port'] for p in plan['paths'])
assert all(p['credit_ps'] == 0 for p in plan['paths'] if p['port'])
requests = [r for r in clock['arrival_requests'] if 'synthesis_credit_ps' in r]
assert not clock['unmatched_credits_ps'], clock['unmatched_credits_ps']
assert len(requests) == plan['credited_pins'], requests
assert all(0 < abs(r['synthesis_credit_ps']) <= .05 * plan['period_ps'] + 1e-6 for r in requests)
assert all(r['built_ps'] is not None for r in requests)
assert clock['failing_outputs'] and all(p['launch_insertion_ps'] > 0 for p in clock['failing_outputs'])
# A refused schedule leaves the ordinary tree. That no cell of this library has a limit for its clock pulses is no reason to refuse a tree.
assert clock['schedule_setup_ps'] >= clock['unbalanced_setup_ps'] - 1e-3, clock
assert clock['window_decision'] != 'missing_pulse_check', clock
steps = d['recipe']
built = next(i for i, step in enumerate(steps) if step.startswith('final_plan.clock_tree.buffers='))
checked = next(i for i, step in enumerate(steps) if step.startswith('global_router.path_size.'))
assert checked > built

# A restart does not run the synthesis again. Each entry after it has the arrivals that the synthesis asked for.
for step in ('fp_plan.boundary_resynth', 'final_plan.optimize'):
    copy = root / step
    shutil.copytree(work, copy, symlinks=True)
    _, again, routed_again = run(copy, '--from', step)
    assert again['arrival_requests'] == clock['arrival_requests'], (step, again['arrival_requests'])
    assert routed_again == routed, step


def refused(*settings):
    result = root / 'refused.json'
    cmd = ['lhd/lhd', 'synth', str(source), '--top', 'pipe', '--workdir', str(root / 'refused'), '--result-json', str(result)]
    for setting in (f'synth.liberty={data}/cells.lib', f'synth.lef={data}/tech.lef,{data}/cells.lef', 'synth.rcx_rules=', *settings):
        cmd.extend(['--set', setting])
    run = subprocess.run(cmd, capture_output=True, text=True)
    error = json.loads(result.read_text())['error']
    assert run.returncode == 2 and error['class'] == 'usage', error
    return error


# Both switches work on local sizing. A refusal names the switch, not an option that the command does not have.
constraint = f'synth.sdc={sdc}'
for switch in ('synth.backsynth.arrival_credit', 'synth.backsynth.retime'):
    assert refused(f'{switch}=true')['message'].startswith(f'{switch} requires '), switch
    error = refused(f'{switch}=true', constraint, 'synth.timing.local_sizing=false')
    assert error['message'].startswith(switch) and 'synth.timing.local_sizing=false' in error['message'], error
assert refused('synth.timing.local_sizing=true')['message'].startswith('synth.timing.local_sizing requires ')
# The placement builds the trees itself in these runs. The hint names what it depends on.
for switch in ('synth.timing.local_sizing', 'synth.backsynth.virtual_buffers', 'synth.backsynth.arrival_credit'):
    for setting in ('synth.place.virtual_data_buffers.realize=true', 'synth.place.virtual_buffers=false'):
        error = refused(f'{switch}=true', constraint, 'synth.place=true', setting)
        assert error['message'].startswith(switch) and setting.split('=')[0] in error['hint'], (setting, error)
