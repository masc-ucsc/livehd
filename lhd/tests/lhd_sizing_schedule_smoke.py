#!/usr/bin/env python3
"""The optional synthesis netlist must not change the continuing physical run."""
import json
import os
from pathlib import Path
import re
import subprocess

root = Path(os.environ['TEST_TMPDIR'])
data = Path('tech/lhdfake2n/base')
source = root / 'chip.v'
source.write_text('''
module chip(input clk, input [3:0] a, output reg [15:0] q);
  reg enable;
  always @(posedge clk) enable <= ^a;
  for (genvar i=0; i<16; i=i+1) begin
    always @(posedge clk) q[i] <= enable ^ (q[(i+1) % 16] & a[i%4]);
  end
endmodule
''')
sdc = root / 'chip.sdc'
sdc.write_text('create_clock -name clk -period 0.060 [get_ports clk]\n'
               'set_input_delay -clock clk 0 [get_ports a*]\n'
               'set_output_delay -clock clk 0 [all_outputs]\n')


def run(name, export, physical=True, local=True, force=False, constrained=True):
    work = root / name
    result = work.with_suffix('.json')
    net = work.with_suffix('.v')
    cmd = ['lhd/lhd', 'synth', str(source), '--top', 'chip', '--workdir', str(work),
           '--result-json', str(result), '--stats', '--emit', f'verilog:{net}']
    if export:
        cmd += ['--emit-dir', f'synth-lg:{root}/{name}_export']
    settings = ['synth.mapper=bsyn', f'synth.liberty={data}/cells.lib',
                'synth.fanout.max=4', 'lhd.incremental=false', 'synth.backsynth.rounds=0',
                'synth.backsynth.cell_work=0', 'synth.rcx_rules=', f'synth.lef={data}/tech.lef,{data}/cells.lef']
    if constrained:
        settings.append(f'synth.sdc={sdc}')
    if force:
        settings.append('synth.place.virtual_data_buffers.realize=true')
    if name == 'auto_copy':
        settings.extend(['synth.place.path_size=auto', 'synth.place.legroute.plan.headroom=0.01'])
    if local:
        settings += ['synth.timing.local_sizing=true', 'synth.clock.tree.schedule=true', 'synth.clock.tree.window_split=false']
    if physical:
        settings += ['synth.place=true', 'synth.place.utilization=0.30', 'synth.route=true', 'synth.place.pcrs=true',
                     'synth.clock.tree=true', 'synth.place.virtual_buffers.after_gr=true',
                     'synth.place.virtual_buffers.repeaters=true', 'synth.place.virtual_buffers.gcell_plan=true',
                     'synth.dr.gcell_repair=true']
        if name != 'auto':
            settings.append('synth.clock.tree.after_gr=true')
    for setting in settings:
        cmd.extend(['--set', setting])
    subprocess.run(cmd, check=True)
    d = json.loads(result.read_text())
    steps = d['recipe']
    if not physical:
        assert sum(s.startswith('synth.fanout.realized') for s in steps) == 1, steps
        assert any(s.startswith('synth.fanout.deferred.data=0.') for s in steps), steps
        assert not any(s.startswith('synth.export.trials=') for s in steps), steps
        return
    assert any(s.startswith('synth.fanout.deferred.data=') and not s.startswith('synth.fanout.deferred.data=0.') for s in steps), steps
    assert any(step.startswith('synth.export.trials=') for step in steps) == export, steps
    assert all(not step.startswith('synth.fanout.realized') for step in steps), steps
    assert sum(s.startswith('global_router.realize_buffers.expanded=') for s in steps) == 1, steps
    place = work / 'synth/place'
    routed = work / 'synth/route/routed.def'
    if constrained:
        # The sole cone batch and drive pass see the stable guides. PCRS gets
        # their accepted frame, then data trees are priced before expansion.
        order = ['global_router.resynth', 'global_router.resize.proposed=', 'final_plan.clock_tree.buffers=',
                 'global_router.clock_route.cells=', 'global_router.replan_buffers.plans=',
                 'global_router.realize_buffers.expanded=', 'global_router.path_size.']
        observed = [step for step in steps if step.startswith(tuple(order))]
        assert len(observed) == len(order) and all(s.startswith(prefix) for s, prefix in zip(observed, order)), observed
        assert observed[4].endswith('.virtual'), observed
        spread = [s for s in steps if s.startswith('global_router.spread.')]
        if name == 'auto_copy':
            assert spread == ['global_router.spread.room.moved=0'], spread
            assert steps.index(observed[1]) < steps.index(spread[0]) < steps.index(observed[2])
            assert json.loads((place / 'gr_spread.json').read_text())['tight_tiles'] == 0
        else:
            assert not spread, spread
        cones = json.loads((place / 'resynth_gr.json').read_text())
        assert cones['target_population'] > 0 and cones['attempts'] <= 1, cones
        tree = json.loads((place / 'tree_size.json').read_text())
        assert 0 <= tree['kept_locally'] <= tree['trials'], tree
        assert 0 <= tree['bypassed'] <= tree['leaf_candidates'], tree
        if name == 'normal':
            assert tree['bypassed'] > 0 and tree['reason'].endswith('accepted'), tree
    if not local:
        return net.read_bytes(), (place / 'out.def').read_bytes(), routed.read_bytes()
    plan = d['qor']['bsyn']['path_schedule']
    assert plan['complete'] and plan['paths'] and any(p['limiting'] for p in plan['paths']), plan
    clock = json.loads((place / 'pcrs_clock.json').read_text())['useful_skew']
    assert {'arrival_requests', 'window_splits'} <= clock.keys(), clock.keys()  # the schedule also divides leaves, without window_split
    return net.read_bytes(), (place / 'out.def').read_bytes(), routed.read_bytes(), plan, clock['arrival_requests']


def read_back(name):
    verilog = root / f'{name}_readback.v'
    subprocess.run(['lhd/lhd', 'compile', f'lg:{root}/{name}_export', '--top', 'chip',
                    '--workdir', str(root / f'{name}_readback'), '--emit', f'verilog:{verilog}'], check=True)
    return verilog.read_bytes()


baseline = run('normal', False)
with_export = run('delivered', True)
assert baseline == with_export
run('standalone', True, physical=False)
assert read_back('standalone') == read_back('delivered')

# The default BSYN search must also realize only the exported copy. The
# continuing run must reach the same layout, with exactly one expansion at GR.
assert run('auto', False, local=False) == run('auto_copy', True, local=False, force=True)
run('auto_stop', True, physical=False, local=False)
assert read_back('auto_stop') == read_back('auto_copy')
assert run('untimed', False, local=False, constrained=False) == run(
    'untimed_copy', True, local=False, force=True, constrained=False)
run('untimed_stop', True, physical=False, local=False, constrained=False)
assert read_back('untimed_stop') == read_back('untimed_copy')

subprocess.run(['lhd/lhd', 'pass', 'liberty', 'gensim', str(data / 'cells.lib'),
                '--emit-dir', f'lg:{root}/models', '--workdir', str(root / 'gensim')], check=True)
proof = root / 'proof.json'
subprocess.run(['lhd/lhd', 'lec', '--impl', f'lg:{root}/delivered_export', '--ref', f'verilog:{source}',
                '--lib', f'lg:{root}/models', '--top', 'chip', '--set', 'formal.effort=proof',
                '--workdir', str(root / 'lec'), '--result-json', str(proof)], check=True)
assert json.loads(proof.read_text())['lec']['verdict'] == 'proven-full'

# Bound only the candidate search. The regular winner still gets the
# standard realization and final timing. Check the actual published graph.
candidate = root / 'candidate'
cmd = ['lhd/lhd', 'synth', str(source), '--top', 'chip', '--workdir', str(candidate), '--stats',
       '--result-json', str(root / 'candidate.json'), '--emit-dir', f'lg:{root}/fast_lg']
for setting in (f'synth.liberty={data}/cells.lib', f'synth.sdc={sdc}', 'synth.fanout.max=4',
                'synth.backsynth.virtual_buffers=true', 'synth.timing.fast_candidates=true',
                'synth.backsynth.rounds=0', 'synth.backsynth.cell_work=0', 'lhd.incremental=false'):
    cmd.extend(['--set', setting])
run_fast = subprocess.run(cmd, check=True, stdout=subprocess.PIPE, text=True)
assert 'bounded candidate:' in run_fast.stdout, run_fast.stdout
flow = json.loads((root / 'candidate.json').read_text())
assert sum(s.startswith('synth.fanout.realized') for s in flow['recipe']) == 1, flow['recipe']
assert flow['qor']['sta']['designs'][0]['cells'] > 0
proof = root / 'candidate_proof.json'
subprocess.run(['lhd/lhd', 'lec', '--impl', f'lg:{root}/fast_lg', '--ref', f'verilog:{source}',
                '--lib', f'lg:{root}/models', '--top', 'chip', '--set', 'formal.effort=proof',
                '--workdir', str(root / 'candidate_lec'), '--result-json', str(proof)], check=True)
assert json.loads(proof.read_text())['lec']['verdict'] == 'proven-full'

# One timing call plus three rebinds that can each reprice virtual wires.
# Do not announce another round unless there is room to start it.
# The normal search protects one cover on a short budget, and reserves
# a full cell round once both can fit. Local sizing reserves the round first.
for policy, limit in (('timing.local_sizing', 6), ('timing.local_sizing', 9),
                      ('backsynth.virtual_buffers', 6), ('backsynth.virtual_buffers', 9),
                      ('backsynth.virtual_buffers', 15)):
    work = root / f'budget-{policy}-{limit}'
    result = root / f'{work.name}.json'
    cmd = ['lhd/lhd', 'synth', str(source), '--top', 'chip', '--workdir', str(work),
           '--result-json', str(result)]
    for setting in (f'synth.liberty={data}/cells.lib', f'synth.sdc={sdc}', 'synth.fanout.max=4',
                    f'synth.lef={data}/tech.lef,{data}/cells.lef', 'synth.rcx_rules=', 'lhd.incremental=false',
                    f'synth.{policy}=true', 'synth.place.virtual_data_buffers.realize=false',
                    f'synth.backsynth.calls={limit}'):
        cmd.extend(['--set', setting])
    subprocess.run(cmd, check=True)
    search = json.loads(result.read_text())['qor']['bsyn']
    rounds = search.get('cell_choices', [])
    assert bool(rounds) == (limit - search['calls'] >= 7), search
    if limit == 15 or (limit == 9 and policy == 'timing.local_sizing'):
        assert rounds, search
    assert all(r['rounds'] and r['call_limit'] >= 7 for r in rounds), rounds
    assert search['calls'] + sum(r['calls'] for r in rounds) <= limit, search

# The Verilog of a stop at the mapping has a macro for the memory, under its name in the source, as that of a synthesis.
ram = root / 'ram.v'
ram.write_text('''
module ram(input clk, input we, input [5:0] wa, input [5:0] ra, input [63:0] d, output reg [63:0] q);
  reg [63:0] words [0:63];
  reg [5:0] at;
  always @(posedge clk) begin
    at <= ra;
    if (we) words[wa] <= d;
    q <= words[at];
  end
endmodule
''')


def memories(name, settings=(), *stop):
    net = root / f'{name}.v'
    cmd = ['lhd/lhd', 'synth', str(ram), '--top', 'ram', '--workdir', str(root / name), '--emit', f'verilog:{net}', *stop]
    for setting in (f'synth.liberty={data}/cells.lib', f'synth.sdc={sdc}', 'synth.memory=sram', *settings):
        cmd.extend(['--set', setting])
    subprocess.run(cmd, check=True)
    text = net.read_text()
    assert 'include' not in text, name
    return re.findall(r'^module (\w+)', text, re.MULTILINE), re.findall(r'^\s*(cgen_memory_\w+)\s+(\w+)\(', text, re.MULTILINE)


stopped = memories('ram_stop', (f'synth.lef={data}/tech.lef,{data}/cells.lef', 'synth.rcx_rules=', 'synth.place=true', 'synth.route=true'),
                   '--until', 'pass.abc')
assert stopped == memories('ram_only') and [name for _, name in stopped[1]] == ['words'], stopped

# The sweeps before the joint sizing of an exported netlist: a run that exports none says that they have no effect.
for export in ([], ['--emit-dir', f'synth-lg:{root}/swept']):
    notes = root / f'sweeps_{len(export)}.jsonl'
    notes.touch()
    sweeps = ['lhd/lhd', 'synth', str(source), '--top', 'chip', '--workdir', str(root / 'sweeps'), '--until', 'pass.bsyn',
              '--emit', f'diagnostics:{notes}', *export]
    for setting in (f'synth.liberty={data}/cells.lib', f'synth.sdc={sdc}', f'synth.lef={data}/tech.lef,{data}/cells.lef', 'synth.rcx_rules=',
                    'synth.fanout.max=4', 'synth.place=true', 'synth.timing.frozen_handoff_sweeps=1'):
        sweeps.extend(['--set', setting])
    subprocess.run(sweeps, check=True)
    skipped = [n for n in map(json.loads, notes.read_text().splitlines()) if n['code'] == 'sizing-step-skipped']
    assert len(skipped) == (not export), (export, skipped)

# Skipping the area sweep must leave the final critical-path search active.
without_sweep = subprocess.run([*cmd, '--set', 'synth.backsynth.cell_batches=0', '-d', 'backward-batch'],
                               check=True, capture_output=True, text=True)
rounds = json.loads(result.read_text())['qor']['bsyn']['cell_choices']
assert any(r['rounds'] for r in rounds), rounds
assert 'sweep 1:' not in without_sweep.stderr and 'sweep 2:' not in without_sweep.stderr, without_sweep.stderr
# A bad value is refused with the other options, before the design is read.
bad = subprocess.run([*cmd, '--set', 'synth.backsynth.cell_batches=65'], capture_output=True, text=True)
refused = json.loads(result.read_text())
assert bad.returncode == 2 and 'cell_batches' in refused['error']['message'], refused
assert not any(p['name'].startswith(('inou.', 'pass.')) for p in refused.get('phases', [])), refused['phases']

# The output of this tree has to hold its value longer than its fastest path takes, so every batch of stronger cells is
# taken back. Each line that says so names the reason and the setup slack that the batch had.
(root / 'parity.v').write_text('module parity(input [15:0] a, output y);\n  assign y = ^a;\nendmodule\n')
(root / 'parity.sdc').write_text('create_clock -name clk -period 0.020\n'
                                 'set_input_delay -clock clk 0 [get_ports a*]\n'
                                 'set_output_delay -clock clk -max 0 [all_outputs]\n'
                                 'set_output_delay -clock clk -min -1 [all_outputs]\n'
                                 'set_load 0.02 [all_outputs]\n')
result = root / 'refused.json'
cmd = ['lhd/lhd', 'synth', str(root / 'parity.v'), '--top', 'parity', '--workdir', str(root / 'refused'), '--stats',
       '--result-json', str(result)]
for setting in ('synth.liberty=tech/lhdfake2n/sized/cells.lib', f'synth.sdc={root}/parity.sdc', 'synth.fanout.max=8',
                'synth.backsynth.rounds=0', 'synth.backsynth.cell_work=0', 'lhd.incremental=false'):
    cmd.extend(['--set', setting])
log = subprocess.run(cmd, check=True, stdout=subprocess.PIPE, text=True).stdout
number = r'-?\d+\.\d+'
for record in ('sizing candidate', 'design sizing', 'realized sizing'):
    lines = [line for line in log.splitlines() if record in line and 'reverted' in line]
    assert lines, (record, log)
    assert all(re.search(rf', reverted: hold at WNS {number} ps TNS {number} ps', line) for line in lines), lines
step, = [s for s in json.loads(result.read_text())['recipe'] if s.startswith('synth.tmap.size.up=')]
assert re.fullmatch(rf'synth\.tmap\.size\.up=0\.down=0\.swap=0\.reverted=hold\.refused_wns={number}\.refused_tns={number}', step), step
