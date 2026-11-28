#!/usr/bin/env bash
set -euo pipefail
# A memory with ONE clock and two write ports, in a module with TWO clocks, through the Lean
# routes.
#
# tolg gives a Pyrope reg array its clock on port 0's block only; a second per-entry write port
# has no clock pin of its own and commits on the memory's clock, as cgen and pass/lec read the
# cell. pass.lean used to give such a port the IMPLICIT clock. With one clock in the module the
# design-wide join folded it back, but with two it did not, and:
#   wa2w  a whole-array memory (a bulk clear between the two writes, read whole) was refused:
#         "ports commit on more than one clock domain";
#   pl2w  a per-entry memory was exported with three clocks and a commit table, its second write
#         committing only when an implicit clock no input drives fired.
# Both designs also hold a flop on the other clock, so the two clocks matter.
#
# Checks, per design:
#   export   two clocks, neither implicit; the memory's DCERT4 record is on clk_b's ordinal with
#            no commit table, and so is the Lean literal's MemoryDesc.
#   routes   cert_trace route:ir, route:vc, route:ref and route:fp each equal iverilog on lhd's
#            own cgen Verilog at every step, under a seeded schedule where each clock fires on
#            its own (both, one or none on a step) and with every clock on every step.
#   legacy   the legacy model (`formal.lean.emit_cert=false`, make_legacy_sim.py --trace) equals
#            iverilog under the same schedule.
# Controls (each must differ from iverilog):
#   the two schedules give different traces;
#   the certificate with the memory moved to clk_a's ordinal.
#
# The Lean toolchain pin lives in formal/lean; lean runs from there. Needs .olean-dev
# (formal/lean/.build-proj.sh); no lake build.

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT="$(cd "$SCRIPT_DIR/../../../../.." && pwd)"
OUT="${OUT:-$ROOT/generated/master_port/shared_clock_mem_oracle}"
LHD="${LHD:-$ROOT/bazel-bin/lhd/lhd}"
STEPS="${STEPS:-80}"
[[ -x "$LHD" ]] || { echo "build //lhd:lhd first" >&2; exit 2; }
command -v iverilog > /dev/null && command -v vvp > /dev/null || { echo "iverilog/vvp not on PATH" >&2; exit 2; }
rm -rf -- "$OUT"
mkdir -p "$OUT"
LP="$ROOT/formal/lean/.olean-dev"
for m in HDLProof/Run/Trace LeanSemanticPrimitives/Projection/CertLoadAny; do
  [[ -s "$LP/$m.olean" ]] || { echo "FAIL: $LP has no $m.olean; build it first: (cd formal/lean && bash .build-proj.sh)"; exit 2; }
done

cat > "$OUT/wa2w.prp" <<'EOF'
pub mod wa2w(clk_a:Clock, clk_b:Clock, clr:Bool, wf:Bool, a:U2, d:U8, ra:U2, we_b:Bool, db:U8)
    -> (pall:U32@[0], m1:U8@[0], qa:U8@[]) {
  reg pm:[4]U8:[clock_pin=clk_b] = nil
  if wf {
    pm[a] = d
  }
  m1 = pm[ra]
  if clr {
    pm = 0
  }
  if we_b {
    pm[ra] = db
  }
  pall = pm
  reg x:U8:[clock_pin=clk_a] = 0
  x = d
  qa = x
}
EOF
cat > "$OUT/pl2w.prp" <<'EOF'
pub mod pl2w(clk_a:Clock, clk_b:Clock, wf:Bool, a:U2, d:U8, ra:U2, we_b:Bool, db:U8)
    -> (q:U8@[0], qa:U8@[]) {
  reg pm:[4]U8:[clock_pin=clk_b] = nil
  q = pm[ra]
  if wf {
    pm[a] = d
  }
  if we_b {
    pm[ra] = db
  }
  reg x:U8:[clock_pin=clk_a] = 0
  x = d
  qa = x
}
EOF

# One python, several verbs.
py() {
  python3 -I - "$@" <<'PY'
import json, random, re, sys
verb = sys.argv[1]

def mem_record(path):
    """The one DCERT4 memory record: aw dw nextImg clock nInit [init..] nCommits (mask img).. hasAsync asyncImg depth."""
    lines = open(path).read().split("\n")
    assert lines[0] == "DCERT4", lines[0]
    i = 1
    for _ in range(4):                      # sources, nodes, outputs, flops
        i += 1 + int(lines[i])
    assert int(lines[i]) == 1, f"expected one memory, found {lines[i]}"
    return lines, i + 1

if verb == "check":   # check <io.json> <dcert> <literal>: clocks and the memory record
    io, dc, lit = sys.argv[2:5]
    clocks = sorted(json.load(open(io))["clocks"], key=lambda c: c["ordinal"])
    if [c["name"] for c in clocks] != ["clk_a", "clk_b"] or any(c["implicit"] for c in clocks):
        sys.exit(f"FAIL: the certificate's clocks are {clocks}, expected clk_a and clk_b and no implicit one")
    b = [c["ordinal"] for c in clocks if c["name"] == "clk_b"][0]
    lines, j = mem_record(dc)
    f = lines[j].split()
    ninit = int(f[4])
    ncommits = int(f[5 + ninit])
    if int(f[3]) != b or ncommits != 0:
        sys.exit(f"FAIL: memory record {lines[j]!r}: clock {f[3]} (clk_b is {b}), {ncommits} commit entries")
    text = open(lit).read()
    mds = re.findall(r"\{ aw := [^}]*\}", text)
    if len(mds) != 1 or f"clock := {b}" not in mds[0] or "commits" in mds[0]:
        sys.exit(f"FAIL: the Lean literal's MemoryDesc is {mds}")
    print(f"memory on clk_b (ordinal {b}), no commit table: {lines[j]}")

elif verb == "stim":   # stim <io.json> <steps> <dir> <top>
    io, steps, d, top = sys.argv[2], int(sys.argv[3]), sys.argv[4], sys.argv[5]
    meta = json.load(open(io))
    clocks = [c["name"] for c in sorted(meta["clocks"], key=lambda c: c["ordinal"])]
    ins = {i["name"]: (i["ordinal"], i["width"]) for i in meta["inputs"]}
    data = [n for n in ins if n not in clocks]
    outs = sorted(meta["outputs"], key=lambda o: o["ordinal"])
    rng = random.Random("shared_clock_mem:" + top)
    rows, sched = [], []
    for k in range(steps):
        r = {n: rng.getrandbits(w) for n, (o, w) in ins.items() if n in data}
        if "reset" in r:
            r["reset"] = 1 if k < 2 else 0
        if "clr" in r:
            r["clr"] = 1 if rng.random() < 0.15 else 0
        e = {c: 1 if k < 2 else rng.randrange(2) for c in clocks}
        rows.append(r); sched.append(e)
    with open(f"{d}/stim.txt", "w") as f:
        f.write("stim v1\n")
        for k, r in enumerate(rows):
            for n, v in r.items():
                o, w = ins[n]
                f.write(f"at {k} in {o} {w} {v}\n")
    for name, s in (("edges", sched), ("edges_all", [{c: 1 for c in clocks}] * steps)):
        with open(f"{d}/{name}.txt", "w") as f:
            f.write("edges v1\n")
            for k, e in enumerate(s):
                f.write(f"at {k} " + " ".join(str(e[c]) for c in clocks) + "\n")
        # The testbench: inputs at t+1, outputs shown at t+4, the step's clocks rise at t+5.
        # The DUT's memory array and flop start at 0, as the certificate's start state does.
        # cgen writes the memory as an inline packed array (whole-array) or as a ware/rtl
        # wrapper instance holding `data[SIZE]`.
        v = open(f"{d}/{top}_cgen.v").read()
        packed = re.findall(r"^reg \[\d+:0\]\[\d+:0\] (\w+);", v, re.M)
        wrapped = re.findall(r"^cgen_memory_\w+ #\(.*\.SIZE\((\d+)\).*\) (\w+)\($", v, re.M)
        if len(packed) + len(wrapped) != 1:
            sys.exit(f"FAIL: expected one memory in the cgen Verilog, found arrays {packed}, instances {wrapped}")
        zero = (f"u.{packed[0]} = 0;" if packed else
                " ".join(f"u.{wrapped[0][1]}.data[{i}] = 0;" for i in range(int(wrapped[0][0]))))
        L = ["`timescale 1ns/1ps", "module tb;"]
        for c in clocks:
            L.append(f"  reg {c} = 0;")
        for n in data:
            o, w = ins[n]
            L.append(f"  reg [{w-1}:0] {n} = 0;")
        for o in outs:
            L.append(f"  wire [{o['width']-1}:0] {o['name']};")
        L.append(f"  {top} u(" + ", ".join(f".{n}({n})" for n in list(ins) + [o["name"] for o in outs]) + ");")
        L.append("  initial begin")
        L.append(f"    {zero} u.x = 0;")
        fmt, names = " ".join("%0d" for _ in outs), ", ".join(o["name"] for o in outs)
        for k, r in enumerate(rows):
            t = 10 * k
            L.append(f"    #({t+1} - $time); " + " ".join(f"{n} = {val};" for n, val in r.items()))
            L.append(f'    #({t+4} - $time); $display("STEP {k} {fmt}", {names});')
            L.append(f"    #({t+5} - $time); " + " ".join(f"{c} = {s[k][c]};" for c in clocks))
            L.append(f"    #({t+8} - $time); " + " ".join(f"{c} = 0;" for c in clocks))
        L += ["    $finish;", "  end", "endmodule"]
        open(f"{d}/{'tb' if name == 'edges' else 'tb_all'}.v", "w").write("\n".join(L) + "\n")
    both = sum(1 for e in sched[2:] if all(e.values())); none = sum(1 for e in sched[2:] if not any(e.values()))
    print(f"{steps} steps; after two with both clocks: {both} with both, {steps - 2 - both - none} with one, {none} with none")

elif verb == "remem":   # remem <in> <out> <clock>: the memory record moved to clock ordinal <clock>
    src, dst, clk = sys.argv[2], sys.argv[3], sys.argv[4]
    lines, j = mem_record(src)
    f = lines[j].split()
    assert f[3] != clk, "the memory is on that clock already"
    f[3] = clk
    lines[j] = " ".join(f)
    open(dst, "w").write("\n".join(lines))
PY
}

ct() { # <dir> <dcert> <name> <options...>
  local d=$1 dc=$2 n=$3; shift 3
  (cd "$ROOT/formal/lean" && ulimit -s unlimited && LEAN_PATH="$LP" lean --tstack=1048576 --run \
     Futamura_Projection_Scripts/cert_trace.lean "$dc" "$STEPS" "$d/stim.txt" "$@" > "$d/$n.txt" 2> "$d/$n.err") \
    || { cat "$d/$n.err"; echo "FAIL: cert_trace $n"; exit 1; }
  [[ $(grep -c '^STEP' "$d/$n.txt") -eq $STEPS ]] || { head -3 "$d/$n.err"; echo "FAIL: cert_trace $n: not $STEPS steps"; exit 1; }
}
same() { # <dir> <a> <b> <what>
  diff "$1/$2.txt" "$1/$3.txt" > "$1/diff_$2_$3.txt" || { head -4 "$1/diff_$2_$3.txt"; echo "FAIL: $4"; exit 1; }
}
ndiff() { diff "$1" "$2" | grep -c '^<' || true; }

for top in wa2w pl2w; do
  d="$OUT/$top"; mkdir -p "$d/tmp"; cp "$OUT/$top.prp" "$d/"
  # ---- export ---------------------------------------------------------------------
  (cd "$d" && TMPDIR="$d/tmp" "$LHD" compile $top.prp --top $top --emit-dir lg:lg --workdir cw > compile.log 2>&1) \
    || { grep -o '"message":"[^"]*' "$d/compile.log" | head -2; echo "FAIL: $top compile"; exit 1; }
  (cd "$d" && TMPDIR="$d/tmp" "$LHD" compile lg:lg --top $top --emit-dir lean:vc --set formal.lean.mode=verified_compiler \
     --workdir vw > vc.log 2>&1) || { grep -o '"message":"[^"]*' "$d/vc.log" | head -2; echo "FAIL: $top: the export refused"; exit 1; }
  (cd "$d" && TMPDIR="$d/tmp" "$LHD" compile lg:lg --top $top --emit "verilog:${top}_cgen.v" --workdir gw > cgen.log 2>&1) \
    || { grep -o '"message":"[^"]*' "$d/cgen.log" | head -2; echo "FAIL: $top cgen"; exit 1; }
  D="$d/vc/$top.dcert"; IO="$d/vc/${top}_io.json"
  rec=$(py check "$IO" "$D" "$d/vc/${top}_Lgraph.lean") || { echo "$rec"; exit 1; }
  echo "ok: $top export -- two clocks, $rec"

  # ---- iverilog on the cgen Verilog -------------------------------------------------
  sched=$(py stim "$IO" "$STEPS" "$d" "$top") || { echo "$sched"; exit 1; }
  for tb in tb tb_all; do
    (cd "$d" && iverilog -g2012 -I "$ROOT/ware/rtl" -o $tb.vvp ${top}_cgen.v $tb.v > $tb.iverilog.log 2>&1 && vvp $tb.vvp | grep '^STEP' > rtl_$tb.txt) \
      || { cat "$d/$tb.iverilog.log"; echo "FAIL: $top iverilog $tb"; exit 1; }
    [[ $(wc -l < "$d/rtl_$tb.txt") -eq $STEPS ]] || { echo "FAIL: $top iverilog $tb: not $STEPS steps"; exit 1; }
    grep -q x "$d/rtl_$tb.txt" && { grep -m2 x "$d/rtl_$tb.txt"; echo "FAIL: $top: iverilog read x"; exit 1; }
  done
  echo "ok: $top stimulus -- $sched"

  # ---- the four cert_trace routes --------------------------------------------------
  for r in ir vc ref fp; do
    ct "$d" "$D" $r edges:file:"$d/edges.txt" route:$r
    ct "$d" "$D" ${r}_all edges:file:"$d/edges_all.txt" route:$r
    same "$d" rtl_tb $r "$top route:$r differs from iverilog with the clocks firing apart"
    same "$d" rtl_tb_all ${r}_all "$top route:$r differs from iverilog with every clock every step"
  done
  echo "ok: $top route:ir, vc, ref and fp equal iverilog on all $STEPS steps, clocks apart and together"
  n=$(ndiff "$d/ir.txt" "$d/ir_all.txt")
  [[ $n -gt 0 ]] || { echo "FAIL: $top: the two schedules gave the same trace"; exit 1; }
  echo "ok: $top control -- the schedules' traces differ on $n steps"

  # ---- legacy -------------------------------------------------------------------------
  # The driver holds the model (no proof bridges, so no Mathlib). The modules it imports that
  # .olean-dev lacks are built into a merged copy of it: Lean reads a package from the FIRST
  # LEAN_PATH entry holding its directory, so they cannot sit in a second entry.
  L="$d/legacy"; mkdir -p "$L/lp"
  (cd "$L" && TMPDIR="$d/tmp" "$LHD" compile lg:../lg --top $top --emit-dir lean:model --set formal.lean.emit_cert=false \
     --workdir lw > model.log 2>&1) || { grep -o '"message":"[^"]*' "$L/model.log" | head -2; echo "FAIL: $top legacy emission"; exit 1; }
  python3 -I "$ROOT/pass/lean/Legacy_Fast_Model_Simulator/scripts/make_legacy_sim.py" "$L/model/${top}_Lgraph.lean" \
    --trace --io "$IO" --out "$L/drv" > "$L/gen.log" 2>&1 || { tail -3 "$L/gen.log"; echo "FAIL: $top make_legacy_sim"; exit 1; }
  T="$L/drv/${top}_LegacyTrace.lean"
  cp -rs "$LP/LeanSemanticPrimitives" "$L/lp/" && ln -s "$LP/HDLProof" "$L/lp/HDLProof"
  mods=$(python3 -I "$ROOT/formal/lean/Futamura_Projection_Scripts/lean_modules.py" "$T") \
    || { echo "$mods"; echo "FAIL: $top: the legacy driver's imports"; exit 1; }
  for m in $mods; do
    [[ -s "$L/lp/$m.olean" ]] && continue
    [[ $m == LeanSemanticPrimitives/* ]] || { echo "FAIL: $top: .olean-dev has no $m"; exit 1; }
    (cd "$ROOT/formal/lean" && LEAN_PATH="$L/lp" lean -o "$L/lp/$m.olean" "$m.lean" > "$L/build.log" 2>&1) \
      || { grep -m5 error "$L/build.log"; echo "FAIL: $top: building $m for the legacy driver"; exit 1; }
  done
  (cd "$ROOT/formal/lean" && ulimit -s unlimited && LEAN_PATH="$L/lp" lean --run "$T" \
     "$D" "$STEPS" "$d/stim.txt" edges:file:"$d/edges.txt" > "$L/out.txt" 2> "$L/legacy.err") \
    || { cat "$L/legacy.err"; echo "FAIL: $top legacy run"; exit 1; }
  grep '^STEP' "$L/out.txt" > "$d/legacy.txt"
  same "$d" rtl_tb legacy "$top: the legacy model differs from iverilog"
  echo "ok: $top legacy equals iverilog on all $STEPS steps, clocks apart"

  # ---- control: the memory on the other clock ------------------------------------------
  py remem "$D" "$d/ctl_clka.dcert" 0
  ct "$d" "$d/ctl_clka.dcert" ctl_clka edges:file:"$d/edges.txt"
  n=$(ndiff "$d/rtl_tb.txt" "$d/ctl_clka.txt")
  [[ $n -gt 0 ]] || { echo "FAIL: $top: the memory moved to clk_a matched iverilog"; exit 1; }
  echo "ok: $top control -- the memory moved to clk_a differs from iverilog on $n steps"
done
echo "PASS: shared_clock_mem_oracle"
