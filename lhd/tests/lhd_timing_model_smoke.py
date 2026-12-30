#!/usr/bin/env python3
"""The options that bring the timer of `lhd synth` closer to a sign-off timer reach its report, the placement and the mapper, and
nothing is reused between their values. A gate whose Liberty has an arc for every state of its other input and a slower one without a
condition: with synth.timing.default_arcs=true every step times the slower one as well. With synth.timing.driver_load=effective a gate
does not see all of the load behind a placed wire. With synth.timing.clock_credit=same_pin a path of half a cycle gets credit for the
clock buffer that both of its edges pass."""
import json
import math
import os
from pathlib import Path
import re
import subprocess

root = Path(os.environ['TEST_TMPDIR'])
tech = Path('tech/lhdfake2n/base').absolute()
source = root / 'dut.v'
source.write_text('''module dut(input a, b, c, output y);
  wire w;
  XOR2 first (.A(a), .B(b), .Y(w));
  XOR2 second (.A(w), .B(c), .Y(y));
endmodule
''')


def with_conditions(arc):
    """The arc in both states of the other input, and one without a condition that takes twice as long."""
    other = {'A': 'B', 'B': 'A'}[re.search(r'related_pin : "(\w)"', arc)[1]]
    states = [arc.replace('non_unate;', f'{sense}_unate;\n      when : "{when}";')
              for sense, when in (('positive', '!' + other), ('negative', other))]
    slow = re.sub(r'(cell_(?:rise|fall)\(grid\) \{.*?values\()(.*?)(\);)',
                  lambda m: m[1] + re.sub(r'[\d.]+', lambda n: f'{2 * float(n[0]):.7f}', m[2]) + m[3], arc, flags=re.S)
    assert slow != arc
    return ''.join((*states, slow))


text = (tech / 'cells.lib').read_text()
start = text.index('cell(XOR2) {')
end = text.index('\ncell(', start)
cell, arcs = re.subn(r'    timing\(\) \{\n.*?\n    \}\n', lambda m: with_conditions(m[0]), text[start:end], flags=re.S)
assert arcs == 2 and cell.count('when :') == 4, cell
liberty = root / 'cells.lib'
liberty.write_text(text[:start] + cell + text[end:])


def run(work, option, *settings, rc=0):
    report = root / 'result.json'
    settings = (f'liberty={liberty}', 'mapper=bsyn', 'covers=false', 'size_explicit_cells=false', 'io_load=4', *settings)
    if option is not None:
        settings += (f'timing.default_arcs={option}',)
    p = subprocess.run(['lhd/lhd', 'synth', str(source), '--top', 'dut', '-q', '--workdir', str(root / work), '--result-json', str(report),
                        '--set', 'compile.slang.liberty_cells=true', *[arg for s in settings for arg in ('--set', 'synth.' + s)]],
                       capture_output=True, text=True)
    assert p.returncode == rc, (work, option, p.stdout[-2000:], p.stderr[-2000:])
    if rc:
        return p.stdout + p.stderr + report.read_text()
    return json.loads(report.read_text())


def delay(result):
    return result['qor']['sta']['designs'][0]['max_delay']


# Without wires the path is the two gates alone. A report is reused for the same arcs only.
fast = run('unplaced', None, 'wire_rc=0')
same = run('unplaced', 'false', 'wire_rc=0')
slow = run('unplaced', 'true', 'wire_rc=0')
again = run('unplaced', 'true', 'wire_rc=0')
assert delay(same) == delay(fast) > 0 and math.isclose(delay(slow), 2 * delay(fast), rel_tol=1e-3), (delay(fast), delay(same), delay(slow))
hits = [result['incremental']['sta']['hits'] for result in (fast, same, slow, again)]
assert hits == [0, 1, 0, 1], hits

# The timer that steers the placement counts the same arcs and loads as the report after it.
place = ('place=true', f'lef={tech}/tech.lef,{tech}/cells.lef', 'rcx_rules=', 'place.iterations=20', 'place.grid.density=8', 'place.growth=1')
placed = [run('placed', option, *place) for option in ('false', 'true')]
assert delay(placed[1]) > 1.5 * delay(placed[0]) > 0, [delay(result) for result in placed]
placed += [run('placed', 'false', *place, f'timing.driver_load={load}') for load in ('effective', 'total')]
assert 0 < delay(placed[2]) < 0.99 * delay(placed[0]) and delay(placed[3]) == delay(placed[0]), [delay(result) for result in placed]
for result in placed:
    steered = result['qor']['place']['timing_driven']['after_delay']
    assert math.isclose(steered, 1000 * delay(result), rel_tol=1e-3), (steered, delay(result))

# So does the search of the mapper. What it found with one choice is replayed for the same choice only.
source.write_text('''module dut(input clk, input [15:0] a, b, output reg [15:0] y);
  reg [15:0] ra, rb;
  always @(posedge clk) begin
    ra <= a; rb <= b;
    y <= ra + (rb ^ {ra[0], ra[15:1]});
  end
endmodule
''')
sdc = root / 'dut.sdc'
sdc.write_text('create_clock -name clk -period 0.03 [get_ports clk]\n')
searches = [run('mapped', option, 'wire_rc=0', f'sdc={sdc}')['qor']['bsyn'] for option in ('false', 'true') * 2]
wns = [search['baseline']['wns_ps'] for search in searches]
assert wns[:2] == wns[2:] and wns[1] < wns[0] - 1, wns
assert [search['replayed'] > 0 for search in searches] == [False, False, True, True], [(s['windows'], s['replayed']) for s in searches]

# Half a cycle from one register to the other behind a clock buffer whose early edges take half as long. The smaller of the two
# differences at the buffer is the one of the fall.
source.write_text('''module dut(input clk, d, output q);
  wire c, m;
  B17 root (.A(clk), .Y(c));
  FD launch (.K(c), .D(d), .Q(m));
  FDN capture (.K(c), .D(m), .Q(q));
endmodule
''')
sdc.write_text('''create_clock -name clk -period 0.2 [get_ports clk]
set_propagated_clock [get_clocks clk]
set_timing_derate -clock -early 0.5
''')
half = [run('half', None, 'wire_rc=0', f'sdc={sdc}', *option)['qor']['sta']['designs'][0]
        for option in ((), ('timing.clock_credit=same_edge',), ('timing.clock_credit=same_pin',))]
slack = [next(end['setup'] for end in design['endpoint_slacks'] if end['pin'] == 'capture:D') for design in half]
root_edges = next(sink for sink in half[0]['propagated_clock_sinks'] if sink['pin'] == 'launch:K')
spread = [root_edges['late'][edge]['arrival'] - root_edges['early'][edge]['arrival'] for edge in ('rise', 'fall')]
assert spread[0] > spread[1] > 0 and slack[1] == slack[0], (spread, slack)
assert math.isclose(slack[2] - slack[0], spread[1], rel_tol=1e-3), (spread, slack)

assert 'timing.default_arcs' in run('refused', 'sometimes', rc=2)
for setting, values in (('driver_load=some', 'total or effective'), ('clock_credit=none', 'same_edge or same_pin')):
    assert values in run('refused', None, 'timing.' + setting, rc=2)
print('PASS')
