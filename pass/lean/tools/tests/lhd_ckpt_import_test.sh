#!/usr/bin/env bash
set -euo pipefail
# `lhd_ckpt import-lhd`: the C++ simulator fast-forwards, a Lean route continues.
#
# A Pyrope design (an accumulator with a power-on value, a free-running counter, a RAM) and its
# testbench run under `lhd sim` with a checkpoint every 10 cycles (`c<N>/`: state.bin, frame.bin,
# meta.json; the layout from sim/drv.tb.json and sim/<stem>.dut.json). The same design is
# exported to a Lean certificate.
# The RAM comes in five shapes, each a different path through the export and the state layout:
#   12 x 8    depth below its 2^4 table: the index is clamped (the certificate's address check)
#   16 x 8    a power of two: no clamp
#   1000 x 8  a larger RAM, depth below its 2^10 table
#   12 x 5    a small RAM lhd sim bit-packs (stride = width)
#   12 x 72   two state words per entry
# Checks, per shape:
#   import     every checkpoint imports (each flop and memory matched by identity: the `sim` the
#              certificate's _io.json gives it, lhd sim's name for it) to a checkpoint that passes
#              `lhd_ckpt check`
#   power-on   cert_trace from power-on for 10 cycles on the testbench's inputs ends in the
#              imported cycle-10 checkpoint
#   resume     from each imported checkpoint N, cert_trace (ir and vc) runs 10 cycles and ends
#              in the imported checkpoint N + 10
# Controls (12 x 8): a flipped register value resumes to a different state; a key no field has is
# refused, and imported with `fill` (a note names it); a memory word changed in state.bin resumes
# to a different state; a map file that names a missing memory is refused; a layout import-lhd
# does not know is refused with nothing written (a meta.json without `words` or without
# `layout_version`, a .dut.json field whose `bits` is renamed, a .dut.json with `layout_version` 2,
# a memory without `stride_bits`), while the unmodified copy imports; the earlier layout (`ckp<N>/` with
# regs.json, which lhd sim has not written since 2026-11-21) and a folder without state.bin are
# refused with a message that names the current layout, and nothing is written.
# emit-map and fill (RS-17): the map `emit-map` prints, given back as map:, reproduces the import;
# a map naming a missing memory is imported with `fill` (a note names it) and the memory is then
# the power-on image, not the testbench's (it wrote word 3).
# A hierarchical design (`hier`): a sub-instance `s` holding a register and a RAM, two instances
# `a` and `b` of one module, and a top-level register `_cnt`, which the sidecar's own `name` calls
# `flop_<id>` (so a match by `name` refuses it). lhd sim runs the hierarchy; the certificate is of
# the flattened design (compile.flatten). With no map: line, checkpoints 10..40 import and pass
# the same power-on and resume checks; emit-map prints t._cnt, t.s.acc, t.a.r, t.b.r and t.s.arr.
# Its controls, on copies of the certificate and its sidecar: a schema 1 sidecar (no `sim`) is
# refused with nothing written; a `null` sim is refused by ordinal, imported with a map: line,
# and with `fill` (power-on value, so the state differs); `a.r` and `b.r` swapped in `sim` give a
# different state, while every `name` and `inst` renamed gives the same one.
#
# Needs an lhd from 2026-11-21 or later (the state.bin layout). CK_NAT=<dir with native lhd_ckpt
# and cert_trace> uses them; otherwise the drivers run interpreted against formal/lean/.olean-dev.

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT="$(cd "$SCRIPT_DIR/../../../.." && pwd)"
OUT="${OUT:-$ROOT/generated/master_port/lhd_ckpt_import_test}"
LHD="${LHD:-$ROOT/bazel-bin/lhd/lhd}"
CK_NAT="${CK_NAT:-}"
[[ -x "$LHD" ]] || { echo "build //lhd:lhd first" >&2; exit 2; }
command -v python3 >/dev/null || { echo "python3 not on PATH" >&2; exit 2; }
rm -rf -- "$OUT"
mkdir -p "$OUT"

# set <key> (entry <e> of a memory, or - for a flop) to <value> in a copy's state.bin
cat > "$OUT/patch_state.py" <<'EOF'
import json, os, sys
ck, sim, key, entry, value = sys.argv[1:6]
test = os.path.basename(os.path.dirname(ck.rstrip('/')))
man = json.load(open(f'{sim}/drv.tb.json'))
t = next(t for t in man['tests'] if ''.join(c if c.isalnum() else '_' for c in t['name']) == test)
raw = open(f'{ck}/state.bin', 'rb').read()
whole = int.from_bytes(raw, 'little')
for i in t['instances']:
    for f in json.load(open(f"{sim}/{i['stem']}.dut.json"))['fields']:
        if f"{i['var']}.{f['name']}" != key:
            continue
        b, off = f['bits'], (i['base'] + f['word']) * 64
        if entry != '-':
            off += int(entry) * f['stride_bits']  # where lhd sim's .dut.json says entries lie
        whole = (whole & ~(((1 << b) - 1) << off)) | ((int(value) & ((1 << b) - 1)) << off)
        open(f'{ck}/state.bin', 'wb').write(whole.to_bytes(len(raw), 'little'))
        sys.exit(0)
sys.exit(f'no field {key}')
EOF
# the testbench's inputs as a stim v1 file, at the ordinals and widths the certificate gives
cat > "$OUT/stim.py" <<'EOF'
import json, sys
ins = {i['name']: i for i in json.load(open(sys.argv[1]))['inputs']}
print('stim v1')
for a in sys.argv[2:]:
    name, value = a.split('=')
    print(f"in {ins[name]['ordinal']} {ins[name]['width']} {value}")
EOF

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
ck() { drv lhd_ckpt "$ROOT/pass/lean/tools/sim/lhd_ckpt.lean" "$@"; }
ct() { drv cert_trace "$ROOT/formal/lean/Futamura_Projection_Scripts/cert_trace.lean" "$@"; }
expect() { # <exit code> <text> <fn> args...
  local want=$1 text=$2 fn=$3; shift 3
  "$fn" "$@"
  if [[ "$RC" != "$want" ]] || { [[ -n "$text" ]] && ! grep -qF -- "$text" "$LOG"; }; then
    cat "$LOG"; echo "FAIL: $fn $* -- expected exit $want and '$text', got exit $RC"; exit 1
  fi
}

# one RAM shape: <name> <depth> <width>. Sets V (its folder), C (certificate), S (checkpoints),
# SIM (lhd sim's layout files), I (imports)
variant() {
  local A
  V="$OUT/$1"; local D=$2 W=$3
  A=$(python3 -c 'import sys; d = int(sys.argv[1]); print(max(1, (d - 1).bit_length()))' "$D")
  mkdir -p "$V"
  cat > "$V/ck.prp" <<EOF
/*
:name: ck
:type: simulation
*/
mod top(en:Bool, din:U8, wa:U$A, wd:U$W, we:Bool) -> (fout:U8@[0], cout:U8@[0], mout:U$W@[0]) {
  reg acc:U8 = 5
  reg cnt:U8 = 0
  if en { wrap acc += din }
  wrap cnt += 1
  fout = acc
  cout = cnt
  reg arr:[$D]U$W = nil
  if we { arr[wa] = wd }
  mout = arr[3]
}
test top.run {
  mut t = top
  tick 45 {
    t.en = true; t.din = 3; t.wa = 3; t.wd = 3; t.we = true
    step
  }
}
EOF
  (cd "$V" && "$LHD" compile ck.prp --top top --emit-dir lg:top_lg --workdir cw > compile.log 2>&1) \
    || { tail -5 "$V/compile.log"; echo "FAIL: compile ($1)"; exit 1; }
  (cd "$V" && "$LHD" compile lg:top_lg --top top --workdir lw --emit-dir lean:top_lean \
     --set formal.lean.mode=verified_compiler > lean.log 2>&1) \
    || { grep -o '"message":"[^"]*' "$V/lean.log" | head -3; echo "FAIL: certificate ($1)"; exit 1; }
  C="$V/top_lean/top.dcert"
  grep -q '"inst": "arr"' "$V/top_lean/top_io.json" || { cat "$V/top_lean/top_io.json"; echo "FAIL: the sidecar does not name the memory ($1)"; exit 1; }
  python3 "$OUT/stim.py" "$V/top_lean/top_io.json" din=3 en=1 wa=3 wd=3 we=1 > "$V/tb.stim"
  (cd "$V" && "$LHD" sim ck.prp --workdir sim --set sim.checkpoint_every=10 --set sim.checkpoint_max=10 \
     --set sim.checkpoint_min_secs=0 > sim.log 2>&1) \
    || { tail -5 "$V/sim.log"; echo "FAIL: lhd sim ($1)"; exit 1; }
  S="$V/sim/ckpt/top_run"; SIM="$V/sim/sim"
  for n in 10 20 30 40; do
    [[ -f "$S/c$n/state.bin" && -f "$S/c$n/meta.json" ]] || { ls "$S"; echo "FAIL: no checkpoint c$n ($1)"; exit 1; }
  done
  I="$V/imp"; mkdir -p "$I"
  for n in 10 20 30 40; do
    expect 0 "OK: imported cycle $n: 2 flops, 1 memories (instance \`t\`)" ck import-lhd "$C" "$S/c$n" "$I/$n.ckpt"
    expect 0 "OK: cycle $n" ck check "$C" "$I/$n.ckpt"
  done
  expect 0 "" ct "$C" 10 "$V/tb.stim" ckpt-out:"$I/lean10.ckpt"
  expect 0 "SAME" ck diff "$I/lean10.ckpt" "$I/10.ckpt"
  for n in 10 20 30; do
    for rt in ir vc; do
      expect 0 "" ct "$C" 10 "$V/tb.stim" route:$rt ckpt-in:"$I/$n.ckpt" ckpt-out:"$I/r$n.$rt.ckpt"
      expect 0 "SAME" ck diff "$I/r$n.$rt.ckpt" "$I/$((n + 10)).ckpt"
    done
  done
  echo "ok: $1 ($D x $W): checkpoints 10..40 imported, power-on and resume match"
}

for v in "v16x8 16 8" "v1000x8 1000 8" "v12x5 12 5" "v12x72 12 72" "v12x8 12 8"; do
  variant $v
done

# controls, on copies of the 12 x 8 shape's c20 (a copy keeps its test's folder name; sim:
# names the layout files)
K="$OUT/ctl"; mkdir -p "$K"
cpy() { mkdir -p "$K/$1/top_run"; cp -r "$S/c20" "$K/$1/top_run/c20"; }
cpy flip; python3 "$OUT/patch_state.py" "$K/flip/top_run/c20" "$SIM" t.acc - 7 || { echo "FAIL: the flip control was not made"; exit 1; }
expect 0 "OK: imported" ck import-lhd "$C" "$K/flip/top_run/c20" "$K/flip.ckpt" sim:"$SIM"
expect 0 "" ct "$C" 10 "$V/tb.stim" ckpt-in:"$K/flip.ckpt" ckpt-out:"$K/flip30.ckpt"
expect 1 "DIFFER: flop" ck diff "$K/flip30.ckpt" "$I/30.ckpt"
printf 'flop 1 t.cnt_old\n' > "$K/miss.map"
expect 1 "REFUSED: flop 1 (cnt): state.bin has no key \`t.cnt_old\`" ck import-lhd "$C" "$S/c20" "$K/miss.ckpt" map:"$K/miss.map"
expect 0 "note: flop 1 (cnt): no key \`t.cnt_old\`, took its power-on value" ck import-lhd "$C" "$S/c20" "$K/miss.ckpt" map:"$K/miss.map" fill
# word 5, which no cycle of the testbench writes, set in state.bin
cpy word; python3 "$OUT/patch_state.py" "$K/word/top_run/c20" "$SIM" t.arr 5 7 || { echo "FAIL: the word control was not made"; exit 1; }
expect 0 "OK: imported" ck import-lhd "$C" "$K/word/top_run/c20" "$K/word.ckpt" sim:"$SIM"
expect 0 "" ct "$C" 10 "$V/tb.stim" ckpt-in:"$K/word.ckpt" ckpt-out:"$K/word30.ckpt"
expect 1 "DIFFER: memory 0 word 0x5" ck diff "$K/word30.ckpt" "$I/30.ckpt"
printf 'mem 0 t.nosuch\n' > "$K/bad.map"
expect 1 "REFUSED: memory 0 (arr_1): no memory \`t.nosuch\`" ck import-lhd "$C" "$S/c20" "$K/x.ckpt" map:"$K/bad.map"
# RS-17 emit-map: the mapping printed, given back, imports the same checkpoint
expect 0 "flop 1 t.cnt" ck import-lhd "$C" "$S/c20" "$K/em.ckpt" emit-map
grep -E '^(flop|mem) ' "$LOG" > "$K/em.map"
[[ $(wc -l < "$K/em.map") == 3 ]] || { cat "$LOG"; echo "FAIL: emit-map printed $(wc -l < "$K/em.map") lines, expected 2 flops and 1 memory"; exit 1; }
expect 0 "" ck import-lhd "$C" "$S/c20" "$K/em2.ckpt" map:"$K/em.map"
expect 0 "SAME" ck diff "$K/em2.ckpt" "$I/20.ckpt"
expect 0 "SAME" ck diff "$K/em.ckpt" "$I/20.ckpt"
# RS-17 fill on a memory: the map names a missing memory; fill takes the power-on image, which
# differs from the testbench's (word 3 written); without fill the same map is refused (above)
expect 0 "note: memory 0 (arr_1): no memory \`t.nosuch\`, took its power-on image" \
  ck import-lhd "$C" "$S/c20" "$K/mf.ckpt" map:"$K/bad.map" fill
expect 1 "DIFFER: memory 0" ck diff "$K/mf.ckpt" "$I/20.ckpt"
echo "ok: RS-17 import-lhd emit-map reproduces the import; fill takes a missing memory's power-on image"
# a layout import-lhd does not know (case C15): the layout carries no version, so a key of it
# that is missing (meta.json's `words`; a .dut.json field's `bits`, renamed) is
# refused, naming the file and the key, and nothing is written; the unmodified copy imports
cpy plain
expect 0 "OK: imported cycle 20" ck import-lhd "$C" "$K/plain/top_run/c20" "$K/plain.ckpt" sim:"$SIM"
cpy nowords
python3 - "$K/nowords/top_run/c20/meta.json" <<'EOF' || { echo "FAIL: the no-words control was not made"; exit 1; }
import json, sys
m = json.load(open(sys.argv[1])); del m['words']; json.dump(m, open(sys.argv[1], 'w'))
EOF
expect 2 "meta.json: no \`words\`: not a layout import-lhd knows" \
  ck import-lhd "$C" "$K/nowords/top_run/c20" "$K/nowords.ckpt" sim:"$SIM"
[[ ! -e "$K/nowords.ckpt" ]] || { echo "FAIL: import-lhd wrote $K/nowords.ckpt for a layout it refused"; exit 1; }
mkdir -p "$K/simbits"; cp "$SIM"/*.json "$K/simbits/"
python3 - "$K/simbits" <<'EOF' || { echo "FAIL: the renamed-bits control was not made"; exit 1; }
import glob, json, sys
for p in glob.glob(f'{sys.argv[1]}/*.dut.json'):
    d = json.load(open(p))
    f = next(f for f in d['fields'] if f['kind'] == 2 and f['bits'] > 0)
    f['width'] = f.pop('bits')
    json.dump(d, open(p, 'w'))
EOF
expect 2 "no \`bits\`: not a layout import-lhd knows" \
  ck import-lhd "$C" "$K/plain/top_run/c20" "$K/nobits.ckpt" sim:"$K/simbits"
[[ ! -e "$K/nobits.ckpt" ]] || { echo "FAIL: import-lhd wrote $K/nobits.ckpt for a layout it refused"; exit 1; }
# the layout's version (layout_version, in meta.json and each .dut.json) is one import-lhd knows,
# and a memory's entries lie where its .dut.json's stride_bits says: a version it does not know,
# or a missing version or stride, is refused the same way
mkdir -p "$K/simlv"; cp "$SIM"/*.json "$K/simlv/"
python3 - "$K/simlv" <<'EOF' || { echo "FAIL: the layout_version 2 control was not made"; exit 1; }
import glob, json, sys
for p in glob.glob(f'{sys.argv[1]}/*.dut.json'):
    d = json.load(open(p)); d['layout_version'] = 2; json.dump(d, open(p, 'w'))
EOF
expect 2 "\`layout_version\` 2: not a layout import-lhd knows (it reads 1)" \
  ck import-lhd "$C" "$K/plain/top_run/c20" "$K/lv2.ckpt" sim:"$K/simlv"
[[ ! -e "$K/lv2.ckpt" ]] || { echo "FAIL: import-lhd wrote $K/lv2.ckpt for a layout version it does not know"; exit 1; }
cpy nolv
python3 - "$K/nolv/top_run/c20/meta.json" <<'EOF' || { echo "FAIL: the no-layout_version control was not made"; exit 1; }
import json, sys
m = json.load(open(sys.argv[1])); del m['layout_version']; json.dump(m, open(sys.argv[1], 'w'))
EOF
expect 2 "meta.json: no \`layout_version\`: not a layout import-lhd knows" \
  ck import-lhd "$C" "$K/nolv/top_run/c20" "$K/nolv.ckpt" sim:"$SIM"
[[ ! -e "$K/nolv.ckpt" ]] || { echo "FAIL: import-lhd wrote $K/nolv.ckpt for a meta.json without layout_version"; exit 1; }
mkdir -p "$K/simstride"; cp "$SIM"/*.json "$K/simstride/"
python3 - "$K/simstride" <<'EOF' || { echo "FAIL: the no-stride control was not made"; exit 1; }
import glob, json, sys
for p in glob.glob(f'{sys.argv[1]}/*.dut.json'):
    d = json.load(open(p))
    next(f for f in d['fields'] if f['kind'] == 3).pop('stride_bits')
    json.dump(d, open(p, 'w'))
EOF
expect 2 "no \`stride_bits\`: not a layout import-lhd knows" \
  ck import-lhd "$C" "$K/plain/top_run/c20" "$K/nostride.ckpt" sim:"$K/simstride"
[[ ! -e "$K/nostride.ckpt" ]] || { echo "FAIL: import-lhd wrote $K/nostride.ckpt for a memory without stride_bits"; exit 1; }
echo "ok: a checkpoint layout import-lhd does not know is refused (meta.json without words or layout_version, a field without bits, layout_version 2, a memory without stride_bits)"
# the earlier layout (`ckp<N>/`: regs.json, one .hex per memory, meta.json with the cycle as a
# string), which lhd sim has not written since 2026-11-21: refused (exit 2), naming the current
# layout, with nothing written; so is a folder with neither state.bin nor regs.json
mkdir -p "$K/earlier/top_run/ckp20"
printf '{"t.acc": "0x41", "t.cnt": "0x14", "t.__in.din": "0x3"}\n' > "$K/earlier/top_run/ckp20/regs.json"
printf '{"cycle": "20"}\n' > "$K/earlier/top_run/ckp20/meta.json"
printf '0\n0\n0\n3\n' > "$K/earlier/top_run/ckp20/t.arr.hex"
expect 2 "is the earlier lhd sim layout (\`ckp<N>/\` with regs.json), which lhd sim has not written since 2026-11-21 and import-lhd no longer reads; it reads the current one, \`<workdir>/ckpt/<test>/c<N>/\` with state.bin, frame.bin and meta.json" \
  ck import-lhd "$C" "$K/earlier/top_run/ckp20" "$K/earlier.ckpt" inst:t
[[ ! -e "$K/earlier.ckpt" ]] || { echo "FAIL: import-lhd wrote $K/earlier.ckpt for the earlier layout"; exit 1; }
mkdir -p "$K/empty/top_run/c20"
expect 2 "has no state.bin; import-lhd reads lhd sim's checkpoint folder, the current one, \`<workdir>/ckpt/<test>/c<N>/\`" \
  ck import-lhd "$C" "$K/empty/top_run/c20" "$K/empty.ckpt"
[[ ! -e "$K/empty.ckpt" ]] || { echo "FAIL: import-lhd wrote $K/empty.ckpt for a folder without state.bin"; exit 1; }
echo "ok: the earlier layout (regs.json) and a folder without state.bin are refused, naming the current layout"

# the hierarchical design: matched by `sim`, with no map: line
HV="$OUT/hier"; mkdir -p "$HV"
cat > "$HV/ck.prp" <<'EOF'
/*
:name: ck
:type: simulation
*/
mod leaf(en:Bool, d:U8) -> (q:U8@[0]) {
  reg r:U8 = 1
  if en { wrap r += d }
  q = r
}
mod sub(en:Bool, d:U8, wa:U4, wd:U8, we:Bool) -> (q:U8@[0], m:U8@[0]) {
  reg acc:U8 = 5
  if en { wrap acc += d }
  q = acc
  reg arr:[12]U8 = nil
  if we { arr[wa] = wd }
  m = arr[3]
}
mod top(en:Bool, din:U8, wa:U4, wd:U8, we:Bool) -> (o1:U8@[0], o2:U8@[0], o3:U8@[0], o4:U8@[0], o5:U8@[0]) {
  reg _cnt:U8 = 0
  wrap _cnt += 1
  const s = sub(en=en, d=din, wa=wa, wd=wd, we=we)
  const a = leaf(en=en, d=din)
  const b = leaf(en=we, d=_cnt)
  o1 = s.q
  o2 = s.m
  o3 = a.q
  o4 = b.q
  o5 = _cnt
}
test top.run {
  mut t = top
  tick 45 {
    t.en = true; t.din = 3; t.wa = 3; t.wd = 3; t.we = true
    step
  }
}
EOF
(cd "$HV" && "$LHD" compile ck.prp --top top --emit-dir lg:top_lg --workdir cw > compile.log 2>&1) \
  || { tail -5 "$HV/compile.log"; echo "FAIL: compile (hier)"; exit 1; }
(cd "$HV" && "$LHD" compile lg:top_lg --top top --workdir lw --emit-dir lean:top_lean \
   --set formal.lean.mode=verified_compiler --set compile.flatten=true > lean.log 2>&1) \
  || { grep -o '"message":"[^"]*' "$HV/lean.log" | head -3; echo "FAIL: certificate (hier)"; exit 1; }
HC="$HV/top_lean/top.dcert"; HIO="$HV/top_lean/top_io.json"
# the sidecar's `name` of the `_cnt` flop is not lhd sim's; its `sim` is
python3 - "$HIO" <<'EOF' || { cat "$HIO"; echo "FAIL: the sidecar does not name _cnt as expected (hier)"; exit 1; }
import json, sys
f = [f for f in json.load(open(sys.argv[1]))['flops'] if f['sim'] == '_cnt']
sys.exit(0 if len(f) == 1 and f[0]['name'] != '_cnt' else 1)
EOF
python3 "$OUT/stim.py" "$HIO" din=3 en=1 wa=3 wd=3 we=1 > "$HV/tb.stim"
(cd "$HV" && "$LHD" sim ck.prp --workdir sim --set sim.checkpoint_every=10 --set sim.checkpoint_max=10 \
   --set sim.checkpoint_min_secs=0 > sim.log 2>&1) \
  || { tail -5 "$HV/sim.log"; echo "FAIL: lhd sim (hier)"; exit 1; }
HS="$HV/sim/ckpt/top_run"; HI="$HV/imp"; mkdir -p "$HI"
for n in 10 20 30 40; do
  expect 0 "OK: imported cycle $n: 4 flops, 1 memories (instance \`t\`)" ck import-lhd "$HC" "$HS/c$n" "$HI/$n.ckpt"
  expect 0 "OK: cycle $n" ck check "$HC" "$HI/$n.ckpt"
done
expect 0 "" ct "$HC" 10 "$HV/tb.stim" ckpt-out:"$HI/lean10.ckpt"
expect 0 "SAME" ck diff "$HI/lean10.ckpt" "$HI/10.ckpt"
for n in 10 20 30; do
  for rt in ir vc; do
    expect 0 "" ct "$HC" 10 "$HV/tb.stim" route:$rt ckpt-in:"$HI/$n.ckpt" ckpt-out:"$HI/r$n.$rt.ckpt"
    expect 0 "SAME" ck diff "$HI/r$n.$rt.ckpt" "$HI/$((n + 10)).ckpt"
  done
done
expect 0 "OK: imported cycle 20" ck import-lhd "$HC" "$HS/c20" "$HI/em.ckpt" emit-map
keys=$(grep -E '^(flop|mem) ' "$LOG" | awk '{print $1 " " $3}' | LC_ALL=C sort | tr '\n' ' ')
[[ "$keys" == "flop t._cnt flop t.a.r flop t.b.r flop t.s.acc mem t.s.arr " ]] \
  || { cat "$LOG"; echo "FAIL: emit-map on the hierarchical design printed: $keys"; exit 1; }
echo "ok: hier (a sub-instance register and RAM, two instances of one module, _cnt): checkpoints 10..40 imported with no map:, power-on and resume match"
# its controls: a copy of the certificate beside an edited sidecar
HK="$OUT/hier_ctl"
sidecar() { # <case> <python on d, the sidecar's JSON>: sets HCC, the copy's certificate
  mkdir -p "$HK/$1"; cp "$HC" "$HK/$1/top.dcert"; HCC="$HK/$1/top.dcert"
  python3 -c "import json, sys
d = json.load(open(sys.argv[1]))
$2
json.dump(d, open(sys.argv[2], 'w'))" "$HIO" "$HK/$1/top_io.json" || { echo "FAIL: the $1 sidecar was not made"; exit 1; }
}
sidecar s1 "d['schema_version'] = 1
for e in d['flops'] + d['memories']: e.pop('sim')"
expect 2 "\`schema_version\` 1 has no \`sim\`" ck import-lhd "$HCC" "$HS/c20" "$HK/s1.ckpt"
[[ ! -e "$HK/s1.ckpt" ]] || { echo "FAIL: import-lhd wrote $HK/s1.ckpt for a schema 1 sidecar"; exit 1; }
sidecar null "next(f for f in d['flops'] if f['sim'] == '_cnt')['sim'] = None"
k=$(python3 -c "import json, sys; print(next(f['ordinal'] for f in json.load(open(sys.argv[1]))['flops'] if f['sim'] is None))" "$HK/null/top_io.json")
expect 1 "REFUSED: flop $k (" ck import-lhd "$HCC" "$HS/c20" "$HK/null.ckpt"
grep -qF "the sidecar gives no lhd sim name" "$LOG" || { cat "$LOG"; echo "FAIL: the null-sim refusal does not say why"; exit 1; }
[[ ! -e "$HK/null.ckpt" ]] || { echo "FAIL: import-lhd wrote $HK/null.ckpt for a flop it refused"; exit 1; }
printf 'flop %s t._cnt\n' "$k" > "$HK/null.map"
expect 0 "OK: imported cycle 20" ck import-lhd "$HCC" "$HS/c20" "$HK/nullmap.ckpt" map:"$HK/null.map"
expect 0 "SAME" ck diff "$HK/nullmap.ckpt" "$HI/20.ckpt"
expect 0 "note: flop $k (" ck import-lhd "$HCC" "$HS/c20" "$HK/nullfill.ckpt" fill
grep -qF "the sidecar gives no lhd sim name, took its power-on value" "$LOG" || { cat "$LOG"; echo "FAIL: the fill note does not say why"; exit 1; }
expect 1 "DIFFER: flop" ck diff "$HK/nullfill.ckpt" "$HI/20.ckpt"
sidecar swap "a = next(f for f in d['flops'] if f['sim'] == 'a.r'); b = next(f for f in d['flops'] if f['sim'] == 'b.r')
a['sim'], b['sim'] = 'b.r', 'a.r'"
expect 0 "OK: imported cycle 20" ck import-lhd "$HCC" "$HS/c20" "$HK/swap.ckpt"
expect 1 "DIFFER: flop" ck diff "$HK/swap.ckpt" "$HI/20.ckpt"
sidecar names "for i, e in enumerate(d['flops'] + d['memories']): e['name'] = f'x{i}'
for m in d['memories']: m['inst'] = 'y'"
expect 0 "OK: imported cycle 20" ck import-lhd "$HCC" "$HS/c20" "$HK/names.ckpt"
expect 0 "SAME" ck diff "$HK/names.ckpt" "$HI/20.ckpt"
echo "ok: hier controls: a schema 1 sidecar is refused; a null sim is refused, imported with map: and with fill; swapped sims differ, renamed names do not"

echo "PASS lhd_ckpt_import_test: $N driver runs"
