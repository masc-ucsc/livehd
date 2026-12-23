#!/usr/bin/env python3
"""BSYN keeps a memory a native block, and the flattened (placed) netlist keeps
every state named after its source, so lhd lec pairs the states by name.

The memory stays one native block (no `_mem[` flops), and the placed netlist is
PROVEN-full with no unpaired state. The registers have an enable, synchronous
resets and a Liberty clock gate.
A region wrapper is anonymous; the placed (flattened) netlist spells it as a
transparent `__flat___sub_<id>` scope, never `sub_<id>`, which hid the source
names from the LEC state pairing."""
import json
import os
from pathlib import Path
import re
import subprocess
import sys

sys.path.insert(0, 'lhd/tests')
from sky130_fixture import seq_library  # noqa: E402

root = Path(os.environ['TEST_TMPDIR']) / 'bsynmem'
root.mkdir()
libdir = Path('inou/lefdef/tests/data')
lhd = 'lhd/lhd'

seq_library(root)
sdc = root / 'm.sdc'
sdc.write_text('create_clock -name clk -period 10 [get_ports clk]\n')

regs = ('module unit(input clk, rst, en, input [3:0] a, output reg [3:0] q);\n'
        "  always_ff @(posedge clk) if (rst) q <= 4'd0; else if (en) q <= q ^ a;\n"
        'endmodule\n')
gated = ('  wire gclk;\n'
         '  sky130_fd_sc_hd__dlclkp_1 g(.CLK(clk), .GATE(ge), .GCLK(gclk));\n'
         '  unit u0(.clk(clk), .rst(rst), .en(en), .a(a), .q(q1));\n'
         '  always_ff @(posedge gclk) q2 <= q2 ^ (a & wd);\n')
ports = ('input clk, rst, en, ge, we, input [2:0] wa, ra, input [3:0] wd, a,\n'
         '  output reg [3:0] rd, output [3:0] q1, output reg [3:0] q2, output reg q3')
# An 8 x 4 memory whose write address comes from a register that also feeds
# logic (one net drives a cell and the memory), plus the registers.
(root / 'memreg.v').write_text(regs + f'module memreg({ports});\n'
                               '  reg [3:0] mem [0:7];\n'
                               '  reg [2:0] wa_q;\n'
                               '  always_ff @(posedge clk) wa_q <= wa ^ a[2:0];\n'
                               '  always_ff @(posedge clk) if (we) mem[wa_q] <= wd;\n'
                               '  always_ff @(posedge clk) rd <= mem[ra];\n' + gated +
                               "  always_ff @(posedge clk) if (rst) q3 <= 1'b0; else q3 <= (a[0] & a[1]) | wd[2] | wa_q[1];\n"
                               'endmodule\n')
subprocess.run([lhd, 'pass', 'liberty', 'gensim', str(root / 'seq.lib'), '--emit-dir', f'lg:{root}/cells', '--workdir',
                str(root / 'gensim'), '-q'], check=True, capture_output=True, timeout=20)

BSYN = ['--set', 'synth.mapper=bsyn', '--set', 'synth.memory=macro']  # the native memory block is the subject
PLACE = ['--set', 'synth.place=true', '--set', 'synth.place.timing_driven=false', '--set', 'synth.place.iterations=80',
         '--set', 'synth.place.grid.density=8']


def synth(tag, top, *extra):
    work = root / f'W_{tag}'
    result = root / f'{tag}.json'
    argv = [lhd, 'synth', str(root / f'{top}.v'), '--top', top, '-q', '--workdir', str(work), '--set',
            f'synth.liberty={root}/seq.lib', '--set', 'synth.rcx_rules=', '--set', f'synth.lef={libdir}/sky130hd.tlef,{root}/seq.lef', '--set',
            f'synth.sdc={sdc}', '--set', 'synth.timing=false', '--set', 'compile.slang.liberty_cells=true', '--emit-dir',
            f'verilog:{root}/v_{tag}', '--result-json', str(result)] + BSYN + list(extra)
    completed = subprocess.run(argv, capture_output=True, text=True, timeout=25)
    assert result.is_file(), (tag, completed.returncode, completed.stdout[-2000:], completed.stderr[-2000:])
    data = json.loads(result.read_text())
    assert completed.returncode == 0, (tag, data.get('error'))
    netlist = ''.join(p.read_text() for p in sorted((root / f'v_{tag}').glob('*.v')))
    return work, data['qor'], netlist


def lec(tag, work, top):
    out = root / f'{tag}.lec.json'
    libs = ['--lib', f'lg:{root}/cells']
    subprocess.run([lhd, 'lec', '--impl', f'lg:{work}/synth/net', '--ref', f'verilog:{root}/{top}.v', '--top', top] + libs +
                   ['--set', 'formal.effort=proof', '--set', 'formal.work_budget=10', '--workdir',
                    str(root / f'lec_{tag}'), '--result-json', str(out)],
                   capture_output=True, timeout=25)
    data = json.loads(out.read_text())
    assert 'lec' in data, (tag, data.get('error'))
    got = data['lec']
    assert got['verdict'] == 'proven-full' and not got['bounded'], (tag, got['verdict'], data.get('error'))
    # Paired by name: no state on either side left without its counterpart.
    assert not got.get('unpaired_state'), (tag, got.get('unpaired_state'))


def no_region_scope(netlist, tag):
    # Placed names: anonymous region wrappers are transparent scopes only (kept just where two regions share a name).
    assert not re.search(r'(^|[\s\\.])sub_\d+\.', netlist), (tag, re.findall(r'\S*sub_\d+\.\S*', netlist)[:5])


work, qor, netlist = synth('cmos', 'memreg', *PLACE)
assert 'cgen_memory_' in netlist and '_mem[' not in netlist, 'BSYN must keep the memory one native block'
no_region_scope(netlist, 'cmos')
lec('cmos', work, 'memreg')
print('ok')
