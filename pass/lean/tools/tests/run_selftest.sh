#!/usr/bin/env bash
set -euo pipefail
# Self-test of `cert_run` (pass/lean/tools/sim/cert_run.lean, HDLProof/Run/*): running a
# program on a design. Formats: pass/lean/tools/formats/run.md and bind.md.
#
# Fixtures, through the real flow (slang reader -> LGraph -> DCERT4):
#   busm   a small CPU on a valid/ready bus: 32-bit instructions (load immediate, add, store,
#          load, decrement, jump if not zero), every output registered. Its program prints
#          "ABBB" on the console, writes 0x2a to the register `sig` and exits with code 0.
#   busm_mealy  busm with an output that is `mem_ready` itself (a Mealy output)
#   busm_proto  busm that moves the address while a data request waits (a protocol error)
#   seqm   a sequencer reading an 8-bit RAM at its counter; seqm_init loads the same RAM with
#          $readmemh at power-on
# Checks:
#   load      the program as ELF, as .bin at 0 and as $readmemh .hex: same console, register,
#             exit code and steps.trace
#   latency   zero, fixed:3 and random:7:5 give the same console, register and exit code
#   replay    cert_trace on the run's inputs.stim prints its steps.trace (ir and vc), so the
#             closed-loop run is the open-loop trace of the ticks it applied (runCycles_sound)
#   routes    route:vc, route:ref and route:fp (also with opt:off) give the same steps.trace as ir;
#             lockstep:vc, and route:fp lockstep:ir, run to exit
#   ckpt      a checkpoint at cycle 30 (with the host in its ext section) resumes to the same
#             end: steps.trace from cycle 30, console, register, exit code, final checkpoint;
#             route:fp writes the same checkpoints and resumes the ir route's
#   stops     limit, stop-output, breakpoint, watchpoint, bus-error, rom-write, protocol, mealy,
#             exit with a nonzero code (exit code 1)
#   RTL load  seqm with load:prog8.hex:mem0, and with load:prog8.bin@0:mem0, prints what seqm_init
#             prints; a word past the memory's depth is refused
#   vcd       the VCD is in lhd sim's layout (sim/formats/vcd.md: the clock first, ranges, flops by
#             their `sim` name) and sampled after the edge: busm's outputs at #10k are STEP k+1's
#   engines   every route and knob combination `EngineSelector` builds (HDLProof/Run/Engine) on busm,
#             busm_mealy, seqm and seqm_init: 300 cycles of random ticks, stepped once, twice from
#             one state, after two peeks, reloaded from a checkpoint, and as a Moore loop's engine
#             (one peek with other inputs on a Moore design), against ref
#             (tests/engine_check.lean, interpreted against .olean-dev): exactly 16 x 5 x 4 = 320
#             runs (RS-01), and each certificate's run passes engine_check's coverage check;
#             busm, seqm and seqm_init are Moore, busm_mealy is not;
#             control: one certificate gives 65, which the exact count rejects
#   moore     busm is Moore (Compiler/Moore's isMoore: every output registered): on ir, ir:raw, vc,
#             ref, fp and fp loop:full each cycle peeks once (vc its own peek, the others the
#             output cone's) and steps once (the summary's `evaluations` line: peeks = cycles,
#             steps = applied), vc inc:off (no peek) steps once more only on a cycle where a
#             request completed, with no mealy check; every trace file and the final
#             checkpoint equal moore:off's (the Mealy loop), whose counts are higher (control).
#             busm_mealy (an output that is mem_ready) is refused by the check, `moore: no` names
#             the output, and the run stops with `mealy` on ir, vc and fp
#   refusals  (RS-09) another design's checkpoint, a host section the bind file does not fit,
#             ckpt-at outside the run (exit 2), load: with no host memory (exit 2), a truncated
#             ELF, a file that is not a certificate (exit 3); each has its accepted twin above
#   traces    (RS-10) console.txt is the console, bus.trace has the program's fetch of word 0 and
#             its 4 console writes, and every route writes the same bus.trace; control: latency
#             moves the transfers' cycles, not the transfers
#   images    (RS-11) the program as 16-bit $readmemh words (word:2) and as an ELF whose p_vaddr
#             differs from p_paddr run as the ELF does; with vaddr the image lands outside every
#             region (exit 3); control: the 16-bit words without word:2 do not print the console
#   bind      (RS-12) `const` inputs drive the run as a stim file's `in` lines do; a bus with
#             `we=` in place of `wstrb=` runs the program; control: another constant, other lines
#   launcher  (RS-22) make_sim_launcher.py's controls on seqm's certificate module (no SKIP), and
#             the launcher it emits, built against .olean-dev, prints cert_trace's lines
#
# CK_NAT=<dir with native cert_run and cert_trace> uses them; otherwise the drivers run
# interpreted against formal/lean/.olean-dev (build it with formal/lean/.build-proj.sh).
# Needs python3 for the program images.

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT="$(cd "$SCRIPT_DIR/../../../.." && pwd)"
OUT="${OUT:-$ROOT/generated/master_port/run_selftest}"
LHD="${LHD:-$ROOT/bazel-bin/lhd/lhd}"
CK_NAT="${CK_NAT:-}"
[[ -x "$LHD" ]] || { echo "build //lhd:lhd first" >&2; exit 2; }
command -v python3 >/dev/null || { echo "python3 not on PATH" >&2; exit 2; }
rm -rf -- "$OUT"
mkdir -p "$OUT"

cat > "$OUT/busm.v" <<'EOF'
module busm(input clk, input resetn,
            output reg mem_valid, output reg mem_instr, output reg [31:0] mem_addr,
            output reg [31:0] mem_wdata, output reg [3:0] mem_wstrb,
            input mem_ready, input [31:0] mem_rdata,
            output [31:0] acc_o, output [31:0] pc_o);
  reg [31:0] pc;
  reg [31:0] acc;
  reg [31:0] ir;
  reg [1:0] st;
  assign acc_o = acc;
  assign pc_o = pc;
  always @(posedge clk) begin
    if (!resetn) begin
      pc <= 32'd0; acc <= 32'd0; ir <= 32'd0; st <= 2'd0;
      mem_valid <= 1'b0; mem_instr <= 1'b0; mem_addr <= 32'd0; mem_wdata <= 32'd0; mem_wstrb <= 4'd0;
    end else begin
      case (st)
        2'd0: begin mem_valid <= 1'b1; mem_instr <= 1'b1; mem_addr <= pc; mem_wstrb <= 4'd0; st <= 2'd1; end
        2'd1: if (mem_ready) begin
          mem_valid <= 1'b0; mem_instr <= 1'b0; ir <= mem_rdata; pc <= pc + 32'd4;
          case (mem_rdata[31:28])
            4'h0: begin acc <= {4'd0, mem_rdata[27:0]}; st <= 2'd0; end
            4'h1: begin acc <= acc + {4'd0, mem_rdata[27:0]}; st <= 2'd0; end
            4'h2: begin mem_valid <= 1'b1; mem_addr <= {4'd0, mem_rdata[27:0]}; mem_wdata <= acc; mem_wstrb <= 4'hf; st <= 2'd2; end
            4'h3: begin mem_valid <= 1'b1; mem_addr <= {4'd0, mem_rdata[27:0]}; mem_wstrb <= 4'd0; st <= 2'd2; end
            4'h4: begin if (acc != 32'd0) pc <= {4'd0, mem_rdata[27:0]}; st <= 2'd0; end
            4'h5: begin acc <= acc - 32'd1; st <= 2'd0; end
            default: st <= 2'd0;
          endcase
        end
        2'd2: if (mem_ready) begin
          mem_valid <= 1'b0; mem_wstrb <= 4'd0;
          if (ir[31:28] == 4'h3) acc <= mem_rdata;
          st <= 2'd0;
        end
        default: st <= 2'd0;
      endcase
    end
  end
endmodule
EOF
sed -e 's/module busm(/module busm_mealy(/' -e 's/output \[31:0\] acc_o, output \[31:0\] pc_o);/output [31:0] acc_o, output [31:0] pc_o, output rdy_o);\n  assign rdy_o = mem_ready;/' \
  "$OUT/busm.v" > "$OUT/busm_mealy.v"
sed -e 's/module busm(/module busm_proto(/' \
  -e "s/        2'd2: if (mem_ready) begin/        2'd2: if (!mem_ready) mem_addr <= mem_addr + 32'd4; else begin/" \
  "$OUT/busm.v" > "$OUT/busm_proto.v"
sed -e 's/module busm(/module busm_we(/' -e 's/output \[31:0\] acc_o, output \[31:0\] pc_o);/output [31:0] acc_o, output [31:0] pc_o, output mem_we);\n  assign mem_we = |mem_wstrb;/' \
  "$OUT/busm.v" > "$OUT/busm_we.v"
grep -q 'rdy_o = mem_ready' "$OUT/busm_mealy.v" && grep -q 'mem_addr + 32.d4; else' "$OUT/busm_proto.v" \
  && grep -q 'assign mem_we = |mem_wstrb;' "$OUT/busm_we.v" || { echo "FAIL: the fixture variants were not derived"; exit 1; }
cat > "$OUT/seqm.v" <<'EOF'
module seqm(input clk, input we, input [3:0] wa, input [7:0] wd, output [7:0] q, output [3:0] pc_o);
  reg [3:0] pc = 4'd0;
  reg [7:0] m [0:11];
  always @(posedge clk) begin
    pc <= (pc == 4'd11) ? 4'd0 : pc + 4'd1;
    if (we) m[wa] <= wd;
  end
  assign q = m[pc];
  assign pc_o = pc;
endmodule
EOF
sed -e 's/module seqm(/module seqm_init(/' -e 's|  reg \[7:0\] m \[0:11\];|  reg [7:0] m [0:11];\n  initial $readmemh("prog8.hex", m);|' \
  "$OUT/seqm.v" > "$OUT/seqm_init.v"

python3 -I - "$OUT" <<'EOF'
import struct, sys
out = sys.argv[1]
def ins(op, imm): return (op << 28) | imm
CON, EXIT, SIG = 0x0F000000, 0x0F000004, 0x0F000008
def prog(words): return b''.join(struct.pack('<I', w) for w in words)
main = [ins(0,0x41), ins(2,CON), ins(0,3), ins(2,0x100),
        ins(0,0x42), ins(2,CON), ins(3,0x100), ins(5,0), ins(2,0x100), ins(4,0x10),
        ins(0,0x2A), ins(2,SIG), ins(0,0), ins(2,EXIT)]
data = prog(main)
open(f'{out}/prog.bin', 'wb').write(data)
open(f'{out}/prog.hex', 'w').write('// the same program as $readmemh words\n' +
                                   '\n'.join('%08x' % w for w in main) + '\n')
ehdr = struct.pack('<4sBBBBB7sHHIIIIIHHHHHH', b'\x7fELF', 1, 1, 1, 0, 0, b'\0'*7,
                   2, 243, 1, 0, 52, 0, 0, 52, 32, 1, 0, 0, 0)
phdr = struct.pack('<IIIIIIII', 1, 84, 0, 0, len(data), len(data) + 64, 5, 4)
open(f'{out}/prog.elf', 'wb').write(ehdr + phdr + data)
# the same program as 16-bit $readmemh words, low half first (cert_run word:2)
open(f'{out}/prog16.hex', 'w').write('\n'.join('%04x\n%04x' % (w & 0xffff, w >> 16) for w in main) + '\n')
# the same ELF with p_vaddr 0x80000000 (p_paddr stays 0)
phdr_va = struct.pack('<IIIIIIII', 1, 84, 0x80000000, 0, len(data), len(data) + 64, 5, 4)
open(f'{out}/prog_va.elf', 'wb').write(ehdr + phdr_va + data)
# a store to an address no region or device names; exit code 7
open(f'{out}/buserr.bin', 'wb').write(prog([ins(0,1), ins(2,0x0E000000), ins(0,0), ins(2,EXIT)]))
open(f'{out}/exit7.bin', 'wb').write(prog([ins(0,7), ins(2,EXIT)]))
p8 = [0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77, 0x88, 0x99, 0xaa, 0xbb, 0xcc]
open(f'{out}/prog8.hex', 'w').write(' '.join('%02x' % v for v in p8) + '\n')
open(f'{out}/prog8.bin', 'wb').write(bytes(p8))
open(f'{out}/prog8_long.hex', 'w').write(' '.join('%02x' % v for v in p8 + [0xdd]) + '\n')
EOF

for d in busm busm_mealy busm_proto busm_we seqm seqm_init; do
  (cd "$OUT" && "$LHD" compile "$d.v" --reader slang --top "$d" --emit-dir "lg:${d}_lg" --workdir "${d}_cw" \
     > "$d.compile.log" 2>&1) || { tail -5 "$OUT/$d.compile.log"; echo "FAIL: compile $d"; exit 1; }
  (cd "$OUT" && "$LHD" compile "lg:${d}_lg" --top "$d" --workdir "${d}_lw" --emit-dir "lean:${d}_lean" \
     --set formal.lean.mode=verified_compiler > "$d.lean.log" 2>&1) \
    || { grep -o '"message":"[^"]*' "$OUT/$d.lean.log" | head -3; echo "FAIL: certificate $d"; exit 1; }
done
B="$OUT/busm_lean/busm.dcert"

cat > "$OUT/busm.bind" <<'EOF'
bind v1
# the reset is low for 4 cycles
reset resetn 0 4
bus m valid=mem_valid addr=mem_addr wdata=mem_wdata wstrb=mem_wstrb instr=mem_instr ready=mem_ready rdata=mem_rdata
ram 0x0 0x1000
console 0x0F000000
exit 0x0F000004
word 0x0F000008 sig
EOF
bindv() { # <name> <sed expression>: a variant of busm.bind
  sed -e "$2" "$OUT/busm.bind" > "$OUT/$1.bind"
}
bindv lat3 's/^bus m \(.*\)$/bus m \1 latency=fixed:3/'
bindv latr 's/^bus m \(.*\)$/bus m \1 latency=random:7:5/'
bindv lat2 's/^bus m \(.*\)$/bus m \1 latency=fixed:2/'
bindv rom 's/^ram 0x0 0x1000$/rom 0x0 0x1000/'
bindv brk '$a break 0x10'
bindv wat '$a watch 0x100'
bindv stp '$a stop-output pc_o 0x10'

N=0
drv() { # <native name> <source> args... -> RC, LOG
  local name=$1 src=$2; shift 2
  LOG="$OUT/run_$(( ++N )).log"
  if [[ -n "$CK_NAT" ]]; then
    "$CK_NAT/$name" "$@" > "$LOG" 2>&1 && RC=0 || RC=$?
  else
    (cd "$ROOT/formal/lean" && LEAN_PATH="$PWD/.olean-dev" lean --run "$src" "$@") > "$LOG" 2>&1 && RC=0 || RC=$?
  fi
}
run() { drv cert_run "$ROOT/pass/lean/tools/sim/cert_run.lean" "$@"; }
ct() { drv cert_trace "$ROOT/formal/lean/Futamura_Projection_Scripts/cert_trace.lean" "$@"; }
expect() { # <exit code> <status> args... (cert_run)
  local want=$1 st=$2; shift 2
  run "$@"
  if [[ "$RC" != "$want" ]] || ! grep -qx "RESULT: $st" "$LOG"; then
    cat "$LOG"; echo "FAIL: cert_run $* -- expected exit $want and RESULT: $st, got exit $RC"; exit 1
  fi
}
has() { grep -qx -- "$1" "$LOG" || { cat "$LOG"; echo "FAIL: the run lacks the line '$1'"; exit 1; }; }
summary() { grep -E '^(status|cycles|exit_code|console|word) ' "$LOG"; }

# load: ELF, bin, hex
expect 0 exit "$B" bind:"$OUT/busm.bind" load:"$OUT/prog.elf" trace:"$OUT/t_elf" vcd:"$OUT/busm.vcd" max:2000
has "console ABBB"; has "word sig 2a"; has "exit_code 0"
summary > "$OUT/elf.summary"
CYC=$(grep -o '^cycles [0-9]*' "$LOG" | cut -d' ' -f2)
expect 0 exit "$B" bind:"$OUT/busm.bind" load:"$OUT/prog.bin@0" trace:"$OUT/t_bin" max:2000
summary | cmp -s - "$OUT/elf.summary" || { cat "$LOG"; echo "FAIL: bin run differs from elf run"; exit 1; }
expect 0 exit "$B" bind:"$OUT/busm.bind" load:"$OUT/prog.hex" trace:"$OUT/t_hex" max:2000
summary | cmp -s - "$OUT/elf.summary" || { cat "$LOG"; echo "FAIL: hex run differs from elf run"; exit 1; }
for t in t_bin t_hex; do
  cmp -s "$OUT/t_elf/steps.trace" "$OUT/$t/steps.trace" || { echo "FAIL: $t steps.trace differs"; exit 1; }
done

# latency
for b in lat3 latr; do
  expect 0 exit "$B" bind:"$OUT/$b.bind" load:"$OUT/prog.elf" trace:"$OUT/t_$b" max:5000
  has "console ABBB"; has "word sig 2a"; has "exit_code 0"
  grep -q "^cycles $CYC\$" "$LOG" && { cat "$LOG"; echo "FAIL: $b took as many cycles as latency zero"; exit 1; }
done

# replay: the recorded inputs drive cert_trace open-loop to the same outputs
for rt in ir vc; do
  ct "$B" "$CYC" "$OUT/t_elf/inputs.stim" route:$rt
  [[ $RC == 0 ]] && cmp -s "$LOG" "$OUT/t_elf/steps.trace" \
    || { diff "$LOG" "$OUT/t_elf/steps.trace" | head; echo "FAIL: replay of inputs.stim on $rt"; exit 1; }
done
expect 0 exit "$B" bind:"$OUT/latr.bind" load:"$OUT/prog.elf" trace:"$OUT/t_latr" max:5000
CYCR=$(grep -o '^cycles [0-9]*' "$LOG" | cut -d' ' -f2)
ct "$B" "$CYCR" "$OUT/t_latr/inputs.stim"
cmp -s "$LOG" "$OUT/t_latr/steps.trace" || { echo "FAIL: replay of the random-latency run"; exit 1; }

# routes and lockstep
for rt in vc ref fp; do
  expect 0 exit "$B" bind:"$OUT/busm.bind" load:"$OUT/prog.elf" route:$rt trace:"$OUT/t_$rt" max:2000
  cmp -s "$OUT/t_elf/steps.trace" "$OUT/t_$rt/steps.trace" || { echo "FAIL: route:$rt steps.trace"; exit 1; }
done
expect 0 exit "$B" bind:"$OUT/busm.bind" load:"$OUT/prog.elf" route:fp opt:off trace:"$OUT/t_fp_off" max:2000
cmp -s "$OUT/t_elf/steps.trace" "$OUT/t_fp_off/steps.trace" || { echo "FAIL: route:fp opt:off steps.trace"; exit 1; }
expect 0 exit "$B" bind:"$OUT/busm.bind" load:"$OUT/prog.elf" lockstep:vc max:2000
expect 0 exit "$B" bind:"$OUT/busm.bind" load:"$OUT/prog.elf" route:fp lockstep:ir max:2000

# RS-10 the trace's console.txt and bus.trace: the console, the fetch of word 0 (`ins(0, 0x41)`),
# the 4 console writes, the same transfers on every route
printf 'ABBB' | cmp -s - "$OUT/t_elf/console.txt" || { od -c "$OUT/t_elf/console.txt"; echo "FAIL: console.txt"; exit 1; }
[[ $(grep -cE '^[0-9]+ [0-9]+ W f000000 ' "$OUT/t_elf/bus.trace") == 4 ]] \
  || { grep ' f000000 ' "$OUT/t_elf/bus.trace"; echo "FAIL: bus.trace: 4 console writes expected"; exit 1; }
head -1 "$OUT/t_elf/bus.trace" | grep -qE '^[0-9]+ [0-9]+ I 0 41 0$' || { head -3 "$OUT/t_elf/bus.trace"; echo "FAIL: bus.trace: the first fetch"; exit 1; }
for rt in vc ref fp; do
  cmp -s "$OUT/t_elf/bus.trace" "$OUT/t_$rt/bus.trace" && cmp -s "$OUT/t_elf/console.txt" "$OUT/t_$rt/console.txt" \
    || { echo "FAIL: route:$rt bus.trace or console.txt"; exit 1; }
done
# control: latency moves the cycles of the transfers, not the transfers
cmp -s <(cut -d' ' -f3- "$OUT/t_lat3/bus.trace") <(cut -d' ' -f3- "$OUT/t_elf/bus.trace") \
  && ! cmp -s "$OUT/t_lat3/bus.trace" "$OUT/t_elf/bus.trace" || { echo "FAIL: bus.trace under latency fixed:3"; exit 1; }
echo "ok: RS-10 console.txt and bus.trace (fetch of word 0, 4 console writes, the same on vc, ref, fp; latency moves only the cycles)"

# moore: busm is Moore; each cycle peeks once and steps once, on every route, with moore:off's traces
num() { grep -o "^$1 [0-9]*" "$LOG" | cut -d' ' -f2; }
for ro in "route:ir" "route:ir ir:raw" "route:vc" "route:vc inc:off" "route:ref" "route:fp" "route:fp loop:full"; do
  tag=${ro// /_}; tag=${tag//:/_}
  # shellcheck disable=SC2086
  expect 0 exit "$B" bind:"$OUT/busm.bind" load:"$OUT/prog.elf" $ro trace:"$OUT/t_m_$tag" ckpt-out:"$OUT/m_$tag.ckpt" max:2000
  if [[ $ro == *inc:off ]]; then has "moore: yes (no mealy check; route vc has no peek here, so it steps on the guess)"
  else has "moore: yes (the outputs are evaluated once per cycle)"; fi
  cyc=$(num cycles); app=$(num applied)
  if [[ $ro == *inc:off ]]; then
    # no peek: the guess's step, and one more on a cycle where a request completed
    peeks=$(grep -o '^evaluations peeks [0-9]* steps [0-9]*' "$LOG" | cut -d' ' -f3)
    steps=$(grep -o '^evaluations peeks [0-9]* steps [0-9]*' "$LOG" | cut -d' ' -f5)
    [[ $peeks == 0 && $steps -gt $app ]] || { cat "$LOG"; echo "FAIL: moore $ro: evaluations"; exit 1; }
  else
    has "evaluations peeks $cyc steps $app"
  fi
  # shellcheck disable=SC2086
  expect 0 exit "$B" bind:"$OUT/busm.bind" load:"$OUT/prog.elf" $ro moore:off trace:"$OUT/t_mo_$tag" ckpt-out:"$OUT/mo_$tag.ckpt" max:2000
  has "moore: off (moore:off)"
  ev=$(grep -o '^evaluations peeks [0-9]* steps [0-9]*' "$LOG")
  # control: the Mealy loop evaluates the outputs again on a cycle where a request completed
  [[ $(echo "$ev" | cut -d' ' -f3) -gt $cyc || $(echo "$ev" | cut -d' ' -f5) -gt $app ]] \
    || { cat "$LOG"; echo "FAIL: moore:off $ro: no second evaluation ($ev)"; exit 1; }
  for f in steps.trace inputs.stim bus.trace console.txt; do
    cmp -s "$OUT/t_m_$tag/$f" "$OUT/t_mo_$tag/$f" || { echo "FAIL: moore $ro: $f differs from moore:off's"; exit 1; }
  done
  cmp -s "$OUT/m_$tag.ckpt" "$OUT/mo_$tag.ckpt" || { echo "FAIL: moore $ro: final checkpoint differs from moore:off's"; exit 1; }
  cmp -s "$OUT/t_elf/steps.trace" "$OUT/t_m_$tag/steps.trace" || { echo "FAIL: moore $ro: steps.trace differs from ir's"; exit 1; }
done
# busm_mealy: the check refuses it (an output is mem_ready), and the loop stops with mealy
for rt in ir vc fp; do
  expect 1 mealy "$OUT/busm_mealy_lean/busm_mealy.dcert" bind:"$OUT/busm.bind" load:"$OUT/prog.elf" route:$rt max:2000
  has "moore: no (output rdy_o reads an input in the same cycle)"
done
echo "ok: moore busm: one peek and one step per cycle on 7 route modes, traces and checkpoints equal moore:off's; busm_mealy refused, stops with mealy"

# RS-11 image placement: 16-bit $readmemh words (word:2), an ELF placed at p_paddr, and vaddr
expect 0 exit "$B" bind:"$OUT/busm.bind" load:"$OUT/prog16.hex" word:2 max:2000
summary | cmp -s - "$OUT/elf.summary" || { cat "$LOG"; echo "FAIL: 16-bit hex (word:2) run differs from the elf run"; exit 1; }
expect 0 exit "$B" bind:"$OUT/busm.bind" load:"$OUT/prog_va.elf" max:2000
summary | cmp -s - "$OUT/elf.summary" || { cat "$LOG"; echo "FAIL: the elf with p_vaddr 0x80000000 is not placed at p_paddr"; exit 1; }
run "$B" bind:"$OUT/busm.bind" load:"$OUT/prog_va.elf" vaddr max:2000
[[ $RC == 3 ]] && grep -q 'image byte at 0x80000000 is outside every ram/rom region' "$LOG" \
  || { cat "$LOG"; echo "FAIL: vaddr: the image must land outside every region"; exit 1; }
# control: the 16-bit words read as 4-byte words are another program
run "$B" bind:"$OUT/busm.bind" load:"$OUT/prog16.hex" max:2000
grep -qx "console ABBB" "$LOG" && { cat "$LOG"; echo "FAIL: 16-bit hex without word:2 printed the console"; exit 1; }
echo "ok: RS-11 word:2 and an ELF with another p_vaddr run as the ELF; vaddr refused; control without word:2"

# checkpoint and resume, the host in the ext section
expect 0 exit "$B" bind:"$OUT/lat2.bind" load:"$OUT/prog.elf" trace:"$OUT/t_full" ckpt-at:30:"$OUT/c30.ckpt" ckpt-out:"$OUT/cend.ckpt" max:5000
summary > "$OUT/full.summary"
grep -q '^ext [0-9]* cert_run host v1 ' "$OUT/c30.ckpt" || { echo "FAIL: no host section in the checkpoint"; exit 1; }
expect 0 exit "$B" bind:"$OUT/lat2.bind" ckpt-in:"$OUT/c30.ckpt" trace:"$OUT/t_res" ckpt-out:"$OUT/cres.ckpt" max:5000
summary | cmp -s - "$OUT/full.summary" || { cat "$LOG"; echo "FAIL: the resumed run ends elsewhere"; exit 1; }
cmp -s <(sed -n '31,$p' "$OUT/t_full/steps.trace") "$OUT/t_res/steps.trace" || { echo "FAIL: resumed steps.trace"; exit 1; }
cmp -s "$OUT/cend.ckpt" "$OUT/cres.ckpt" || { echo "FAIL: the resumed run's final checkpoint differs"; exit 1; }
# route:fp: the same checkpoints as ir (its state agrees with ir's below every depth), and it
# resumes ir's checkpoint to the same end
expect 0 exit "$B" bind:"$OUT/lat2.bind" load:"$OUT/prog.elf" route:fp trace:"$OUT/t_fpfull" ckpt-at:30:"$OUT/c30fp.ckpt" ckpt-out:"$OUT/cendfp.ckpt" max:5000
summary | cmp -s - "$OUT/full.summary" || { cat "$LOG"; echo "FAIL: route:fp ends elsewhere"; exit 1; }
cmp -s "$OUT/t_full/steps.trace" "$OUT/t_fpfull/steps.trace" || { echo "FAIL: route:fp steps.trace (lat2)"; exit 1; }
cmp -s "$OUT/c30.ckpt" "$OUT/c30fp.ckpt" && cmp -s "$OUT/cend.ckpt" "$OUT/cendfp.ckpt" \
  || { echo "FAIL: route:fp checkpoints differ from ir's"; exit 1; }
expect 0 exit "$B" bind:"$OUT/lat2.bind" ckpt-in:"$OUT/c30.ckpt" route:fp trace:"$OUT/t_resfp" ckpt-out:"$OUT/cresfp.ckpt" max:5000
cmp -s "$OUT/t_res/steps.trace" "$OUT/t_resfp/steps.trace" && cmp -s "$OUT/cend.ckpt" "$OUT/cresfp.ckpt" \
  || { echo "FAIL: route:fp resumed from ir's checkpoint differs"; exit 1; }

# compaction (compact:<K>) changes no output: the same steps.trace, summary and final checkpoint
for k in 1 7; do
  expect 0 exit "$B" bind:"$OUT/lat2.bind" load:"$OUT/prog.elf" trace:"$OUT/t_c$k" ckpt-out:"$OUT/cc$k.ckpt" max:5000 compact:$k
  grep -q "^compactions [1-9][0-9]* (every $k cycles)$" "$LOG" || { cat "$LOG"; echo "FAIL: compact:$k made no compaction"; exit 1; }
  summary | cmp -s - "$OUT/full.summary" || { cat "$LOG"; echo "FAIL: compact:$k ends elsewhere"; exit 1; }
  cmp -s "$OUT/t_full/steps.trace" "$OUT/t_c$k/steps.trace" || { echo "FAIL: compact:$k steps.trace"; exit 1; }
  cmp -s "$OUT/cend.ckpt" "$OUT/cc$k.ckpt" || { echo "FAIL: compact:$k final checkpoint"; exit 1; }
done
# writes to the design's own memory every few cycles (seqm), on ir, vc and fp, with and without compaction
python3 -I - "$OUT/seqm_lean/seqm_io.json" "$OUT/seqw.stim" <<'PY'
import json, random, sys
ins = {i['name']: i for i in json.load(open(sys.argv[1]))['inputs']}
r = random.Random(7)
lines = ['stim v1']
for k in range(80):
    we = 1 if r.random() < 0.4 else 0
    for n, v in (('we', we), ('wa', r.randrange(12)), ('wd', r.randrange(256))):
        lines.append(f"at {k} in {ins[n]['ordinal']} {ins[n]['width']} {v}")
open(sys.argv[2], 'w').write('\n'.join(lines) + '\n')
PY
for rt in ir vc fp; do
  run "$OUT/seqm_lean/seqm.dcert" stim:"$OUT/seqw.stim" route:$rt trace:"$OUT/t_sw_$rt" ckpt-out:"$OUT/sw_$rt.ckpt" max:80
  [[ $RC == 0 ]] || { cat "$LOG"; echo "FAIL: seqm writes, $rt"; exit 1; }
  run "$OUT/seqm_lean/seqm.dcert" stim:"$OUT/seqw.stim" route:$rt trace:"$OUT/t_swc_$rt" ckpt-out:"$OUT/swc_$rt.ckpt" max:80 compact:3
  [[ $RC == 0 ]] && has "compactions 26 (every 3 cycles)" || { cat "$LOG"; echo "FAIL: seqm writes, $rt, compact:3"; exit 1; }
  cmp -s "$OUT/t_sw_$rt/steps.trace" "$OUT/t_swc_$rt/steps.trace" || { echo "FAIL: seqm compact:3 steps.trace ($rt)"; exit 1; }
  cmp -s "$OUT/sw_$rt.ckpt" "$OUT/swc_$rt.ckpt" || { echo "FAIL: seqm compact:3 final checkpoint ($rt)"; exit 1; }
done
cmp -s "$OUT/t_sw_ir/steps.trace" "$OUT/t_sw_vc/steps.trace" || { echo "FAIL: seqm writes, ir and vc differ"; exit 1; }
cmp -s "$OUT/t_sw_ir/steps.trace" "$OUT/t_sw_fp/steps.trace" && cmp -s "$OUT/sw_ir.ckpt" "$OUT/sw_fp.ckpt" \
  || { echo "FAIL: seqm writes, ir and fp differ (trace or final checkpoint)"; exit 1; }
[[ $(cut -d' ' -f3 "$OUT/t_sw_ir/steps.trace" | sort -u | wc -l) -gt 3 ]] || { echo "FAIL: seqm writes reach no output"; exit 1; }
# cert_trace compact:<K> (ir, vc incremental, vc inc:off): the same lines as without, and as cert_run's
for mode in "route:ir" "route:vc" "route:vc inc:off"; do
  ct "$OUT/seqm_lean/seqm.dcert" 80 "$OUT/seqw.stim" $mode
  grep '^STEP' "$LOG" > "$OUT/ct_plain.txt"
  ct "$OUT/seqm_lean/seqm.dcert" 80 "$OUT/seqw.stim" $mode compact:3
  [[ $RC == 0 ]] && has "compactions 26 (every 3 cycles)" || { cat "$LOG"; echo "FAIL: cert_trace $mode compact:3"; exit 1; }
  cmp -s "$OUT/ct_plain.txt" <(grep '^STEP' "$LOG") || { echo "FAIL: cert_trace $mode compact:3 changed the trace"; exit 1; }
  cmp -s "$OUT/ct_plain.txt" "$OUT/t_sw_ir/steps.trace" || { echo "FAIL: cert_trace $mode differs from cert_run"; exit 1; }
done
# automatic compaction (the default past 256 cycles): 600 cycles of writes compact at 256 and
# 512 and print what compact:0 prints, on both drivers (cert_run: ir, vc and fp)
python3 -I - "$OUT/seqm_lean/seqm_io.json" "$OUT/seqw600.stim" <<'PY'
import json, random, sys
ins = {i['name']: i for i in json.load(open(sys.argv[1]))['inputs']}
r = random.Random(11)
lines = ['stim v1']
for k in range(600):
    we = 1 if r.random() < 0.4 else 0
    for n, v in (('we', we), ('wa', r.randrange(12)), ('wd', r.randrange(256))):
        lines.append(f"at {k} in {ins[n]['ordinal']} {ins[n]['width']} {v}")
open(sys.argv[2], 'w').write('\n'.join(lines) + '\n')
PY
for rt in ir vc fp; do
  run "$OUT/seqm_lean/seqm.dcert" stim:"$OUT/seqw600.stim" route:$rt trace:"$OUT/t_sa_$rt" ckpt-out:"$OUT/sa_$rt.ckpt" max:600
  [[ $RC == 0 ]] && has "compactions 2 (every 256 cycles, automatic)" || { cat "$LOG"; echo "FAIL: seqm automatic compaction, $rt"; exit 1; }
  run "$OUT/seqm_lean/seqm.dcert" stim:"$OUT/seqw600.stim" route:$rt trace:"$OUT/t_s0_$rt" ckpt-out:"$OUT/s0_$rt.ckpt" max:600 compact:0
  [[ $RC == 0 ]] && ! grep -q '^compactions' "$LOG" || { cat "$LOG"; echo "FAIL: seqm compact:0 compacted, $rt"; exit 1; }
  cmp -s "$OUT/t_sa_$rt/steps.trace" "$OUT/t_s0_$rt/steps.trace" || { echo "FAIL: seqm automatic compaction steps.trace ($rt)"; exit 1; }
  cmp -s "$OUT/sa_$rt.ckpt" "$OUT/s0_$rt.ckpt" || { echo "FAIL: seqm automatic compaction final checkpoint ($rt)"; exit 1; }
done
for mode in "route:ir" "route:vc mem:fun"; do
  ct "$OUT/seqm_lean/seqm.dcert" 600 "$OUT/seqw600.stim" $mode
  [[ $RC == 0 ]] && has "compactions 2 (every 256 cycles, automatic)" || { cat "$LOG"; echo "FAIL: cert_trace $mode automatic compaction"; exit 1; }
  grep '^STEP' "$LOG" > "$OUT/ct_auto.txt"
  ct "$OUT/seqm_lean/seqm.dcert" 600 "$OUT/seqw600.stim" $mode compact:0
  [[ $RC == 0 ]] && ! grep -q '^compactions' "$LOG" || { cat "$LOG"; echo "FAIL: cert_trace $mode compact:0 compacted"; exit 1; }
  cmp -s "$OUT/ct_auto.txt" <(grep '^STEP' "$LOG") || { echo "FAIL: cert_trace $mode automatic compaction changed the trace"; exit 1; }
  cmp -s "$OUT/ct_auto.txt" "$OUT/t_sa_ir/steps.trace" || { echo "FAIL: cert_trace $mode differs from cert_run (600 cycles)"; exit 1; }
done
# route:vc keeps its memories as tables (ResidualFlat): no automatic compaction, the same lines;
# an explicit compact:3 still compacts, and the final checkpoint is the one compact:0 writes
ct "$OUT/seqm_lean/seqm.dcert" 600 "$OUT/seqw600.stim" route:vc ckpt-out:"$OUT/ctt.ckpt"
[[ $RC == 0 ]] && ! grep -q '^compactions' "$LOG" || { cat "$LOG"; echo "FAIL: cert_trace route:vc (tables) compacted"; exit 1; }
cmp -s "$OUT/t_sa_ir/steps.trace" <(grep '^STEP' "$LOG") || { echo "FAIL: cert_trace route:vc (tables) differs from cert_run (600 cycles)"; exit 1; }
ct "$OUT/seqm_lean/seqm.dcert" 600 "$OUT/seqw600.stim" route:vc compact:3 ckpt-out:"$OUT/ctt3.ckpt"
[[ $RC == 0 ]] && has "compactions 199 (every 3 cycles)" || { cat "$LOG"; echo "FAIL: cert_trace route:vc (tables) compact:3"; exit 1; }
cmp -s "$OUT/t_sa_ir/steps.trace" <(grep '^STEP' "$LOG") || { echo "FAIL: cert_trace route:vc (tables) compact:3 changed the trace"; exit 1; }
cmp -s "$OUT/ctt.ckpt" "$OUT/ctt3.ckpt" && cmp -s "$OUT/ctt.ckpt" "$OUT/sa_vc.ckpt" || { echo "FAIL: cert_trace route:vc (tables) final checkpoint"; exit 1; }

# stops
expect 0 limit "$B" bind:"$OUT/busm.bind" load:"$OUT/prog.elf" max:20
has "cycles 20"
expect 0 stop-output "$B" bind:"$OUT/stp.bind" load:"$OUT/prog.elf" max:2000
expect 0 stop-output "$B" bind:"$OUT/busm.bind" load:"$OUT/prog.elf" stop:mem_wstrb=15 max:2000
expect 0 breakpoint "$B" bind:"$OUT/brk.bind" load:"$OUT/prog.elf" max:2000
expect 0 watchpoint "$B" bind:"$OUT/wat.bind" load:"$OUT/prog.elf" max:2000
expect 1 bus-error "$B" bind:"$OUT/busm.bind" load:"$OUT/buserr.bin@0" max:2000
expect 1 rom-write "$B" bind:"$OUT/rom.bind" load:"$OUT/prog.elf" max:2000
expect 1 exit "$B" bind:"$OUT/busm.bind" load:"$OUT/exit7.bin@0" max:2000
has "exit_code 7"
sed 's/^bus m \(.*\)$/bus m \1 latency=fixed:2/' "$OUT/busm.bind" > "$OUT/proto.bind"
expect 1 protocol "$OUT/busm_proto_lean/busm_proto.dcert" bind:"$OUT/proto.bind" load:"$OUT/prog.elf" max:2000
expect 1 mealy "$OUT/busm_mealy_lean/busm_mealy.dcert" bind:"$OUT/busm.bind" load:"$OUT/prog.elf" max:2000
# usage and refusals
run "$B" bind:"$OUT/busm.bind" frob
[[ $RC == 2 ]] || { cat "$LOG"; echo "FAIL: an unknown option"; exit 1; }
printf 'bind v1\nbus m valid=nosuch addr=mem_addr ready=mem_ready rdata=mem_rdata\n' > "$OUT/bad.bind"
run "$B" bind:"$OUT/bad.bind"
[[ $RC == 2 ]] && grep -q 'no output `nosuch`' "$LOG" || { cat "$LOG"; echo "FAIL: a bind file naming no port"; exit 1; }
# RS-09 the refusals (each has its accepted twin above: the resume from c30.ckpt, load:, ckpt-at)
want() { # <exit code> <fixed text> <what>
  if [[ "$RC" != "$1" ]] || ! grep -qF -- "$2" "$LOG"; then
    cat "$LOG"; echo "FAIL: $3 -- expected exit $1 and '$2', got exit $RC"; exit 1
  fi
}
run "$OUT/seqm_lean/seqm.dcert" ckpt-in:"$OUT/c30.ckpt"
want 3 "does not match the certificate's" "cert_run from another design's checkpoint"
grep -qx "RESULT: refused" "$LOG" || { cat "$LOG"; echo "FAIL: another design's checkpoint: RESULT"; exit 1; }
bindv two 's/^ram 0x0 0x1000$/ram 0x0 0x1000\nram 0x2000 0x100/'
run "$B" bind:"$OUT/two.bind" ckpt-in:"$OUT/c30.ckpt"
want 3 "does not fit the bind file" "cert_run: a host section for another bind file"
run "$B" bind:"$OUT/busm.bind" load:"$OUT/prog.elf" ckpt-at:50:"$OUT/x.ckpt" max:10
want 2 "outside this run" "cert_run ckpt-at outside the run"
run "$B" load:"$OUT/prog.elf"
want 2 "no host memory" "cert_run load: without a bind file"
head -c 20 "$OUT/prog.elf" > "$OUT/short.elf"
run "$B" bind:"$OUT/busm.bind" load:"$OUT/short.elf"
want 3 "elf: truncated header" "cert_run on a truncated ELF"
run "$OUT/prog.bin"
want 3 "RESULT: refused" "cert_run on a file that is not a certificate"
echo "ok: RS-09 cert_run refusals: checkpoint of another design, host section, ckpt-at, no host memory, truncated ELF, not a certificate"

# RS-12 bind `const` inputs and a bus with `we=`
python3 -I - "$OUT/seqm_lean/seqm_io.json" "$OUT" <<'PY'
import json, sys
ins = {i['name']: i for i in json.load(open(sys.argv[1]))['inputs']}
for tag, wd in (('', 0x5a), ('_b', 0x5b)):
    vals = (('we', 1), ('wa', 3), ('wd', wd))
    open(f'{sys.argv[2]}/cconst{tag}.bind', 'w').write('bind v1\n' + ''.join(f'const {n} {v}\n' for n, v in vals))
    open(f'{sys.argv[2]}/cconst{tag}.stim', 'w').write('stim v1\n' + ''.join(
        f"in {ins[n]['ordinal']} {ins[n]['width']} {v}\n" for n, v in vals))
PY
for t in "" _b; do
  run "$OUT/seqm_lean/seqm.dcert" bind:"$OUT/cconst$t.bind" trace:"$OUT/t_const$t" max:30
  [[ $RC == 0 ]] || { cat "$LOG"; echo "FAIL: cert_run with const inputs ($t)"; exit 1; }
  ct "$OUT/seqm_lean/seqm.dcert" 30 "$OUT/cconst$t.stim"
  [[ $RC == 0 ]] && cmp -s <(grep '^STEP' "$LOG") "$OUT/t_const$t/steps.trace" \
    || { diff <(grep '^STEP' "$LOG") "$OUT/t_const$t/steps.trace" | head; echo "FAIL: const inputs ($t) differ from the stim file's"; exit 1; }
done
cmp -s "$OUT/t_const/steps.trace" "$OUT/t_const_b/steps.trace" && { echo "FAIL: const wd 0x5b printed the 0x5a run's lines"; exit 1; }
sed 's/wstrb=mem_wstrb/we=mem_we/' "$OUT/busm.bind" > "$OUT/we.bind"
grep -q ' we=mem_we ' "$OUT/we.bind" || { echo "FAIL: we.bind was not derived"; exit 1; }
expect 0 exit "$OUT/busm_we_lean/busm_we.dcert" bind:"$OUT/we.bind" load:"$OUT/prog.elf" max:2000
has "console ABBB"; has "word sig 2a"; has "exit_code 0"
echo "ok: RS-12 const inputs equal a stim file's in lines (control: another constant, other lines); a bus with we= runs the program"

# a program in the design's own memory
run "$OUT/seqm_init_lean/seqm_init.dcert" trace:"$OUT/t_init" max:30
[[ $RC == 0 ]] || { cat "$LOG"; echo "FAIL: seqm_init"; exit 1; }
for l in "prog8.hex:mem0" "prog8.bin@0:mem0"; do
  run "$OUT/seqm_lean/seqm.dcert" load:"$OUT/$l" trace:"$OUT/t_mem" max:30
  [[ $RC == 0 ]] && grep -q '^loaded .*: 12 words into memory 0' "$LOG" || { cat "$LOG"; echo "FAIL: seqm load:$l"; exit 1; }
  cmp -s "$OUT/t_init/steps.trace" "$OUT/t_mem/steps.trace" \
    || { diff "$OUT/t_init/steps.trace" "$OUT/t_mem/steps.trace" | head; echo "FAIL: load:$l differs from \$readmemh"; exit 1; }
done
grep -q '^STEP 3 3 68$' "$OUT/t_mem/steps.trace" || { head -5 "$OUT/t_mem/steps.trace"; echo "FAIL: seqm reads"; exit 1; }
run "$OUT/seqm_lean/seqm.dcert" load:"$OUT/prog8_long.hex:mem0" max:5
[[ $RC == 3 ]] && grep -q "past memory 0's depth 12" "$LOG" || { cat "$LOG"; echo "FAIL: a word past depth was loaded"; exit 1; }

# vcd: lhd sim's layout (sim/formats/vcd.md), sampled after the edge. busm's outputs read no input
# in the same cycle (Moore), so its outputs at #10k are STEP k+1's; a flop by its `sim` name (pc) is
# pc_o; the inputs are the cycle's (inputs.stim); one #10k and one #10k+5 per applied cycle
python3 -I - "$OUT/busm.vcd" "$OUT/t_elf" "$OUT/busm_lean/busm_io.json" <<'PY' || { head -30 "$OUT/busm.vcd"; echo "FAIL: vcd"; exit 1; }
import json, sys
vcd, tdir, io = open(sys.argv[1]).read().split("\n"), sys.argv[2], json.load(open(sys.argv[3]))
head = vcd[:5]
assert head == ["$date cert_run $end", "$version cert_run ir $end", "$timescale 1ns $end",
                "$scope module top $end", "$var wire 1 ! clk $end"], head
names, seen, scope, i = {}, {}, [], 0
while vcd[i] != "$enddefinitions $end":
    f = vcd[i].split()
    if f[0] == "$scope": scope.append(f[2])
    elif f[0] == "$upscope": scope.pop()
    elif f[0] == "$var":
        n = ".".join(scope[1:] + [f[4].split("[")[0]])
        seen[n] = seen.get(n, 0) + 1
        names[n if seen[n] == 1 else f"{n}@{seen[n]}"] = (f[3], int(f[2]), f[4])
    i += 1
# an output register is both an output and a flop of one name: mem_valid, then mem_valid@2
assert names["mem_rdata"][1:] == (32, "mem_rdata[31:0]") and names["mem_valid"][1:] == (1, "mem_valid"), names
assert "pc" in names and "mem_valid@2" in names and "clk" in names and "clk@2" not in names, names
byid = {v[0]: k for k, v in names.items()}
cur, at, t = {}, {}, None
for l in vcd[i + 1:] + ["#-1"]:
    if not l or l in ("$dumpvars", "$end"): continue
    if l[0] == "#":
        if t is not None and t % 10 == 0: at[t // 10] = dict(cur)
        t = int(l[1:]); continue
    v, ident = l[1:].split() if l[0] == "b" else (l[0], l[1:])
    cur[byid[ident]] = int(v, 2)
steps = [list(map(int, l.split()[2:])) for l in open(f"{tdir}/steps.trace")]
outs = [o["name"] for o in sorted(io["outputs"], key=lambda o: o["ordinal"])]
assert sorted(at) == list(range(len(steps))), (len(at), len(steps))
assert sum(l.startswith("#") for l in vcd) == 2 * len(steps)
stim = {}
for l in open(f"{tdir}/inputs.stim").read().split("\n")[1:]:
    if l: _, k, _, o, _, v = l.split(); stim[int(k), int(o)] = int(v)
ins = {p["name"]: p["ordinal"] for p in io["inputs"]}
for k in range(len(steps)):
    for n, o in ins.items():
        if n != "clk": assert at[k][n] == stim.get((k, o), 0), (k, n)
    if k + 1 < len(steps):
        for j, n in enumerate(outs): assert at[k][n] == steps[k + 1][j], (k, n, at[k][n], steps[k + 1][j])
        assert at[k]["pc"] == at[k]["pc_o"] and at[k]["mem_valid@2"] == at[k]["mem_valid"], k
print(f"ok: vcd ({len(steps)} cycles, {len(names)} variables, after the edge)")
PY

# RS-01 the engines `EngineSelector` builds, against ref (tests/engine_check.lean): every one of the
# 16 route and knob combinations, in 5 modes, on the 4 certificates, so exactly 320 runs, and no
# FAIL line (a route that is not built is one); busm, seqm and seqm_init are Moore, busm_mealy not
(cd "$ROOT/formal/lean" && LEAN_PATH="$PWD/.olean-dev" lean --run "$ROOT/pass/lean/tools/tests/engine_check.lean" 300 \
   "$B" "$OUT/busm_mealy_lean/busm_mealy.dcert" "$OUT/seqm_lean/seqm.dcert" "$OUT/seqm_init_lean/seqm_init.dcert") \
  > "$OUT/engine_check.log" 2>&1 && grep -qx 'PASS engine: 320 runs' "$OUT/engine_check.log" \
  && ! grep -q '^FAIL\|^note ' "$OUT/engine_check.log" \
  && [[ $(grep -c '^ok .*; Moore$' "$OUT/engine_check.log") == 3 ]] && ! grep -q '^ok .*busm_mealy.*; Moore$' "$OUT/engine_check.log" \
  || { tail -5 "$OUT/engine_check.log"; echo "FAIL: engine_check"; exit 1; }
# control: one certificate is 80 runs, which the exact count rejects (seqm_init, 100 cycles: on it
# engine_check's own all-clocks control fires, so the run passes and prints its count)
(cd "$ROOT/formal/lean" && LEAN_PATH="$PWD/.olean-dev" lean --run "$ROOT/pass/lean/tools/tests/engine_check.lean" 100 \
   "$OUT/seqm_init_lean/seqm_init.dcert") > "$OUT/engine_check_one.log" 2>&1 || true
grep -qx 'PASS engine: 80 runs' "$OUT/engine_check_one.log" && ! grep -qx 'PASS engine: 320 runs' "$OUT/engine_check_one.log" \
  || { tail -5 "$OUT/engine_check_one.log"; echo "FAIL: engine_check control (one certificate)"; exit 1; }
echo "ok: RS-01 $(tail -1 "$OUT/engine_check.log"); control: one certificate gives 80"

# RS-22 make_sim_launcher.py: its controls on seqm's certificate module, then the launcher it emits
LW="$OUT/launcher"
WORK="$LW" bash "$ROOT/pass/lean/Lgraph_IR_Semantics_Simulator/scripts/make_sim_launcher_controls.sh" \
  "$OUT/seqm_lean/seqm_Lgraph.lean" > "$OUT/launcher_controls.log" 2>&1 \
  && tail -1 "$OUT/launcher_controls.log" | grep -qx 'PASS: a launcher is emitted only when the cut boundary is found' \
  && ! grep -q '^SKIP\|MISS' "$OUT/launcher_controls.log" || { cat "$OUT/launcher_controls.log"; echo "FAIL: make_sim_launcher_controls"; exit 1; }
for c in no_boundary no_sims_lib no_cert; do
  grep -q "^ok: $c -> exit 1" "$OUT/launcher_controls.log" || { cat "$OUT/launcher_controls.log"; echo "FAIL: the launcher control $c did not refuse"; exit 1; }
done
LT="$LW/accepts/formal/lean"; mkdir -p "$LW/olean/Sims"
(cd "$ROOT/formal/lean" && LEAN_PATH="$PWD/.olean-dev" lean -R "$LT" -o "$LW/olean/Sims/seqm_Cert.olean" "$LT/Sims/seqm_Cert.lean") \
  > "$LW/cert.log" 2>&1 || { cat "$LW/cert.log"; echo "FAIL: the launcher's certificate module does not build"; exit 1; }
(cd "$ROOT/formal/lean" && LEAN_PATH="$LW/olean:$PWD/.olean-dev" lean --run "$LT/Sims/seqm_Main.lean" seqm --cycles 12) \
  > "$LW/run.log" 2>&1 || { cat "$LW/run.log"; echo "FAIL: the launcher does not run"; exit 1; }
printf 'stim v1\n' > "$OUT/empty.stim"
ct "$OUT/seqm_lean/seqm.dcert" 12 "$OUT/empty.stim"
[[ $RC == 0 ]] && cmp -s <(sed -n 's/^cycle \([0-9]*\) out /STEP \1 /p' "$LW/run.log") <(grep '^STEP' "$LOG") \
  || { diff <(sed -n 's/^cycle \([0-9]*\) out /STEP \1 /p' "$LW/run.log") <(grep '^STEP' "$LOG") | head; echo "FAIL: the launcher's lines differ from cert_trace's"; exit 1; }
[[ $(grep -c '^STEP' "$LOG") == 12 ]] || { echo "FAIL: cert_trace printed $(grep -c '^STEP' "$LOG") lines"; exit 1; }
echo "ok: RS-22 make_sim_launcher controls (no SKIP) on seqm, and its launcher prints cert_trace's 12 lines"

echo "PASS run_selftest: $N driver runs"
