#!/usr/bin/env python3
"""Exercise the stable GR handoff, reset pin protection, and workdir feedback."""
import csv
import json
import os
from pathlib import Path
import re
import subprocess
import sys

sys.path.insert(0, 'lhd/tests')
from sky130_fixture import seq_library

root = Path(os.environ['TEST_TMPDIR']) / 'late'
root.mkdir()
seq_library(root, 'cells', ['sky130_fd_sc_hd__dfrtp_1'])
header = root / 'mask.vh'
header.write_text("`define MASK 1'b0\n")
rtl = root / 'dut.v'
rtl.write_text(f'`include "{header}"\n' + '''
module dut(input clk, rst_n, input [3:0] a, output reg [15:0] q, output [5:0] monitor);
  reg enable;
  assign monitor = {6{enable}};
  always @(posedge clk) enable <= ^a;
  for (genvar i = 0; i < 16; i = i + 1) begin
    always @(posedge clk or negedge rst_n)
      if (!rst_n) q[i] <= 0;
      else q[i] <= enable ^ (q[(i + 1) % 16] & a[i % 4]) ^ `MASK;
  end
endmodule
''')
sdc = root / 'dut.sdc'
sdc.write_text('create_clock -name clk -period 10 [get_ports clk]\n'
               'set_input_delay -clock clk 0 [all_inputs]\n'
               'set_output_delay -clock clk 0 [all_outputs]\n')
work = root / 'work'
result = root / 'result.json'
command = ['lhd/lhd', 'synth', str(rtl), '--top', 'dut', '--workdir', str(work), '--result-json', str(result)]
for option in ('synth.mapper=bsyn', 'synth.backsynth.virtual_buffers=true', 'synth.timing.targets=true',
               'synth.place=true', 'synth.place.utilization=0.30', 'synth.route=true', 'synth.fanout.max=4', 'synth.place.snapshots=true',
               'synth.place.pcrs=true', 'synth.clock.tree=true',
               'synth.place.virtual_buffers.after_gr=true', 'synth.place.virtual_buffers.repeaters=true',
               'synth.place.virtual_buffers.gcell_plan=true', 'synth.clock.tree.after_gr=true',
               'synth.place.pcrs.reset_after_gr=true', 'synth.dr.gcell_repair=true',
               'synth.place.virtual_buffers.learn=on', f'synth.sdc={sdc}', f'synth.liberty={root}/cells.lib',
               'synth.rcx_rules=',
               f'synth.lef=inou/lefdef/tests/data/sky130hd.tlef,{root}/cells.lef'):
    command.extend(['--set', option])
saw_buffered_output = False
cold_pin_layers = {}
for iteration in range(3):
    if iteration == 2:
        header.write_text("`define MASK 1'b1\n")
    # Only the producer needs to request learning. The consumer defaults to auto.
    trial = command.copy()
    if iteration == 1:
        index = trial.index('synth.place.virtual_buffers.learn=on')
        del trial[index - 1:index + 1]
    subprocess.run(trial, check=True)
    value = json.loads(result.read_text())
    recipe = value['recipe']
    assert ('pass.place.realization_history.loaded' in recipe) == (iteration == 1), recipe
    assert 'physical_cache.lookup' not in recipe, recipe
    reset = next(step for step in recipe if step.startswith('global_router.realize_reset.nets='))
    assert int(reset.rsplit('=', 1)[1]) > 0, reset
    clock = next(step for step in recipe if step.startswith('final_plan.clock_tree.buffers='))
    gr_size = next(step for step in recipe if step.startswith('global_router.resize.'))
    final_size = next(step for step in recipe if step.startswith('detail_router.final_size.'))
    assert recipe.index(gr_size) < recipe.index(reset) < recipe.index(clock) < recipe.index(final_size), recipe
    cleanup = (work/'synth/place/buffer_cleanup.jsonl').read_text().splitlines()
    assert cleanup and 'virtual_trees' in json.loads(cleanup[-1]), cleanup
    gr = json.loads((work/'synth/place/gr_resize.json').read_text())
    assert gr['batches'] in (0, 1, 2), gr
    assert 0 <= gr['accepted'] <= gr['proposed'] <= (0, 32, 36)[gr['batches']], gr
    if gr['batches'] == 2:
        assert gr['proposed'] > 5 and gr['accepted'] <= 4, gr
    assert gr['larger_footprints'] + gr['smaller_footprints'] <= gr['accepted'], gr
    if not gr['accepted']:
        assert gr['accepted_footprint_delta_um2'] == 0, gr
    hold = work/'synth/route/post_hold.json'
    final = work/'synth/route/post_size.json'
    assert final.stat().st_mtime_ns >= hold.stat().st_mtime_ns
    for trial in json.loads(final.read_text())['rounds']:
        assert trial['cells'] == trial['electrical'] + trial['setup'] + trial['area_recovery'] <= 8, trial
        if 'nets_touched' in trial:
            assert 0 <= trial['nets_rerouted'] <= trial['nets_touched'], trial
        if trial['kept']:
            assert trial['local_reroute'] and trial['new_findings'] == 0, trial
    clock_def = (work/'synth/route/clock.def').read_text()
    reset_clocks = set(re.findall(r'\( (\S*__pcrs_rstf\S*) (?:CLK|CK|C) \)', clock_def, re.I))
    assert reset_clocks, "the routed clock stage must include the new reset pipeline loads"
    # The SDC times this reset input. Hold repair must see the physical
    # stages even though they are excluded from the functional report.
    assert value['qor']['place']['route']['reset_hold_checks'] >= len(reset_clocks), reset_clocks
    timing = json.loads((work/'synth/timing.json').read_text())['designs'][0]
    endpoints = [point['pin'] for point in timing['endpoint_slacks']]
    assert endpoints and not any('__pcrs_rstf' in pin for pin in endpoints), endpoints
    reset_qor = value['qor']['place']['pcrs']
    assert reset_qor['sinks'] >= 16 and reset_qor['domains'], reset_qor
    assert reset_qor['max_depth'] == max(domain['depth'] for domain in reset_qor['domains']), reset_qor
    assert json.loads((work/'synth/place/qor.json').read_text())['pcrs'] == reset_qor
    assert value['qor']['place']['route']['complete'], value['qor']['place']['route']
    for artifact in ('synth/place/out.def', 'synth/route/routed.def'):
        design = (work / artifact).read_text()
        declared = dict(re.findall(r'^- (\S+) \+ NET (\S+)', design, re.M))
        if artifact.endswith('/out.def'):
            pins = re.findall(r'^- (\S+) \+ NET [^\n]+?\+ LAYER (\S+) [^\n]+?\+ (?:PLACED|FIXED) \( ([-\d]+) ([-\d]+) \)', design, re.M)
            layers = {(port, x, y): layer for port, layer, x, y in pins}
            if iteration == 0:
                cold_pin_layers = layers
            elif iteration == 1:
                reused = cold_pin_layers.keys() & layers.keys()
                assert reused and all(cold_pin_layers[pin] == layers[pin] for pin in reused), (cold_pin_layers, layers)
        section = design.split('\nNETS ', 1)[1].split('\nEND NETS', 1)[0]
        owners = {port: net for net, pins in re.findall(r'^- (\S+) ([^;]*);', section, re.M)
                  for port in re.findall(r'\( PIN (\S+) \)', pins)}
        assert owners and all(declared[port] == net for port, net in owners.items()), artifact
        saw_buffered_output |= any(port.startswith('monitor') and net.startswith('__gr_buffer_') for port, net in owners.items())
    # A guide stays reusable when its electrical connections survive the gate-to-DEF handoff.
    if iteration == 0:
        final = work / 'synth/place/final'
        selected = json.loads((final / 'legroute_plan_selection.json').read_text())['selected_round']
        def signal_names(design):
            section = design.split('\nNETS ', 1)[1].split('\nEND NETS', 1)[0]
            return {frozenset(re.findall(r'\( (\S+) (\S+) \)', pins)): name
                    for name, pins in re.findall(r'^- (\S+) ([^;]+?)(?= \+| ;)', section, re.M)}
        gate_nets = signal_names((final / f'legroute_plan{selected}/input.def').read_text())
        final_nets = signal_names((final / 'out.def').read_text())
        common = gate_nets.keys() & final_nets.keys()
        assert any(all(cell != 'PIN' for cell, pin in net) for net in common)
        assert all(gate_nets[net] == final_nets[net] for net in common)
    for phase in ('realized', 'routed'):
        with (work / f'synth/place/tree_shapes_{phase}.tsv').open() as f:
            shapes = list(csv.DictReader(f, delimiter='\t'))
        assert shapes and all(int(r['missing_pins']) == 0 for r in shapes), shapes
    assert (work / 'realization.tsv').read_text().splitlines()[-1] == 'end'
assert saw_buffered_output, 'fixture did not move an output pin onto a buffer branch'

# Exercise the default mixed route in a fresh workdir with no realization overrides.
early_clock_command = command[:command.index('--set')]
early_clock_command[early_clock_command.index('--workdir') + 1] = str(root / 'mixed')
for key in command[command.index('--set') + 1::2]:
    if key.startswith(('synth.place.virtual_buffers.', 'synth.clock.tree.after_gr=', 'synth.place.pcrs.reset_after_gr=', 'synth.dr.gcell_repair=')):
        continue
    early_clock_command.extend(['--set', key])
subprocess.run(early_clock_command, check=True)
early = json.loads(result.read_text())
assert any(step.startswith('global_router.realize_buffers.expanded=') for step in early['recipe']), early['recipe']
assert not any(step.startswith('global_router.realize_reset') for step in early['recipe']), early['recipe']
assert early['qor']['place']['route']['unrouted'] == 0, early['qor']['place']['route']
clock = next(i for i, step in enumerate(early['recipe']) if step.startswith('final_plan.clock_tree.buffers='))
data = next(i for i, step in enumerate(early['recipe']) if step.startswith('global_router.realize_buffers.expanded='))
assert clock < data and early['qor']['place']['route']['complete'], early['recipe']

# A clock the design misses: the realized buffers are planned again. A plan is kept when its timing is better, or about the same with less area.
tight = root / 'tight.sdc'
tight.write_text(sdc.read_text().replace('-period 10', '-period 0.2'))
for rounds in (0, 2):  # one workdir: changing the option must not reuse the plan of the previous run
    replan = [f'synth.sdc={tight}' if arg.startswith('synth.sdc=') else arg for arg in early_clock_command]
    replan[replan.index('--workdir') + 1] = str(root / 'tight')
    subprocess.run(replan + ['--set', f'synth.place.virtual_buffers.replan={rounds}', '--until', 'global_router'], check=True)
    value = json.loads(result.read_text())
    steps = [step for step in value['recipe'] if step.startswith('global_router.replan_buffers.')]
    assert len(steps) == (1 if rounds else 0), value['recipe']
    if rounds:
        assert 1 <= int(re.search(r'plans=(\d+)', steps[0])[1]) <= 2 * rounds, steps
