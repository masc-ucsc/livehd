#!/bin/bash
# This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#
# Tuple-typed PORT call-site coverage. A tuple-typed port (`req:(a:U4,b:U8)`)
# flattens to dotted leaf ports (`req.a`, `req.b`) on the Sub instance; the
# call site must materialize the tuple actual as dotted NAMED actuals for
# every Sub-bound callee form, and the multi-output result must be readable
# through the dotted path. Guards three fixes:
#
#  (1) upass.runner: a NAMED tuple actual (`leafm(req=t)`) re-emits its
#      already-computed leaf expansion even when the call has no unnamed
#      actual (the re-emit gate was `becomes_sub && any_unnamed`), and the
#      same re-emit fires for a COMB callee kept as a Sub under the default
#      explicit inline:false (slang-generated Pyrope declares everything `pub comb`,
#      so comb-Sub calls are the hierarchy-recompile path).
#  (2) upass.tolg: a dot-form read of a multi-output instance result
#      (`r.rsp.sum` — a flat all-const tuple_get index chain) joins the
#      indices with '.' and matches the Sub's dotted output name (FULL path
#      only; since the owner ruling of 2026-12-02 `r.sum` also reads `rsp.sum`,
#      the call's value, when `rsp` is the one output).
#  (3) inou.cgen: instance connections escape dotted port names
#      (`.\req.a (sig)`) like the port declarations already did — the raw
#      `.req.a(sig)` was illegal Verilog.

set -u
LHD=lhd/lhd
W="${TEST_TMPDIR:-/tmp/lhd_tuple_port_callsite_$$}"
mkdir -p "$W"
fail() { echo "FAIL: $*" >&2; exit 1; }

# Golden reference for every parent below: out = x + y (zero-extended), out2 = x.
cat >"$W/gold.v" <<'EOF'
module parent(input [3:0] x, input [7:0] y, output [8:0] out, output [3:0] out2);
  assign out  = {1'b0, {4'b0, x}} + {1'b0, y};
  assign out2 = x;
endmodule
EOF

lec_proven() { # <name> <prp>
  "$LHD" lec --set formal.effort=proof --impl "$2" --ref "$W/gold.v" --top parent \
    --set compile.upass.inline=false \
    --workdir "$W/lec_$1" -q --result-json "$W/lec_$1.json" \
    || fail "$1: lec run failed: $(cat "$W/lec_$1.json" 2>/dev/null)"
  grep -qE '"verdict":"proven-(full|bounded)"' "$W/lec_$1.json" || fail "$1: lec not PROVEN: $(cat "$W/lec_$1.json")"
}

# ── (a) mod callee + NAMED tuple actual ───────────────────────────────────────
cat >"$W/mod_named.prp" <<'EOF'
pub mod leafm(req:(a:U4, b:U8)) -> (rsp:(sum:U9, lo:U4)@[0]) {
  rsp.sum = req.a + req.b
  rsp.lo  = req.a
}
pub mod parent(x:U4, y:U8) -> (out:U9@[0], out2:U4@[0]) {
  const mytup = (const a = x, const b = y)
  const r = leafm(req=mytup)
  out  = r["rsp.sum"]
  out2 = r["rsp.lo"]
}
EOF
"$LHD" compile "$W/mod_named.prp" --top parent --workdir "$W/wa" -q \
  || fail "mod + NAMED tuple actual did not compile"
lec_proven mod_named "$W/mod_named.prp"
echo "PASS: mod callee + named tuple actual (req=t) compiles and is cvc5-PROVEN"

# ── (b) COMB callee (explicit inline:false → Sub): named AND positional ───────
cat >"$W/comb_named.prp" <<'EOF'
pub comb leaf(req:(a:U4, b:U8)) -> (rsp:(sum:U9, lo:U4)) {
  rsp.sum = req.a + req.b
  rsp.lo  = req.a
}
pub comb parent(x:U4, y:U8) -> (out:U9, out2:U4) {
  const mytup = (const a = x, const b = y)
  const r = leaf(req=mytup)
  out  = r["rsp.sum"]
  out2 = r["rsp.lo"]
}
EOF
"$LHD" compile "$W/comb_named.prp" --top parent --set compile.upass.inline=false --workdir "$W/wb1" -q \
  || fail "comb + NAMED tuple actual did not compile"
lec_proven comb_named "$W/comb_named.prp"
cat >"$W/comb_pos.prp" <<'EOF'
pub comb leaf(req:(a:U4, b:U8)) -> (rsp:(sum:U9, lo:U4)) {
  rsp.sum = req.a + req.b
  rsp.lo  = req.a
}
pub comb parent(x:U4, y:U8) -> (out:U9, out2:U4) {
  const mytup = (const a = x, const b = y)
  const r = leaf(mytup)
  out  = r["rsp.sum"]
  out2 = r["rsp.lo"]
}
EOF
"$LHD" compile "$W/comb_pos.prp" --top parent --set compile.upass.inline=false --workdir "$W/wb2" -q \
  || fail "comb + POSITIONAL tuple actual did not compile"
lec_proven comb_pos "$W/comb_pos.prp"
echo "PASS: comb callee kept as a Sub takes named and positional tuple actuals (cvc5-PROVEN)"

# ── (c) dot-form multi-output read r.rsp.sum ─────────────────────────────────
# (leafm has a second output, so `r` is the instance and `r.rsp.sum` names
# an output leaf; with `rsp` alone `r` would be the tuple, see dot_val below.)
cat >"$W/dot_read.prp" <<'EOF'
pub mod leafm(req:(a:U4, b:U8)) -> (rsp:(sum:U9, lo:U4)@[0], extra:U1@[0]) {
  rsp.sum = req.a + req.b
  rsp.lo  = req.a
  extra   = 0
}
pub mod parent(x:U4, y:U8) -> (out:U9@[0], out2:U4@[0]) {
  const mytup = (const a = x, const b = y)
  const r = leafm(mytup)
  out  = r.rsp.sum
  out2 = r.rsp.lo
}
EOF
"$LHD" compile "$W/dot_read.prp" --top parent --workdir "$W/wc" -q \
  || fail "dot-form output read r.rsp.sum did not compile"
lec_proven dot_read "$W/dot_read.prp"
echo "PASS: dot-form multi-output instance read (r.rsp.sum) compiles and is cvc5-PROVEN"

# A call bound to one name is its VALUE (owner ruling 2026-12-02, replacing
# ruling 24 for this case): the one output is the tuple `rsp`, so `r.sum` reads
# `rsp.sum` (the instance spelling `r.rsp.sum` above keeps working) and proves
# equal to it. A name that is no field of the value stays an error.
cat >"$W/dot_val.prp" <<'EOF'
pub mod leafm(req:(a:U4, b:U8)) -> (rsp:(sum:U9, lo:U4)@[0]) {
  rsp.sum = req.a + req.b
  rsp.lo  = req.a
}
pub mod parent(x:U4, y:U8) -> (out:U9@[0], out2:U4@[0]) {
  const mytup = (const a = x, const b = y)
  const r = leafm(mytup)
  out  = r.sum
  out2 = r.lo
}
EOF
"$LHD" compile "$W/dot_val.prp" --top parent --workdir "$W/wcval" -q >"$W/val.json" 2>&1 \
  || fail "r.sum (the call's value) did not compile: $(cat "$W/val.json")"
lec_proven dot_val "$W/dot_val.prp"
sed -e 's/out  = r.sum/out  = r.foo/' "$W/dot_val.prp" >"$W/dot_bad.prp"
if "$LHD" compile "$W/dot_bad.prp" --top parent --workdir "$W/wcbad" -q >"$W/bad.json" 2>&1; then
  fail "r.foo (no such field) unexpectedly compiled"
fi
grep -Eq 'unknown field `foo` on instance `r`' "$W/bad.json" || fail "r.foo failed for the wrong reason: $(cat "$W/bad.json")"
echo "PASS: r.sum reads the call's value (rsp.sum) and is cvc5-PROVEN; r.foo is rejected"

# ── (e) tuple-literal actual with LOCAL-computed field values ─────────────────
# The field values are locals/temps (bit-selects of an input), not input-port
# refs. Constprop only records a runtime slot→ref carrier when the field ref
# has NO ST bundle (an input port); a local/temp carries a trivial-scalar
# bundle, so the carrier was dropped and the tuple-actual expansion failed with
# `fcall-unknown-arg`. The runner now backfills those carriers after each
# tuple_add (record_runtime_tuple_slot_refs). This is the exact shape the
# slang reader emits at every struct-port call site.
cat >"$W/gold_local.v" <<'EOF'
module p2(input [7:0] fi, output [7:0] oo);
  assign oo = fi;
endmodule
EOF
cat >"$W/local_fields.prp" <<'EOF'
pub comb c2(req:(hi:U4, lo:U4)) -> (o:U8) {
  o = (req.hi << 4) | req.lo
}
pub comb p2(fi:U8) -> (oo:U8) {
  const u = c2(req=(hi=fi#[4..=7], lo=fi#[0..=3]))
  oo = u
}
EOF
"$LHD" compile "$W/local_fields.prp" --top p2 --workdir "$W/we1" -q \
  || fail "comb + tuple literal with LOCAL-computed field values did not compile"
"$LHD" lec --set formal.effort=proof --impl "$W/local_fields.prp" --ref "$W/gold_local.v" --top p2 \
  --workdir "$W/lec_local" -q --result-json "$W/lec_local.json" \
  || fail "local-fields lec run failed: $(cat "$W/lec_local.json" 2>/dev/null)"
grep -qE '"verdict":"proven-(full|bounded)"' "$W/lec_local.json" || fail "local-fields lec not PROVEN: $(cat "$W/lec_local.json")"
cat >"$W/local_fields2.prp" <<'EOF'
pub comb c2(req:(hi:U4, lo:U4)) -> (o:U8) {
  o = (req.hi << 4) | req.lo
}
pub comb p2(fi:U8) -> (oo:U8) {
  const vh = fi#[4..=7]
  const vl = fi#[0..=3]
  const u = c2(req=(hi=vh, lo=vl))
  oo = u
}
EOF
"$LHD" compile "$W/local_fields2.prp" --top p2 --workdir "$W/we2" -q \
  || fail "comb + tuple literal with LOCAL const field values did not compile"
"$LHD" lec --set formal.effort=proof --impl "$W/local_fields2.prp" --ref "$W/gold_local.v" --top p2 \
  --workdir "$W/lec_local2" -q --result-json "$W/lec_local2.json" \
  || fail "local-const-fields lec run failed: $(cat "$W/lec_local2.json" 2>/dev/null)"
grep -qE '"verdict":"proven-(full|bounded)"' "$W/lec_local2.json" || fail "local-const-fields lec not PROVEN: $(cat "$W/lec_local2.json")"
echo "PASS: tuple literal with local-computed field values expands (comb callee, cvc5-PROVEN)"

# ── (d) cgen: dotted instance-connection port names are escaped ───────────────
"$LHD" compile "$W/comb_named.prp" --top parent --set compile.upass.inline=false --emit-dir verilog:"$W/ev" --workdir "$W/wd" -q \
  || fail "verilog emit of the comb hierarchy failed"
PARENT_V=$(grep -l "^module" "$W/ev"/*.v | xargs grep -l '\.\\req\.a ' | head -1)
[ -n "$PARENT_V" ] || fail "no emitted .v carries an escaped instance connection .\\req.a : $(ls "$W/ev")"
grep -q '\.req\.a(' "$W/ev"/*.v && fail "raw (unescaped) .req.a( connection still emitted"


# The native slang reader must also preserve each escaped dotted connection as
# one literal port name.  Treating `\\req.a` as the bundle path `req.a` makes
# the parent call fail with fcall-unknown-arg even though the emitted Verilog is
# legal and external tools accept it.
printf '%s\n' "$W/ev"/*.v | sort | while IFS= read -r file; do
  sed -n '1,$p' "$file"
done >"$W/emitted_all.v"
"$LHD" compile "$W/emitted_all.v" --top parent --workdir "$W/wev_readback" -q \
  || fail "native slang reader rejects cgen's escaped dotted instance ports"
echo "PASS: emitted hierarchy reads back through native slang"

# A path-qualified import keeps its relative spelling in the internal graph
# identity.  That identity is valid for module resolution, but its `../` must
# never become part of cgen's output path: previously File_output tried to open
# `<odir>/../lib/core.core.v`, failed, and the compile process segfaulted.
mkdir -p "$W/relative/lib" "$W/relative/app"
cat >"$W/relative/lib/core.prp" <<'EOF'
pub comb core(a:U8) -> (y:U8) { wrap y = a + 1 }
EOF
cat >"$W/relative/app/top.prp" <<'EOF'
const core_t = import("../lib/core.core")
pub comb relative_top(a:U8) -> (y:U8) {
  const r = core_t(a=a)
  y = r.y
}
EOF
"$LHD" compile "$W/relative/app/top.prp" --top relative_top \
  --emit-dir verilog:"$W/relative/out" --workdir "$W/relative/wdir" -q \
  || fail "relative import escaped cgen's emit directory"
test -r "$W/relative/out/.._lib_core.core.v" \
  || fail "relative import did not receive its safe cgen basename: $(ls "$W/relative/out")"
"$LHD" compile "$W/relative/app/top.prp" --top relative_top \
  --emit verilog:"$W/relative/all.v" --workdir "$W/relative/wfile" -q \
  || fail "relative import failed single-file Verilog concatenation"
grep -q '^module core' "$W/relative/all.v" \
  || fail "single-file cgen output omitted the relative-import module"
grep -q '^module relative_top' "$W/relative/all.v" \
  || fail "single-file cgen output omitted the relative-import top"
"$LHD" lec --set formal.effort=proof --impl "$W/relative/app/top.prp" --ref "$W/relative/all.v" \
  --top relative_top \
  --workdir "$W/relative/lec" --result-json "$W/relative/lec.json" -q \
  || fail "default LEC could not materialize the relative-import hierarchy"
grep -qE '"verdict":"proven-(full|bounded)"' "$W/relative/lec.json" \
  || fail "relative-import hierarchy was not default LEC-PROVEN: $(cat "$W/relative/lec.json")"
echo "PASS: relative import graph identities receive safe cgen filenames"

# A generated helper name derived from an escaped scalar must stay escaped as
# well.  The wire split below mints `<net>__wtmp`; dropping the quotes from that
# name turns its literal dot into a tuple_get and breaks LNAST-to-LGraph.
cat >"$W/escaped_split.v" <<'EOF'
module escaped_split(input logic a, input logic b, output logic y);
  wire \foo.bar ;
  assign \foo.bar  = a;
  assign \foo.bar  = b;
  always_ff @(posedge \foo.bar )
    y <= a;
endmodule
EOF
"$LHD" compile "$W/escaped_split.v" --top escaped_split --emit-dir verilog:"$W/escaped_split_out" \
  --workdir "$W/wescaped_split" -q \
  || fail "derived helper for an escaped dotted scalar lost its literal-name quoting"
echo "PASS: derived escaped-scalar helper names read through LNAST-to-LGraph"

# A Verilog escape introducer is lexical syntax, not part of the identifier.
# Keeping the leading '\\' in slang's internal name made a v2prp2v reread call
# the same dotted register `\\state.lane` instead of `state.lane`; the logic was
# equal but the inductive state cuts no longer paired.
cat >"$W/escaped_state.v" <<'EOF'
module escaped_state(input logic clk, input logic en, input logic [4:0] d, output logic [4:0] q);
  logic [4:0] \state.lane ;
  always_ff @(posedge clk) if (en) \state.lane  <= d;
  assign q = \state.lane ;
endmodule
EOF
"$LHD" compile "$W/escaped_state.v" --reader slang --top escaped_state \
  --emit-dir pyrope:"$W/escaped_state_prp" --workdir "$W/wescaped_state_prp" -q \
  || fail "escaped dotted state did not generate Pyrope"
grep -q '`state\.lane`' "$W/escaped_state_prp/escaped_state.prp" \
  || fail "Verilog escape introducer leaked into generated Pyrope state name"
"$LHD" compile "$W/escaped_state_prp/escaped_state.prp" --top escaped_state \
  --emit verilog:"$W/escaped_state_roundtrip.v" --workdir "$W/wescaped_state_v" -q \
  || fail "escaped dotted state Pyrope did not regenerate Verilog"
"$LHD" lec --set formal.effort=proof --impl verilog:"$W/escaped_state_roundtrip.v" --ref verilog:"$W/escaped_state.v" \
  --top escaped_state --set formal.engine=ind --workdir "$W/lec_escaped_state" -q \
  --result-json "$W/lec_escaped_state.json" \
  || fail "escaped dotted state v2prp2v LEC failed: $(cat "$W/lec_escaped_state.json" 2>/dev/null)"
grep -q '"verdict":"proven-full"' "$W/lec_escaped_state.json" \
  || fail "escaped dotted state v2prp2v is not inductively PROVEN"
echo "PASS: escaped dotted state keeps one identity through Verilog -> Pyrope -> Verilog"


# A second mux consumes both a registered record and the leaves of
# an earlier conditional. Check both orders and vary the selected data.
cat >"$W/Tag.prp" <<'EOF'
pub type Tag<C> = (valid:U1, slot:Unsigned(bits=C.entries), address:U16)
EOF
cat >"$W/pipeline.prp" <<'EOF'
const rec=import("Tag")
pub mod pipeline<C=(entries=3)>(clock:Clock,reset:Reset,a:rec.Tag<C>,use:U1,idle:U1,choice:U1)
  ->(out:rec.Tag<C>@[],mirror:rec.Tag<C>@[]) {
  reg pending:rec.Tag<C> = nil
  reg returned:rec.Tag<C> = nil
  const head:rec.Tag<C> = (address=3,valid=1,slot=2)
  const next = if choice!=0 {head} else {a}
  const beat = if idle!=0 {next} else {pending}
  const retiring = if use!=0 {returned} else {beat}
  const reverse = if use==0 {beat} else {returned}
  reg left:rec.Tag<C> = nil
  reg right:rec.Tag<C> = nil
  out=left
  mirror=right
  left=retiring
  right=reverse
  pending=next
  returned=beat
}
test pipeline.merge {
  mut d=pipeline
  tick 10 {
    d.reset=clock==0
    d.a=(address=100+clock,valid=0,slot=5)
    d.choice=U1(clock==2)
    d.idle=U1(clock!=4)
    d.use=U1(clock%2==1)
    step
    if clock>=2 {
      const selected=if clock<4 {3} elif clock<6 {103} else {100+clock-clock%2}
      assert(d.out.address==selected)
      assert(d.mirror.address==selected)
      assert(d.out.valid==U1(clock<4) and d.mirror.valid==U1(clock<4))
      assert(d.out.slot==d.mirror.slot and (d.out.slot==2)==(clock<4))
    }
  }
}
EOF
"$LHD" sim "$W/pipeline.prp" --workdir "$W/pipeline" --diag-fmt pretty --set sim.vcd=false || fail 'register / tuple mux'
echo "PASS: all tuple-port call-site regressions"
