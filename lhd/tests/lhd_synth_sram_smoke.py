#!/usr/bin/env python3
"""synth.memory=sram turns a memory kept native into a generated macro: any port count, a Liberty and a LEF view,
a body-less instance in the netlist; a memory below synth.memory.max_bits is flops."""
import json
import os
from pathlib import Path
import re
import subprocess

root = Path(os.environ['TEST_TMPDIR']) / 'synth_sram'
root.mkdir()
source = root / 'top.v'
source.write_text('''module top(input clk, input [10:0] ra, wa, input [31:0] wd, input we, output reg [31:0] q,
   input [3:0] a1, a2, b1, b2, input [7:0] d1, d2, input w1, w2, output [7:0] r1, r2);
  reg [31:0] mem [0:2047];            // 64 Kib: a macro
  always @(posedge clk) begin if (we) mem[wa] <= wd; q <= mem[ra]; end
  reg [7:0] rf [0:15];                // 128 bits, two writers and two readers: below the smallest macro
  always @(posedge clk) begin if (w1) rf[a1] <= d1; if (w2) rf[a2] <= d2; end
  assign r1 = rf[b1];
  assign r2 = rf[b2];
endmodule
''')
lib = Path('inou/lefdef/tests/data/sky130hd.lib')

def synth(name, *sets, src=source, refusal=None):
    result = root / (name + '.json')
    cmd = ['lhd/lhd', 'synth', str(src), '--top', 'top', '--workdir', str(root / name), '--result-json', str(result),
           '--emit-dir', f'verilog:{root}/{name}_net', '--emit-dir', f'lg:{root}/{name}_lg',
           '--set', f'synth.liberty={lib}', '--set', 'synth.timing=false']
    for s in sets:
        cmd += ['--set', s]
    run = subprocess.run(cmd + ['--', '--compat=vcs'], capture_output=True, text=True, timeout=300)
    if refusal is not None:
        error = json.loads(result.read_text())['error']
        assert run.returncode and error['class'] == 'unsupported' and refusal in error['message'], error
        assert 'require_sram' in error['hint'], error
        return run.stderr
    assert run.returncode == 0, (run.stdout[-2000:], run.stderr[-2000:])
    return run.stderr

# off by default: the memory stays a cgen_memory instance, no macro views
err = synth('plain', 'synth.memory=macro')
assert 'synth.memory=sram' not in err, err
assert not (root / 'plain/synth/sram.lef').exists()

err = synth('sram', 'synth.memory=sram')
assert '1 memories became macros' in err, err
lef = (root / 'sram/synth/sram.lef').read_text()
lib_files = sorted((root / 'sram/synth/sram').glob('*.lib'))
assert len(lib_files) == 1, lib_files   # one library per file: OpenSTA reads one per file
lib_text = lib_files[0].read_text()
name = re.search(r'^MACRO (\S+)', lef, re.M).group(1)
assert len(re.findall(r'^MACRO ', lef, re.M)) == 1, lef[:400]
assert f'cell({name})' in lib_text and 'memory()' in lib_text
for pin in ('rd_addr_0[10]', 'wr_din_0[31]', 'rd_dout_0[31]', 'clk'):
    assert f'PIN {pin}\n' in lef, pin
net = '\n'.join(p.read_text() for p in (root / 'sram_net').glob('*.v'))
assert re.search(rf'^{name} \w+\(', net, re.M), net[:600]
assert f'module {name}' not in net, 'the macro has no body'
# The lg: netlist keeps the native memory, and the workdir tells which macro replaced it.
def inventory(*args):
    run = subprocess.run(['lhd/lhd', 'tool', 'memory', f'lg:{root}/sram_lg', '--top', 'top', *args, '--diag-fmt', 'json'],
                         check=True, capture_output=True, text=True)
    return {r['path']: (r['realization'], r['cell'], r['depth'], r['width']) for r in map(json.loads, run.stdout.splitlines())}
assert inventory()['top.mem'] == ('inferred-ram', None, 2048, 32)
assert inventory('--workdir', str(root / 'sram')) == {'top.mem': ('bound-macro', name, 2048, 32), 'top.rf': ('registers', None, 16, 8)}

# the register file went to flops
assert len(re.findall(r'^cgen_memory_\w+ ', net, re.M)) == 1 or '_blasted' in net

# The threshold on a small memory (blasting the 64 Kib one to flops would dominate the test time): 2 Kib is a
# macro by default and flops below synth.memory.max_bits.
small = root / 'small.v'
small.write_text('''module top(input clk, input [5:0] ra, wa, input [31:0] wd, input we, output reg [31:0] q);
  reg [31:0] mem [0:63];
  always @(posedge clk) begin if (we) mem[wa] <= wd; q <= mem[ra]; end
endmodule
''')
err = synth('small', 'synth.memory=sram', src=small)
assert '1 memories became macros' in err, err
err = synth('min', 'synth.memory=sram', 'synth.memory.max_bits=100000', src=small)
assert 'became macros' not in err, err

# The strict policy fails before mapping an array with a whole-array reset.
# The identical array without the reset must still become a macro at the cutoff.
err = synth('strict', 'synth.memory=sram', 'synth.memory.max_bits=2048', 'synth.memory.require_sram=true', src=small)
assert '1 memories became macros' in err, err
reset = root / 'reset.v'
reset.write_text(small.read_text().replace('input clk,', 'input clk, input rst,').replace(
    'if (we)', 'if (rst) begin for (integer i = 0; i < 64; i = i + 1) mem[i] <= 0; end else if (we)'))
synth('reset', 'synth.memory=sram', 'synth.memory.max_bits=2048', 'synth.memory.require_sram=true',
      src=reset, refusal='cannot become an SRAM')

# sram_fit (what synth.memory=auto does with synth.place): a macro only for a fakeram shape -- more than 4096 bits,
# at least 32 entries, at most 2 ports. The 2 Kib memory, a shallow wide one and a 3-port one fold to flops.
err = synth('fit_small', 'synth.memory=sram_fit', src=small)
assert 'became macros' not in err, err
deep = root / 'deep.v'
deep.write_text('''module top(input clk, input [7:0] ra, wa, input [31:0] wd, input we, output reg [31:0] q);
  reg [31:0] mem [0:255];             // 8 Kib, 256 entries, 1r1w: a fakeram shape
  always @(posedge clk) begin if (we) mem[wa] <= wd; q <= mem[ra]; end
endmodule
''')
err = synth('fit_deep', 'synth.memory=sram_fit', src=deep)
assert '1 memories became macros' in err, err
shallow = root / 'shallow.v'
shallow.write_text('''module top(input clk, input [3:0] ra, wa, input [271:0] wd, input we, output reg [271:0] q);
  reg [271:0] mem [0:15];             // 4352 bits but only 16 entries: flops (no SRAM macro shape)
  always @(posedge clk) begin if (we) mem[wa] <= wd; q <= mem[ra]; end
endmodule
''')
err = synth('fit_shallow', 'synth.memory=sram_fit', src=shallow)
assert 'became macros' not in err, err
err = synth('sram_shallow', 'synth.memory=sram', src=shallow)
assert '1 memories became macros' in err, err   # plain sram keeps any shape
ported = root / 'ported.v'
ported.write_text('''module top(input clk, input [5:0] ra, rb, wa, input [71:0] wd, input we, output reg [71:0] qa, qb);
  reg [71:0] mem [0:63];              // 4608 bits and 64 entries, but 2 reads + 1 write: flops
  always @(posedge clk) begin if (we) mem[wa] <= wd; qa <= mem[ra]; qb <= mem[rb]; end
endmodule
''')
err = synth('fit_ported', 'synth.memory=sram_fit', src=ported)
assert 'became macros' not in err, err

# An array that powers on to something other than zero has no macro, so it becomes flops. This one has more entries than
# the default loop limit (4000) of the reader that expands it.
contents = root / 'contents.v'
contents.write_text('''module top(input clk, input [12:0] ra, wa, input wd, we, output reg q);
  reg mem [0:4999];
  integer k;
  initial for (k = 0; k < 5000; k = k + 1) mem[k] = 1'b1;
  always @(posedge clk) begin if (we) mem[wa] <= wd; q <= mem[ra]; end
endmodule
''')
err = synth('contents', 'synth.memory=sram', src=contents)
assert 'became macros' not in err and 'memory-init-dropped' not in err, err
synth('contents_forbidden', 'synth.memory=sram', 'synth.memory.require_sram=true', src=contents, refusal='power-on contents')
err = synth('contents_flops', 'synth.memory=flops', 'synth.drop_init=true', src=contents)
net = '\n'.join(p.read_text() for p in (root / 'contents_flops_net').glob('*.v'))
flops = len(re.findall(r'^\s*sky130_fd_sc_hd__(?:e?df\w+) ', net, re.M))
assert flops >= 5000, flops
# synth.drop_init gives up what the array powers on to, as it does for a register: then it is a macro.
for mapper in ('bsyn', 'abc'):
    err = synth('contents_' + mapper, 'synth.memory=sram', 'synth.memory.require_sram=true', 'synth.drop_init=true',
                'synth.mapper=' + mapper, src=contents)
    assert '1 memories became macros' in err and 'memory-init-dropped' in err, err
# Nothing writes a ROM: its contents are its function, and stay.
for name, write in (('rom', ''), ('rom_off', "if (1'b0) mem[ra] <= 8'd0;")):
    rom = root / (name + '.v')
    rom.write_text(f'''module top(input clk, input [8:0] ra, output reg [7:0] q);
  reg [7:0] mem [0:511];
  integer k;
  initial for (k = 0; k < 512; k = k + 1) mem[k] = k * 37;
  always @(posedge clk) begin {write} q <= mem[ra]; end
endmodule
''')
    err = synth(name, 'synth.memory=sram', 'synth.drop_init=true', src=rom)
    assert 'became macros' not in err and 'memory-init-dropped' not in err, err
print('PASS')
