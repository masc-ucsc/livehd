#!/usr/bin/env python3
"""The sizing of a whole design stays when it only costs slack that nobody needs: of a clock that passes, or of hold before there is a clock tree."""
from concurrent.futures import ThreadPoolExecutor
import os
from pathlib import Path
import re
import subprocess

root = Path(os.environ['TEST_TMPDIR'])
data = Path('tech/lhdfake2n/base')
sdc = root / 'clock.sdc'
sdc.write_text('create_clock -name clk -period 0.040 [get_ports clk]\n'
               'set_input_delay -clock clk 0 [all_inputs -no_clocks]\n'
               'set_output_delay -clock clk 0 [all_outputs]\n')
add = 'q <= (ra + rb) ^ (rb & rc); if (enable) k <= ra ^ rb;'
subtract = 'q <= ra - rb; p <= ^(ra & rb); if (enable) k <= ra;'
to_route = ('synth.place=true', 'synth.place.utilization=0.30', 'synth.route=true', 'synth.clock.tree=true')


def synth(name, width, body, *more):
    """The arithmetic misses the clock. The clock gate of k has a clock of its own in the timer, which passes."""
    rtl = root / f'{name}.v'
    rtl.write_text(f'''
module {name}(input clk, input en, input [{width - 1}:0] a, b, c, output reg [{width - 1}:0] q, k, output reg p);
  reg [{width - 1}:0] ra, rb, rc;
  reg enable;
  always @(posedge clk) begin
    ra <= a; rb <= b; rc <= c; enable <= en;
    {body}
  end
endmodule
''')
    settings = (f'synth.liberty={data}/cells.lib', f'synth.sdc={sdc}', f'synth.lef={data}/tech.lef,{data}/cells.lef', 'synth.rcx_rules=',
                'lhd.jobs=1', *more)
    stop = ('--until', 'pass.abc') if more else ()
    done = subprocess.run(['lhd/lhd', 'synth', str(rtl), '--top', name, '--workdir', str(root / name), '--stats', *stop,
                           *(arg for setting in settings for arg in ('--set', setting))], capture_output=True, text=True)
    assert done.returncode == 0, (name, done.stdout[-1000:], done.stderr[-2000:])
    return done.stdout


with ThreadPoolExecutor() as runs:
    netlists = [runs.submit(synth, 'add', 12, add), runs.submit(synth, 'subtract', 16, subtract)]
    routed = [runs.submit(synth, f'routed_add{width}', width, add, *to_route) for width in (8, 12)]
    netlists, routed = ([run.result() for run in logs] for logs in (netlists, routed))
wrong = []
# A netlist to deliver gets its buffer trees and then a last sizing.
for log in netlists:
    line, = re.findall(r'realized sizing: .*', log)
    tns, new_tns, area, new_area = map(float, re.search(r'TNS (\S+) -> (\S+) ps area (\S+) -> ([\d.]+)', line).groups())
    if 'reverted' in line or not (new_tns > tns or new_area < area):
        wrong.append(line)
# On the way to a routed design each mapping is sized before it is compared with the others.
for log in routed:
    lines = [line for line in re.findall(r'sizing candidate .*', log) if ', 0 trials' not in line]
    if not lines or all('reverted' in line for line in lines):
        wrong.append(lines)
assert not wrong, wrong
