#!/usr/bin/env python3
"""Opt-ins and fixes that let HighTide-style benchmarks (vendor-primitive stubs, hard macros) through
the direct reader and synthesis. Each section pins one behavior and, for an opt-in, its default."""
import json
import os
from pathlib import Path
import subprocess

root = Path(os.environ['TEST_TMPDIR']) / 'macro_bringup'
root.mkdir()
lib = Path('inou/lefdef/tests/data/sky130hd.lib').resolve()


def lhd(name, command, *, success=True):
    result = root / (name + '.json')
    diag = root / (name + '.diagnostics.jsonl')
    split = command.index('--') if '--' in command else len(command)  # reader args stay last
    # A hang watchdog, not a runtime budget: bazel's own timeout bounds the test. The flattened
    # state-array synth spends ~70 s in usyn's endpoint search on a fastbuild binary (8 s in opt).
    run = subprocess.run(['lhd/lhd', *command[:split], '--result-json', str(result), '--emit', f'diagnostics:{diag}', '-q', *command[split:]],
                         capture_output=True, text=True, timeout=240)
    data = json.loads(result.read_text())
    assert (run.returncode == 0) == success, (name, data, run.stdout, run.stderr)
    return diag.read_text() if diag.is_file() else ''


def result(name):
    return json.loads((root / (name + '.json')).read_text())


def verilog(name):
    return '\n'.join(p.read_text() for p in sorted((root / name).glob('*.v')))


# ---- a port declared twice under --compat=vcs ---------------------------------------------------------
twice = root / 'twice.v'
twice.write_text('''module twice(input a, input a, output y);
  assign y = a;
endmodule
module top(input a, output y);
  twice t(.a(a), .y(y));
endmodule
''')
lhd('twice', ['compile', str(twice), '--top', 'top', '--workdir', str(root / 'twiceW'), '--emit-dir', f'verilog:{root}/twice-net',
              '--', '--compat=vcs'])
net  = verilog('twice-net')
body = net[net.index('module twice('):]
body = body[:body.index('endmodule')]
assert body.count('input a') == 1 and '.a(a)' in net, net  # one port, one connection

# ---- compile.slang.liberty_cells: a standard cell instantiated by name -------------------------------
cell = root / 'cell.v'
cell.write_text('''module cellmod(input a, output y);
  sky130_fd_sc_hd__buf_1 b(.A(a), .X(y));
endmodule
''')
synth = ['synth', str(cell), '--top', 'cellmod', '--set', f'synth.liberty={lib}', '--set', 'synth.timing=false']
diag = lhd('cell_off', [*synth, '--set', 'compile.slang.liberty_cells=false', '--workdir', str(root / 'cellW0')],
           success=False)
assert 'unknown-module' in diag, diag
lhd('cell_default', [*synth, '--workdir', str(root / 'cellW1'), '--emit-dir', f'verilog:{root}/cell-net'])
net = verilog('cell-net')
assert 'sky130_fd_sc_hd__buf_1 b(' in net and '.A(a)' in net and 'module sky130_fd_sc_hd__buf_1' not in net, net

# A separately supplied macro Liberty must declare its cell to both the
# Verilog elaborator and the graph importer. Keep its escaped instance name.
macro_lib = root / 'sram.lib'
macro_lib.write_text('library (sram) { cell (SRAMX) { area : 4; '
                     'pin (A) { direction : input; } pin (Q) { direction : output; } } }')
mapped = root / 'mapped.v'
mapped.write_text('module mapped(input a,output y); SRAMX '+chr(92)+'bank/ram (.A(a),.Q(y)); endmodule')
lhd('mapped_macro', ['synth', str(mapped), '--top', 'mapped', '--set', f'synth.liberty={lib}',
                     '--set', f'synth.macro_liberty={macro_lib}', '--set', 'compile.slang.liberty_cells=true',
                     '--set', 'synth.input_mapped=true', '--set', 'synth.timing=false',
                     '--workdir', str(root/'mappedW'), '--emit-dir', f'verilog:{root}/mapped-net'])
assert 'bank/ram' in verilog('mapped-net') and 'SRAMX' in verilog('mapped-net')

# A module the sources define always wins over the Liberty cell of the same name.
own = root / 'own.v'
own.write_text(cell.read_text() + 'module sky130_fd_sc_hd__buf_1(input A, output X);\n  assign X = A;\nendmodule\n')
lhd('cell_own', ['synth', str(own), '--top', 'cellmod', '--set', f'synth.liberty={lib}', '--set', 'synth.timing=false',
                 '--set', 'compile.slang.liberty_cells=true', '--workdir', str(root / 'ownW')])

# ---- compile.slang.unconnected_input ----------------------------------------------------------------
open_in = root / 'open.v'
open_in.write_text('''module child(input c, input a, output y);
  assign y = c ? a : 1'b0;
endmodule
module open_in(input a, output y);
  child k(.a(a), .y(y));
endmodule
''')
for value, literal in [('x', ".c(1'bx)"), ('one', ".c(1'h1)"), ('zero', ".c(1'h0)")]:
    lhd('open_' + value, ['compile', str(open_in), '--top', 'open_in', '--set', f'compile.slang.unconnected_input={value}',
                          '--workdir', str(root / ('openW' + value)), '--emit-dir', f'verilog:{root}/open-{value}'])
    assert literal in verilog('open-' + value), (value, verilog('open-' + value))
diag = lhd('open_bad', ['compile', str(open_in), '--top', 'open_in', '--set', 'compile.slang.unconnected_input=maybe',
                        '--workdir', str(root / 'openWbad')], success=False)
assert 'bad-unconnected-input' in diag, diag

# ---- compile.slang.blackbox_attribute ----------------------------------------------------------------
stub = root / 'stub.v'
stub.write_text('''(* blackbox *)
module hardmac(input clk, input [3:0] a, output [3:0] y, output uclk);
endmodule
module top(input clk, input [3:0] d, output reg [3:0] q, output [3:0] y);
  wire uclk;
  hardmac m(.clk(clk), .a(d), .y(y), .uclk(uclk));
  always @(posedge uclk) q <= d;
endmodule
''')
base = ['compile', str(stub), '--top', 'top']
lhd('stub_default', [*base, '--workdir', str(root / 'stubW0'), '--emit-dir', f'verilog:{root}/stub-default'])
assert 'module hardmac' in verilog('stub-default'), verilog('stub-default')  # lowered as written: an empty body
lhd('stub_opt_in', [*base, '--set', 'compile.slang.blackbox_attribute=true', '--workdir', str(root / 'stubW1'),
                    '--emit-dir', f'verilog:{root}/stub-opt'])
net = verilog('stub-opt')
assert 'module hardmac' not in net and 'hardmac m(' in net and '.uclk(' in net, net  # an opaque instance, no body
# The flag survives an ln: directory, so a later compile of the saved units keeps the instance opaque.
lhd('stub_ln', [*base, '--set', 'compile.slang.blackbox_attribute=true', '--workdir', str(root / 'stubW2'),
                '--emit-dir', f'ln:{root}/stub-ln'])
lhd('stub_from_ln', ['compile', f'ln:{root}/stub-ln', '--top', 'top', '--workdir', str(root / 'stubW3'),
                     '--emit-dir', f'verilog:{root}/stub-from-ln'])
net = verilog('stub-from-ln')
assert 'module hardmac' not in net and 'hardmac m(' in net, net

# ---- compile.slang.flatten_state_arrays ---------------------------------------------------------------
# Constant-index element and partial writes plus a runtime read of one unpacked state array. A
# Memory (one port per access site) is the default; the flag makes it four registers' worth of
# bits, proven equal to hand-written registers.
array = root / 'array.v'
array.write_text('''module arr(input clk, input [1:0] sel, input [1:0] ws, input [7:0] d, input [3:0] we, input wen,
           output [3:0] vs, output [7:0] q, output [7:0] dyn);
  reg [15:0] st [0:3];
  genvar i;
  generate for (i = 0; i < 4; i = i + 1) begin : g
    always @(posedge clk) if (we[i]) begin st[i][7:0] <= d; st[i][15] <= 1'b1; end
    assign vs[i] = st[i][15];
  end endgenerate
  always @(posedge clk) if (wen) st[ws][14:8] <= d[6:0];
  assign dyn = st[sel][7:0];
  assign q = st[0][7:0] ^ st[1][7:0] ^ st[2][7:0] ^ st[3][7:0];
endmodule
''')
golden = root / 'golden.v'
golden.write_text('''module arr(input clk, input [1:0] sel, input [1:0] ws, input [7:0] d, input [3:0] we, input wen,
           output [3:0] vs, output [7:0] q, output [7:0] dyn);
  reg [15:0] r0, r1, r2, r3;
  always @(posedge clk) begin
    if (we[0]) begin r0[7:0] <= d; r0[15] <= 1'b1; end
    if (we[1]) begin r1[7:0] <= d; r1[15] <= 1'b1; end
    if (we[2]) begin r2[7:0] <= d; r2[15] <= 1'b1; end
    if (we[3]) begin r3[7:0] <= d; r3[15] <= 1'b1; end
    if (wen && ws == 2'd0) r0[14:8] <= d[6:0];
    if (wen && ws == 2'd1) r1[14:8] <= d[6:0];
    if (wen && ws == 2'd2) r2[14:8] <= d[6:0];
    if (wen && ws == 2'd3) r3[14:8] <= d[6:0];
  end
  assign vs = {r3[15], r2[15], r1[15], r0[15]};
  assign dyn = sel == 2'd0 ? r0[7:0] : sel == 2'd1 ? r1[7:0] : sel == 2'd2 ? r2[7:0] : r3[7:0];
  assign q = r0[7:0] ^ r1[7:0] ^ r2[7:0] ^ r3[7:0];
endmodule
''')
for name, flag in [('array_mem', 'false'), ('array_flat', 'true')]:
    lhd(name, ['synth', str(array), '--top', 'arr', '--set', f'synth.liberty={lib}', '--set', 'synth.timing=false',
               '--set', 'synth.memory=flops', '--set', f'compile.slang.flatten_state_arrays={flag}',
               '--workdir', str(root / (name + 'W')), '--emit-dir', f'verilog:{root}/{name}-net'])
    assert ('cgen_memory' in verilog(name + '-net')) == (flag == 'false'), (name, verilog(name + '-net'))
lhd('array_rtl', ['compile', str(array), '--top', 'arr', '--set', 'compile.slang.flatten_state_arrays=true',
                  '--workdir', str(root / 'arrayW'), '--emit-dir', f'verilog:{root}/array-rtl'])
lhd('golden_rtl', ['compile', str(golden), '--top', 'arr', '--workdir', str(root / 'goldenW'), '--emit-dir', f'verilog:{root}/golden-rtl'])
lec = lhd('lec', ['lec', '--impl', f'verilog:{root}/array-rtl/arr.v', '--ref', f'verilog:{root}/golden-rtl/arr.v', '--top', 'arr'])

# ---- a constant-inactive asynchronous reset maps to a plain DFF cell ----------------------------------
reset = root / 'reset.v'
reset.write_text('''module ff(input clk, input rst, input d, output reg q);
  always @(posedge clk or posedge rst) if (rst) q <= 1'b0; else q <= d;
endmodule
module top(input clk, input d, output q);
  ff u(.clk(clk), .rst(1'b0), .d(d), .q(q));
endmodule
''')
diag = lhd('reset', ['synth', str(reset), '--top', 'top', '--set', f'synth.liberty={lib}', '--set', 'synth.timing=false',
                     '--set', 'compile.specialize_modules=true', '--workdir', str(root / 'resetW'),
                     '--emit-dir', f'verilog:{root}/reset-net'])
net = verilog('reset-net')
assert 'reset-native' not in diag and 'sky130_fd_sc_hd__dfxtp_1' in net and 'always @' not in net, (diag, net)
# ---- an interface-only Liberty macro (no arcs, no area) keeps timing complete ------------------------
# litepci's pcie_us placeholder states pins and capacitances only. Timing-driven placement refuses
# a design whose cells lack timing or area, so such a macro must not make the report incomplete.
macro_lib = root / 'macro.lib'
text = lib.read_text().rstrip()
assert text.endswith('}')
macro_lib.write_text(text[:-1] + '''
 cell ("pcie_stub") {
  pin ("din") { direction : input; capacitance : 0.001; }
  pin ("dout") { direction : output; }
 }
}
''')
macro = root / 'macro.v'
macro.write_text('''(* blackbox *)
module pcie_stub(input din, output dout);
endmodule
module top(input clk, input a, output y);
  wire w;
  pcie_stub u(.din(a), .dout(w));
  reg q;
  always @(posedge clk) q <= w;
  assign y = q;
endmodule
''')
sdc = root / 'macro.sdc'
sdc.write_text('create_clock -name clk -period 10 [get_ports clk]\nset_input_delay 0 -clock clk [all_inputs]\n'
               'set_output_delay 0 -clock clk [all_outputs]\n')
lhd('macro_timing', ['synth', str(macro), '--top', 'top', '--set', f'synth.liberty={macro_lib}', '--set', f'synth.sdc={sdc}',
                     '--set', 'compile.slang.blackbox_attribute=true', '--workdir', str(root / 'macroW')])
sta = result('macro_timing')['qor']['sta']['designs'][0]
assert sta['timing_cells_complete'] is True and 'area' in sta, sta

print('Macro and vendor-stub bring-up behaviors pass')
