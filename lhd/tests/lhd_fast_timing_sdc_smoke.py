#!/usr/bin/env python3
"""SDC constraints through `lhd synth` with placement, on both timers.

A small design with two clock domains, a reset synchronizer in a sub-module, a JTAG-style input synchronizer and a
forwarded clock, constrained the way the NVDLA, LiteX and Nyuzi files are: variables and `expr`, a waveform built with
`list`, the clock ports taken off `[all_inputs]` with `lsearch`, false paths between the clocks, through the nets of the
reset synchronizer (found in a `foreach` that raises an `error` when a net is missing) and from each JTAG port to its
synchronizer pin (found with `get_pins -hierarchical -regexp` on the Yosys name of the register), a generated clock on an
output port, maximum delays to output ports, a driving cell, a load and a fanout limit.

`synth.timing.engine=compare` runs the fast engine and OpenTimer side by side: the file must not stop either, the fast
engine must honor all of it, and OpenTimer must say what it does not model. `=fast` must complete the flow."""
import json
import os
from pathlib import Path
import re
import subprocess

root = Path(os.environ['TEST_TMPDIR']) / 'fast_sdc'
root.mkdir()
source = root / 'mini.v'
source.write_text('''
module sync2 (input clk, input rstn_in, output q);
  reg d0, q_r;
  always @(posedge clk) begin
    d0  <= rstn_in;
    q_r <= d0;
  end
  assign q = q_r;
endmodule

module tap (input clk, input [1:0] jtag, output [1:0] synced);
  reg [1:0] sync0, sync1;
  always @(posedge clk) begin
    sync0 <= jtag;
    sync1 <= sync0;
  end
  assign synced = sync1;
endmodule

module mini (
  input        core_clk, input falcon_clk, input dla_reset_rstn, input test_mode,
  input  [1:0] jtag, input [7:0] a, input [7:0] b,
  output [7:0] sum, output [7:0] xdom, output fwd_clk
);
  wire rstn;
  sync2 u_reset (.clk(core_clk), .rstn_in(dla_reset_rstn), .q(rstn));
  wire [1:0] js;
  tap u_tap (.clk(core_clk), .jtag(jtag), .synced(js));
  reg [7:0] ra, rb, rsum;
  always @(posedge core_clk) begin
    if (!rstn) begin
      ra <= 0; rb <= 0; rsum <= 0;
    end else begin
      ra   <= a ^ {6'b0, js};
      rb   <= test_mode ? a : b;
      rsum <= (ra ^ rb) + rsum;
    end
  end
  assign sum = rsum;
  reg [7:0] f0, f1, back;
  always @(posedge falcon_clk) begin
    f0 <= rsum;
    f1 <= f0 + 8'd3;
  end
  always @(posedge core_clk) back <= f1 ^ ra;
  assign xdom    = back;
  assign fwd_clk = core_clk;
endmodule
''')
sdc = root / 'mini.sdc'
sdc.write_text(r'''current_design mini

set clk_name core_clk
set clk_falcon_name falcon_clk
set clk_period 6.0
set clk_falcon_period 7.5
set clk_io_pct 0.2

set clk_port [get_ports $clk_name]
set clk_falcon_port [get_ports $clk_falcon_name]

create_clock -name $clk_name -period $clk_period -waveform [list 0 [expr $clk_period / 2]] $clk_port
set_clock_transition -rise -min 0.1 [get_clocks $clk_name]
set_clock_transition -fall -max 0.1 [get_clocks $clk_name]
create_clock -name $clk_falcon_name -period $clk_falcon_period -waveform [list 0 [expr $clk_falcon_period / 2]] $clk_falcon_port

set non_clock_inputs [lsearch -inline -all -not -exact [all_inputs] $clk_port]
set non_clock_inputs [lsearch -inline -all -not -exact $non_clock_inputs $clk_falcon_port]

set_input_delay  [expr $clk_period * $clk_io_pct] -clock $clk_name $non_clock_inputs
set_output_delay [expr $clk_period * $clk_io_pct] -clock $clk_name [all_outputs]
set_input_delay -min 0.4 -clock $clk_name [get_ports {a*}]
set_input_delay -max 0.9 -clock $clk_name [get_ports {a*}]

set_ideal_network [get_ports test_mode]
set_false_path -from [get_ports dla_reset_rstn]
set_false_path -from [get_ports test_mode]
set_false_path -from [get_ports pwrbus_ram_pd*]
set_false_path -from [get_clocks core_clk] -to [get_clocks falcon_clk]
set_false_path -from [get_clocks falcon_clk] -to [get_clocks core_clk]

foreach reset_sync_net {
    u_reset.q_r
    u_reset.d0
} {
  set net [get_nets $reset_sync_net]
  if {[llength $net] == 0} {
    error "constraint.sdc: reset synchronizer net $reset_sync_net not found -- update this false-path"
  }
  set_false_path -through $net
}

foreach {jtag_port jtag_bit} {
    jtag[1] 1 jtag[0] 0
} {
    set jtag_pin [get_pins -hierarchical -regexp [format \
        {^u_tap\.sync0\[%d\]\$_DFF_PP0_/D$} \
        $jtag_bit]]
    if {[llength $jtag_pin] != 1} {
        error "Expected one first-stage synchronizer pin for $jtag_port"
    }
    set_false_path -from [get_ports $jtag_port] -to $jtag_pin
}
unset jtag_port jtag_bit jtag_pin

create_generated_clock -name fwd -source [get_ports core_clk] -divide_by 1 [get_ports fwd_clk]

set_max_delay 4.0 -from [get_ports {b*}] -to [get_ports {sum*}]
set_max_delay 5.0 -to [get_ports {xdom*}]

set_driving_cell -lib_cell FD -pin Q $non_clock_inputs
set_load [expr 4.0 * 0.002] [all_outputs]
set_max_fanout 16 [current_design]
set_wire_load_mode enclosed
''')
lib = Path('tech/lhdfake2n/base')


def run(engine):
    work = root / engine
    diagnostics = root / f'{engine}.jsonl'
    proc = subprocess.run(['lhd/lhd', 'synth', str(source), '--top', 'mini', '--workdir', str(work),
                           '--set', f'synth.liberty={lib}/cells.lib', '--set', 'synth.rcx_rules=', '--set', f'synth.lef={lib}/tech.lef,{lib}/cells.lef',
                           '--set', f'synth.sdc={sdc}', '--set', 'synth.place=true', '--set', f'synth.timing.engine={engine}',
                           '--set', 'synth.place.timing_profile=true', '--emit', f'diagnostics:{diagnostics}', '-q'],
                          capture_output=True, text=True)
    assert proc.returncode == 0, (engine, proc.stdout[-3000:], proc.stderr[-3000:])
    logs = ''.join(p.read_text(errors='replace') for p in sorted((work / 'logs').glob('*')) if p.is_file())
    found = [json.loads(line) for line in diagnostics.read_text().splitlines() if line.strip()] if diagnostics.exists() else []
    return logs, found


logs, diagnostics = run('compare')

# The fast engine: every flip-flop is clocked, and the only thing it lists from the file is the port this design lacks.
engine_lines = re.findall(r'fast engine: wns (\S+) tns (\S+) endpoints (\d+) unclocked_endpoints (\d+) unclocked_flops (\d+)', logs)
assert engine_lines, logs[-2000:]
assert all(line[3] == '0' and line[4] == '0' for line in engine_lines), engine_lines
unsupported = set(re.findall(r'fast unsupported: (.*)', logs))
from_sdc = {u for u in unsupported if 'Liberty arcs' not in u}
assert from_sdc == {"port pattern 'pwrbus_ram_pd*' names no port of the design"}, unsupported

# Both timers ranked the same pins, except the ones behind the false paths, which only OpenTimer still times: the
# flip-flops of the other clock domain and the paths through the reset synchronizer.
ranks = re.findall(r'compare rank: pins (\d+) only_reference (\d+) only_fast (\d+) clock_mismatch (\d+)', logs)
assert ranks, logs[-2000:]
for pins, only_reference, only_fast, clock_mismatch in ranks:
    assert int(pins) > 100 and int(only_fast) == 0 and int(clock_mismatch) == 0, ranks
    assert 0 < int(only_reference) < int(pins), ranks
only_reference = set(re.findall(r'compare only_reference: (\S+)', logs))
assert any(name.startswith('f0[') for name in only_reference), only_reference

# OpenTimer read the same file to the end: no error, and a warning for what it does not model.
errors = [d for d in diagnostics if d.get('severity') == 'error']
assert not errors, errors
ignored = {re.search(r"SDC command '([^']*)'", d['message']).group(1)
           for d in diagnostics if d.get('code') == 'sdc-ignored'}
assert {'set_false_path', 'create_generated_clock', 'set_max_fanout', 'set_max_delay'} <= ignored, ignored
# The loops ran in OpenTimer's reading too: nothing was skipped as a control structure.
assert 'foreach' not in ignored and 'if' not in ignored, ignored

# The whole timing path of placement on the fast engine.
run('fast')

unplaced = root / 'unplaced'
single_clock = root / 'single_clock.sdc'
single_clock.write_text('create_clock -name core -period 10 [get_ports clk]\n')
proc = subprocess.run(['lhd/lhd', 'synth', str(source), '--top', 'sync2', '--workdir', str(unplaced),
                       '--set', f'synth.liberty={lib}/cells.lib', '--set', f'synth.sdc={single_clock}',
                       '--set', 'synth.timing=true', '--set', 'synth.timing.engine=fast', '--set', 'synth.place=false', '-q'],
                      capture_output=True, text=True)
assert proc.returncode == 0, (proc.stdout[-3000:], proc.stderr[-3000:])
report = json.loads((unplaced / 'synth' / 'timing.json').read_text())
design = report['designs'][0]
setup = design['setup_summary']
assert report['time_unit'] == 'ns' and setup['clock_periods_ps'] == {'core': 10000}, report
assert setup['frequency_status'] == 'available', setup
assert abs(1000 / setup['frequency_mhz'] - (10 - design['wns'])) < 1e-6, setup
assert abs(setup['clock_frequencies']['core']['frequency_mhz'] - setup['frequency_mhz']) < 0.01, setup
assert 'shortest_periods_ps' not in setup, setup
assert json.loads(proc.stdout)['qor']['timing_target']['met']
# A tight budget produces a measured violation. Restore hints on replay even
# if a user has removed them, then reuse the workdir with a clean budget.
def synth_unplaced():
    subprocess.run(proc.args, check=True, capture_output=True, text=True)
    return json.loads((unplaced / 'hints.json').read_text())['issues']


hints = unplaced / 'hints.json'
single_clock.write_text('create_clock -name core -period 0.001 [get_ports clk]\n')
issues = synth_unplaced()
violation = issues[0]
assert violation['code'] == 'setup-violation' and violation['slack_ps'] < 0, issues
assert violation['endpoint'] and violation['startpoint'], issues
setup = json.loads((unplaced / 'synth' / 'timing.json').read_text())['designs'][0]['setup_summary']
path = setup['worst_setup']['path']
# Between flip-flops the shortest clock is the requested one plus what is missing.
assert abs(setup['shortest_periods_ps']['core'] - (1 - violation['slack_ps'])) < 0.01, setup
assert violation['shortest_periods_ps'] == setup['shortest_periods_ps'], violation
peak = max((p for p in path if 'fanout' in p), key=lambda p: p['fanout'])
assert violation['peak_fanout_pin'] == peak['pin'] and violation['peak_fanout'] == peak['fanout'] > 0
hints.unlink()
subprocess.run([Path('lhd/lhd').resolve(), 'synth', '--stats'], cwd=unplaced / 'synth', check=True, capture_output=True)
assert json.loads(hints.read_text())['issues'] == issues
single_clock.write_text('create_clock -name core -period 10 [get_ports clk]\n')
assert not synth_unplaced()

# A second register pair has no clock definition. The timed pair still
# explains the measured slack, but cannot establish a design-wide result.
source.write_text("""module sync2(input clk, other, d, output reg a, b, c, e);
  always @(posedge clk) begin
    a <= d;
    b <= a;
  end
  always @(posedge other) begin
    c <= d;
    e <= c;
  end
endmodule
""")
for hit in (0, 1):
    run_result = subprocess.run(proc.args, check=True, capture_output=True, text=True)
    qor = json.loads(run_result.stdout)['qor']
    assert qor['sta']['incremental']['hits'] == hit, qor
    partial = qor['sta']['designs'][0]
    assert not partial['native_state_nodes'] and not partial['timing_cells_complete'], partial
    setup = partial['setup_summary']
    assert setup['worst_setup']['path'] and setup['frequency_mhz'] is None, setup
    assert setup['frequency_status'] == 'unbound_capture_clock', setup
    assert setup['clock_frequencies']['core']['frequency_mhz'] is None, setup
    assert 'timing_target' not in qor, qor
    issue = json.loads(hints.read_text())['issues'][0]
    assert issue['code'] == 'incomplete-timing' and any('no ideal clock' in s for s in issue['unsupported']), issue
    assert issue['unclocked_flops'] == 2 and 'clock bindings' in issue['suggestion'], issue

# The same two register pairs, now independently constrained. Only aux misses setup.
# A third clock with no paths must not report the requested frequency as achievable.
clocks = """create_clock -name core -period 2 [get_ports clk]
create_clock -name aux -period 0.05 [get_ports other]
create_clock -name spare -period 4
set_clock_groups -asynchronous -group core -group aux
set_clock_uncertainty 0.1 [get_clocks aux]
set_output_delay 0 -clock core [get_ports {a b}]
set_output_delay 0 -clock aux [get_ports {c e}]
"""
single_clock.write_text(clocks)
result = subprocess.run(proc.args, check=True, capture_output=True, text=True)
design = json.loads(result.stdout)['qor']['sta']['designs'][0]
setup = design['setup_summary']
assert setup['frequency_mhz'] is None and setup['frequency_status'] == 'multiple_clocks', setup
rows = setup['clock_frequencies']
assert set(rows) == {'core', 'aux', 'spare'}, rows
assert rows['spare']['frequency_mhz'] is None and rows['spare']['frequency_status'] == 'no_constrained_endpoints', rows
assert rows['core']['wns_ps'] > 0 > rows['aux']['wns_ps'], rows
assert abs(1000 * design['wns'] - rows['aux']['wns_ps']) < 1e-5, design
assert abs(1000 * design['tns'] - rows['aux']['tns_ps']) < 1e-5, design
for name, period in [('core', 2000), ('aux', 50)]:
    row = rows[name]
    assert row['period_ps'] == period and row['frequency_status'] == 'available', row
    groups = row['path_groups']
    assert set(groups) == {'reg_to_reg', 'port'}, groups
    assert all(g['frequency_mhz'] > 0 for g in groups.values()), groups
    assert min(g['frequency_mhz'] for g in groups.values()) == row['frequency_mhz'], row
    assert abs(row['min_period_ps'] - (period - row['wns_ps'])) < 0.001, row
    assert abs(1e6 / row['frequency_mhz'] - row['min_period_ps']) < 1e-6, row

# --stats must work on a cache hit and on a bare replay of a run without --stats.
stats = ['--stats', '--diag-fmt', 'pretty']
replay = subprocess.run([Path('lhd/lhd').resolve(), 'synth', *stats], cwd=unplaced / 'synth', check=True, capture_output=True, text=True)
warm = subprocess.run([*proc.args, *stats], check=True, capture_output=True, text=True)
assert json.loads((unplaced / 'synth/timing.json').read_text())['incremental']['hits'] == 1
for output in (warm.stdout, replay.stdout):
    assert output.count("synth[stats]: clock='") == 3, output
    assert output.count('synth[stats]: group=port ') == output.count('synth[stats]: group=reg_to_reg ') == 3, output
    for name in ('core', 'aux'):
        assert f"clock='{name}' setup fmax={rows[name]['frequency_mhz']:.2f} MHz" in output, output
    assert "clock='spare' setup fmax=n/a (no_constrained_endpoints)" in output, output

inferred = subprocess.run(['lhd/lhd', 'synth', str(source), '--top', 'sync2', '--set', f'synth.liberty={lib}/cells.lib', *stats, '-q'],
                          check=True, capture_output=True, text=True)
assert set(re.findall(r"clock='(\w+)' setup fmax=[\d.]+ MHz .* default=", inferred.stdout)) == {'clk', 'other'}, inferred.stdout

single_clock.write_text(clocks + 'set_max_delay 0.01 -to [get_clocks aux]\n')
fixed = subprocess.run(proc.args, check=True, capture_output=True, text=True)
rows = json.loads(fixed.stdout)['qor']['sta']['designs'][0]['setup_summary']['clock_frequencies']
assert rows['core']['frequency_mhz'] > 0 and rows['aux']['frequency_mhz'] is None, rows
assert rows['aux']['frequency_status'] == 'no_period_dependent_checks', rows
single_clock.write_text('create_clock -name core -period 10 [get_ports clk]\n')

# Placed, both clocks pass. The falling-edge output check limits core to a half cycle.
sdc.write_text("""create_clock -name core -period 2 [get_ports clk]
create_clock -name aux -period 3 [get_ports other]
set_clock_groups -asynchronous -group core -group aux
set_output_delay 0.2 -clock core -clock_fall [get_ports {a b}]
set_output_delay 0 -clock aux [get_ports {c e}]
""")
placed = subprocess.run(['lhd/lhd', 'synth', str(source), '--top', 'sync2', '--workdir', str(root / 'placed'),
                         '--set', f'synth.liberty={lib}/cells.lib', '--set', 'synth.rcx_rules=', '--set', f'synth.lef={lib}/tech.lef,{lib}/cells.lef',
                         '--set', f'synth.sdc={sdc}', '--set', 'synth.place=true', '--diag-fmt', 'pretty', '-q'],
                        check=True, capture_output=True, text=True)
assert "synth[stats]: clock=" not in placed.stdout
design = json.loads((root / 'placed/synth/timing.json').read_text())['designs'][0]
rows = design['setup_summary']['clock_frequencies']
assert set(rows) == {'core', 'aux'} and design['wns'] > 0, rows
assert abs(1e6 / rows['core']['frequency_mhz'] - (2000 - 2 * 1000 * design['wns'])) < 0.001, rows
assert abs(1e6 / rows['aux']['frequency_mhz'] - (3000 - rows['aux']['wns_ps'])) < 0.001, rows

# The native initialized state cuts a path. Another, fully mapped pair
# still has a timed endpoint, which must not yield a design frequency.
source.write_text("""module sync2(input clk, d, output reg a, b);
  reg startup = 1'b0;
  always @(posedge clk) begin
    startup <= d;
    a <= d ^ startup;
    b <= a;
  end
endmodule
""")
report = subprocess.run([*proc.args, *stats], check=True, capture_output=True, text=True)
issues = json.loads(hints.read_text())['issues']
partial = json.loads((unplaced / 'synth' / 'timing.json').read_text())['designs'][0]
assert partial['native_state_nodes'] and not partial['timing_cells_complete'], partial
assert partial['setup_summary']['frequency_status'] == 'incomplete_mapping', partial
assert partial['setup_summary']['frequency_mhz'] is None, partial
row = partial['setup_summary']['clock_frequencies']['core']
assert row['frequency_mhz'] is None, partial
for label, data in [('', row), ('group=reg_to_reg ', row['path_groups']['reg_to_reg'])]:
    value = data['timed_subset_period_ps']
    assert f"{label}clock='core' setup fmax=n/a (incomplete_mapping) timed_subset_period={value:.3f} ps" in report.stdout, report.stdout
assert issues[0]['code'] == 'incomplete-timing' and issues[0]['native_state_nodes'], issues
assert any('including ' in detail for detail in issues[0]['unsupported']), issues
print('PASS')
