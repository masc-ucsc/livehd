#!/usr/bin/env python3
"""A register moves over a late gate when that closes setup and the gate keeps its power-on and asynchronous value. The design stays the same."""
import json
import os
from pathlib import Path
import re
import subprocess

root = Path(os.environ['TEST_TMPDIR'])
tech = Path('tech/lhdfake2n')


def lhd(*args):
    done = subprocess.run(['lhd/lhd', *map(str, args)], capture_output=True, text=True)
    assert done.returncode == 0, (args, done.stdout[-1000:], done.stderr[-2000:])


libraries = {'base': (tech / 'base/cells.lib', 0.012), 'sized': (tech / 'sized/cells.lib', 0.065)}
for value in '01':  # registers that start at this value by themselves
    text, plain = re.subn(r'\n( *)(ff *\([^)]*\) *\{(?!.*(?:clear|preset)))', rf'\n\1livehd_power_on : {value};\n\1\2', libraries['base'][0].read_text())
    assert plain
    (root / f'start{value}.lib').write_text(text)
    libraries[f'start{value}'] = (root / f'start{value}.lib', 0.012)
for library, (cells, period) in libraries.items():
    (root / f'{library}.sdc').write_text(f'create_clock -name clk -period {period} [get_ports clk]\n'
                                         'set_input_delay -clock clk 0 [all_inputs -no_clocks]\n'
                                         'set_output_delay -clock clk 0 [all_outputs]\n')
    lhd('pass', 'liberty', 'gensim', cells, '--emit-dir', f'lg:{root}/{library}', '--workdir', root / f'{library}_models')
start = "initial {{x, y, ra, rb, re, rf, q, s}} = {{31{{1'b{}}}}};"
moved = {}
for name, library, values, event, update, moves in (
    ('plain', 'base', '', '', 'x <= nx; y <= ny;', True),
    ('reset', 'base', '', '', "x <= rst ? 1'b0 : nx; y <= rst ? 1'b1 : ny;", True),
    ('zeros', 'start0', start.format(0), '', 'x <= nx; y <= ny;', None),
    ('ones', 'start1', start.format(1), '', 'x <= nx; y <= ny;', None),
    # The xor of two zeros is the zero that the first register is cleared to. The xor of two ones is not its one.
    ('clear', 'sized', '', 'or posedge rst', "if (rst) begin x <= 1'b0; y <= 1'b0; end else begin x <= nx; y <= ny; end", True),
    ('preset', 'sized', '', 'or posedge rst', "if (rst) begin x <= 1'b1; y <= 1'b1; end else begin x <= nx; y <= ny; end", False),
):
    # The xor of two registers has eight readers and is late. Before the registers there is time for it. y has a reader of its own.
    rtl = root / f'{name}.v'
    rtl.write_text(f'''
module {name}(input clk, input rst, input [1:0] a, b, input [7:0] e, f, output reg [7:0] q, output reg s);
  reg x, y;
  reg [1:0] ra, rb;
  reg [7:0] re, rf;
  wire nx = ra[0] & rb[0], ny = ra[1] | rb[1];
  {values}
  always @(posedge clk {event}) begin {update} end
  always @(posedge clk) begin
    ra <= a; rb <= b; re <= e; rf <= f;
    s <= y;
    q <= ({{8{{x ^ y}}}} & re) ^ rf;
  end
endmodule
''')
    result = root / f'{name}.json'
    settings = ('synth.mapper=bsyn', f'synth.liberty={libraries[library][0]}', f'synth.sdc={root}/{library}.sdc', 'synth.backsynth.retime=true')
    lhd('synth', rtl, '--top', name, '--workdir', root / name, '--result-json', result, *(arg for s in settings for arg in ('--set', s)))
    moved[name] = sum(step.startswith('synth.retime.proved') for step in json.loads(result.read_text())['recipe'])
    assert moves is None or moved[name] == moves, (name, moved)
    if moved[name]:
        # No register keeps its value for more than a cycle, so a bounded proof covers all that the design can do.
        lhd('lec', '--ref', f'verilog:{rtl}', '--impl', f'lg:{root}/{name}/synth/net', '--lib', f'lg:{root}/{library}', '--top', name,
            '--set', 'formal.effort=proof', '--workdir', root / f'{name}_proof', '--result-json', result)
        proof = json.loads(result.read_text())['lec']
        assert proof['verdict'] == 'proven-full' or (proof['verdict'] == 'proven-bounded' and proof['bound'] > 4), (name, proof)
# The mapper takes an xor or an xnor. One of them keeps the zeros that both registers start at, and the other one the ones.
assert {moved['zeros'], moved['ones']} == {0, 1}, moved
