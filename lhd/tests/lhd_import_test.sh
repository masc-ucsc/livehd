#!/bin/bash
# This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#
# Task 1m — `pub` exports + `import()` (the LiveHD docs):
#  1. two-invocation flow: compile the exporter into an ln: dir (manifest
#     pub index + `<unit>.__pub` wrapper), then compile an importer against it
#     (pub-tuple values/bundles, lambda field calls inside a comb, `ln:` url
#     import, `equals` tree-url identity — all comptime-verified);
#  2. same-invocation multi-file convergence in the worst file order
#     (iterate-until-converged, incl. a 3-deep import chain);
#  3. failure modes: missing unit, true import cycle (no-progress), and a
#     pub value that is not comptime-foldable;
#  4. liveness: a dead-branch import of a missing unit is NOT an error;
#  5. an ln: manifest carries the io metadata a pre-elaborated import needs
#     (defaulted input, exact bounds past an i64, multi-dimensional dims).

set -u

LHD=lhd/lhd
W="${TEST_TMPDIR:-/tmp/lhd_import_$$}"
mkdir -p "$W"

fail() {
  echo "FAIL: $*" >&2
  exit 1
}

# ── fixtures ──────────────────────────────────────────────────────────────────
cat > "$W/explib.prp" <<'EOF'
pub const magic = 3*4
pub const cfg = (const gain=2, const shift=1)
pub comb add1(a:U8) -> (r:U9) { r = a + 1 }
const local_only = 7
EOF

cat > "$W/consumer.prp" <<'EOF'
const b = import("explib")
cassert(b.magic == 12)
cassert(b.cfg.gain == 2)
const bar2 = import("ln:explib.add1")
comb main(x:U8) -> (y:U9) {
  y = b.add1(a=x)
}
cassert(b.add1 equals bar2)
cassert(bar2(a=3) == 4)
EOF

# ── 1. two-invocation: compile exporter, import from the ln: dir ────────────
"$LHD" compile "$W/explib.prp" --emit-dir ln:"$W/explib_ln/" --workdir "$W/w1" -q --result-json "$W/r1.json" \
  || fail "exporter compile failed: $(cat "$W/r1.json" 2>/dev/null)"
grep -q '"status":"pass"' "$W/r1.json" || fail "exporter result not pass: $(cat "$W/r1.json")"

MAN="$W/explib_ln/manifest.json"
[ -f "$MAN" ] || fail "no manifest emitted"
grep -q '"name":"explib.__pub"' "$MAN" || fail "manifest misses the __pub wrapper unit: $(cat "$MAN")"
grep -q '"unit_kind":"pub"' "$MAN" || fail "wrapper unit_kind missing: $(cat "$MAN")"
grep -q '"name":"magic","kind":"value"' "$MAN" || fail "pub index misses value entry: $(cat "$MAN")"
grep -q '"name":"add1","kind":"comb","url":"ln:explib.add1"' "$MAN" || fail "pub index misses lambda url: $(cat "$MAN")"
grep -q '"name":"local_only"' "$MAN" && fail "non-pub const leaked into the pub index: $(cat "$MAN")"

"$LHD" compile "$W/consumer.prp" ln:"$W/explib_ln" \
   --set upass.verifier_pass=4 --set upass.verifier_fail=0 --set upass.tolg=false \
  --workdir "$W/w2" -q --result-json "$W/r2.json" \
  || fail "two-invocation import failed: $(cat "$W/r2.json" 2>/dev/null)"
grep -q '"status":"pass"' "$W/r2.json" || fail "importer result not pass: $(cat "$W/r2.json")"

# ── 2. same-invocation, worst order (importer first → round 2 resolves) ───────
"$LHD" compile "$W/consumer.prp" "$W/explib.prp" \
   --set upass.verifier_pass=4 --set upass.verifier_fail=0 --set upass.tolg=false \
  --workdir "$W/w3" -q --result-json "$W/r3.json" \
  || fail "same-invocation worst-order import failed: $(cat "$W/r3.json" 2>/dev/null)"
grep -q '"status":"pass"' "$W/r3.json" || fail "worst-order result not pass: $(cat "$W/r3.json")"

# 3-deep chain, worst order: a imports b imports c.
cat > "$W/chain_a.prp" <<'EOF'
const m = import("chain_b")
pub const top_val = m.mid_val + 1
cassert(top_val == 22)
EOF
cat > "$W/chain_b.prp" <<'EOF'
const base = import("chain_c")
pub const mid_val = base.base_val * 2 + 1
EOF
cat > "$W/chain_c.prp" <<'EOF'
pub const base_val = 10
EOF
"$LHD" compile "$W/chain_a.prp" "$W/chain_b.prp" "$W/chain_c.prp" \
   --set upass.verifier_pass=1 --set upass.verifier_fail=0 --set upass.tolg=false \
  --workdir "$W/w4" -q --result-json "$W/r4.json" \
  || fail "3-deep chain failed: $(cat "$W/r4.json" 2>/dev/null)"
grep -q '"status":"pass"' "$W/r4.json" || fail "chain result not pass: $(cat "$W/r4.json")"

# ── 3. failure modes ──────────────────────────────────────────────────────────
# Missing unit: hard error naming the import string. (a single-file
# compile now discovers sibling .prp sources from the importing file's own
# directory, so the unit must GENUINELY have no file anywhere — not merely be
# unlisted. `explib.prp` sits next to consumer.prp and is now auto-discovered.)
cat > "$W/orphan.prp" <<'EOF'
const z = import("truly_absent_unit")
cassert(z.v == 1)
EOF
"$LHD" compile "$W/orphan.prp" --workdir "$W/w5" -q --result-json "$W/r5.json" 2>/dev/null
[ $? -ne 0 ] || fail "missing-unit import must exit non-zero"
grep -q 'unresolved import' "$W/r5.json" || fail "expected unresolved-import error: $(cat "$W/r5.json")"

# True cycle: both files block every round → no-progress error.
cat > "$W/cyc_a.prp" <<'EOF'
const x = import("cyc_b")
pub const va = 1
EOF
cat > "$W/cyc_b.prp" <<'EOF'
const y = import("cyc_a")
pub const vb = 2
EOF
"$LHD" compile "$W/cyc_a.prp" "$W/cyc_b.prp" --workdir "$W/w6" -q --result-json "$W/r6.json" 2>/dev/null
[ $? -ne 0 ] || fail "import cycle must exit non-zero"
grep -q 'blocked on unresolved import' "$W/r6.json" || fail "expected no-progress error: $(cat "$W/r6.json")"

# The terminal-facing diagnostic stays compact even when a design has many
# available units. The complete catalog is structured machine context and is
# therefore present only in the JSON diagnostic rendering.
"$LHD" compile "$W/cyc_a.prp" "$W/cyc_b.prp" --workdir "$W/w6p" --diag-fmt pretty \
  >"$W/r6p.out" 2>"$W/r6p.err"
[ $? -ne 0 ] || fail "pretty import cycle must exit non-zero"
grep -q '2 units are available (use --diag-fmt json for the full list)' "$W/r6p.err" \
  || fail "pretty import diagnostic lacks the compact unit summary: $(cat "$W/r6p.err")"
grep -q 'available units: cyc_a, cyc_b' "$W/r6p.err" \
  && fail "pretty import diagnostic leaked the full unit catalog: $(cat "$W/r6p.err")"

"$LHD" compile "$W/cyc_a.prp" "$W/cyc_b.prp" --workdir "$W/w6j" --diag-fmt json \
  >"$W/r6j.out" 2>"$W/r6j.err"
[ $? -ne 0 ] || fail "JSON import cycle must exit non-zero"
grep -q '"available_unit_count":"2"' "$W/r6j.err" \
  || fail "JSON import diagnostic lacks its unit count: $(cat "$W/r6j.err")"
grep -q '"available_units":"cyc_a,cyc_b"' "$W/r6j.err" \
  || fail "JSON import diagnostic lacks the full unit catalog: $(cat "$W/r6j.err")"

# Non-foldable pub value: rejected when the EXPORTING file elaborates.
# (A register read is runtime-valued at file scope — never a comptime constant.)
printf 'reg r:U4 = 0\npub const bad = r\n' > "$W/nf.prp"
"$LHD" compile "$W/nf.prp" --emit-dir ln:"$W/nf_ln/" --workdir "$W/w7" -q --result-json "$W/r7.json" 2>/dev/null
[ $? -ne 0 ] || fail "non-foldable pub value must exit non-zero"
grep -q 'not comptime-foldable' "$W/r7.json" || fail "expected pub-not-comptime error: $(cat "$W/r7.json")"

# Unknown-bit (4-state) pub values ARE foldable constants: SV packages export
# X-bearing params (e.g. `?`-pattern encodings), so `0sb?` must be accepted.
printf 'pub const xish = 0sb?\n' > "$W/nfx.prp"
"$LHD" compile "$W/nfx.prp" --emit-dir ln:"$W/nfx_ln/" --workdir "$W/w7x" -q --result-json "$W/r7x.json" 2>/dev/null
[ $? -eq 0 ] || fail "unknown-bit pub value must be accepted: $(cat "$W/r7x.json")"

# Ambiguous unit across two ln: inputs (§2): importing it errors, but a
# non-imported collision is tolerated.
mkdir -p "$W/dupA" "$W/dupB"
printf 'pub const v = 1\n' > "$W/dupA/dup.prp"
printf 'pub const v = 2\n' > "$W/dupB/dup.prp"
"$LHD" compile "$W/dupA/dup.prp" --emit-dir ln:"$W/dupA_ln/" --workdir "$W/w8a" -q 2>/dev/null
"$LHD" compile "$W/dupB/dup.prp" --emit-dir ln:"$W/dupB_ln/" --workdir "$W/w8b" -q 2>/dev/null
printf 'const b = import("dup")\ncassert(b.v == 1)\n' > "$W/imp_dup.prp"
"$LHD" compile "$W/imp_dup.prp" ln:"$W/dupA_ln" ln:"$W/dupB_ln"  --set upass.tolg=false \
  --workdir "$W/w8" -q --result-json "$W/r8.json" 2>/dev/null
[ $? -ne 0 ] || fail "ambiguous import must exit non-zero"
grep -q 'ambiguous import' "$W/r8.json" || fail "expected ambiguity error: $(cat "$W/r8.json")"
# Same two inputs, but nobody imports `dup` → tolerated.
printf 'const k = 5\ncassert(k == 5)\n' > "$W/no_imp.prp"
"$LHD" compile "$W/no_imp.prp" ln:"$W/dupA_ln" ln:"$W/dupB_ln"  --set upass.tolg=false \
  --workdir "$W/w8c" -q --result-json "$W/r8c.json" 2>/dev/null \
  || fail "non-imported collision must be tolerated: $(cat "$W/r8c.json" 2>/dev/null)"
grep -q '"status":"pass"' "$W/r8c.json" || fail "non-imported collision should pass: $(cat "$W/r8c.json")"

# ── 4. mod instantiation through an import tuple → Sub instance + Verilog ────
cat > "$W/modlib.prp" <<'EOF'
pub mod scale(a:U8) -> (r:U9@[1]) { reg racc:U9 = 0; r = racc; racc = a + a }
EOF
cat > "$W/modcons.prp" <<'EOF'
const lib = import("modlib")
mod top(x:U8) -> (y:U9@[1]) {
  y = lib.scale(a=x)
}
EOF
"$LHD" compile "$W/modcons.prp" "$W/modlib.prp" --top modcons.top \
  --emit verilog:"$W/modc.v" --workdir "$W/w9" -q --result-json "$W/r9.json" \
  || fail "mod-via-import lowering failed: $(cat "$W/r9.json" 2>/dev/null)"
grep -q '"status":"pass"' "$W/r9.json" || fail "mod-via-import result not pass: $(cat "$W/r9.json")"
# The instance TYPE is the FLAT Verilog module name `scale`; its instance NAME
# still embeds the hierarchical graph name (`\u_modlib.scale_…`).
grep -qE '^scale .*u_' "$W/modc.v" || fail "expected a scale Sub instance: $(cat "$W/modc.v")"

# ── 5. liveness: a dead-branch import never resolves (and never errors) ──────
cat > "$W/dead.prp" <<'EOF'
const use_ext = false
if use_ext {
  const b = import("missing_unit")
  cassert(b.x == 1)
}
cassert(true)
EOF
"$LHD" compile "$W/dead.prp"  --set upass.tolg=false --workdir "$W/w8" -q --result-json "$W/r8.json" \
  || fail "dead-branch import must not error: $(cat "$W/r8.json" 2>/dev/null)"
grep -q '"status":"pass"' "$W/r8.json" || fail "dead-branch result not pass: $(cat "$W/r8.json")"

# ── 6. 2j: closure-capture of an imported read-only tuple ────────────────────
# Nested and top-level combs reference outer-scope names bound to an imported
# tuple. func_extract snapshots the import into each extracted body, so the
# imported value-field / scalar reads fold INSIDE the extracted unit — the
# import-aware half of the closure-capture rule.
cat > "$W/caplib.prp" <<'EOF'
pub const cfg = (const gain=3, const offset=5)
pub const k = 100
EOF
cat > "$W/capuse.prp" <<'EOF'
const lib = import("caplib")
comb outer(x:U8) -> (r:U12) {                       // NESTED comb captures lib
  comb inner(y:U8) -> (r2:U12) { r2 = y * lib.cfg.gain + lib.cfg.offset }
  r = inner(y=x)
}
comb apply(x:U8) -> (r:U12) { r = x * lib.cfg.gain + lib.cfg.offset }  // tuple value
comb addk(x:U8)  -> (r:U9)  { r = x + lib.k }                          // scalar const
cassert(outer(x=10) == 35)
cassert(apply(x=2)  == 11)
cassert(addk(x=5)   == 105)
EOF
# same-invocation, worst order (importer first → capture resolves after a retry)
"$LHD" compile "$W/capuse.prp" "$W/caplib.prp" \
   --set upass.verifier_pass=3 --set upass.verifier_fail=0 --set upass.tolg=false \
  --workdir "$W/w10" -q --result-json "$W/r10.json" \
  || fail "2j capture (same-invocation) failed: $(cat "$W/r10.json" 2>/dev/null)"
grep -q '"status":"pass"' "$W/r10.json" || fail "2j capture same-invocation not pass: $(cat "$W/r10.json")"
# two-invocation: capture an imported tuple from a pre-elaborated ln: dir
"$LHD" compile "$W/caplib.prp" --emit-dir ln:"$W/caplib_ln/" --workdir "$W/w11" -q \
  || fail "2j capture exporter compile failed"
"$LHD" compile "$W/capuse.prp" ln:"$W/caplib_ln" \
   --set upass.verifier_pass=3 --set upass.verifier_fail=0 --set upass.tolg=false \
  --workdir "$W/w12" -q --result-json "$W/r12.json" \
  || fail "2j capture (two-invocation) failed: $(cat "$W/r12.json" 2>/dev/null)"
grep -q '"status":"pass"' "$W/r12.json" || fail "2j capture two-invocation not pass: $(cat "$W/r12.json")"

# A pre-elaborated ln: import skips upass.ssa, so its manifest io_meta is all a
# caller sees of a port: a defaulted input (`hd`), the exact bounds of a port
# past an i64 (`wmin`/`wmax`) and the inner dims of a multi-dimensional output
# (`dims`) must ride it, or the importer binds nothing to an omitted `b`, lets
# a too-wide argument through, and reads a packed row as one element. The
# importer equals the same design compiled from source (same file path, so
# the assert messages match).
mkdir -p "$W/iom"
cat > "$W/iom/iolib.prp" <<'EOF'
pub comb dflt(a:U8, b:U8 = 3) -> (y:U9) { y = a + b }
pub comb big(a:Unsigned(max=100000000000000000000)) -> (y:Unsigned(max=100000000000000000000)) { y = a }
pub comb grid(a:U4) -> (r:[2][4]U8) {
  for i in 0..<2 {
    for j in 0..<4 {
      r[i][j] = a + i * 4 + j
    }
  }
}
EOF
iom_use() {  # IMPORT_PREFIX W_TYPE
  cat > "$W/iom/use.prp" <<EOF
const dflt = import("$1iolib.dflt")
const big = import("$1iolib.big")
const grid = import("$1iolib.grid")
pub mod use(x:U8, w:$2, i:U1, j:U2) -> (d:U9@[0], z:Unsigned(max=100000000000000000000)@[0], o:U8@[0], p:U8@[0]) {
  d = dflt(a=x)
  z = big(a=w)
  const t = grid(a=x#[0..<4])
  o = t[1][2]
  p = t[i][j]
}
EOF
}
iom_use "" "Unsigned(max=100000000000000000000)"
"$LHD" compile "$W/iom/iolib.prp" "$W/iom/use.prp" --top use --emit-dir lg:"$W/iom/lg_src" -q \
  --result-json "$W/iom/r1.json" >/dev/null || fail "io-meta source compile failed: $(cat "$W/iom/r1.json" 2>/dev/null)"
"$LHD" compile "$W/iom/iolib.prp" --emit-dir ln:"$W/iom/ln/" --workdir "$W/iom/w" -q \
  --result-json "$W/iom/r2.json" >/dev/null || fail "io-meta exporter compile failed: $(cat "$W/iom/r2.json" 2>/dev/null)"
iom_use "ln:" "Unsigned(max=100000000000000000000)"
"$LHD" compile "$W/iom/use.prp" ln:"$W/iom/ln" --emit-dir lg:"$W/iom/lg_ln" -q --result-json "$W/iom/r3.json" >/dev/null \
  || fail "io-meta importer over the ln: dir failed: $(cat "$W/iom/r3.json" 2>/dev/null)"
[ "$("$LHD" tool diff "lg:$W/iom/lg_src" "lg:$W/iom/lg_ln" --structural -q)" = identical ] \
  || fail "io-meta importer over the ln: dir differs from the source compile"
iom_use "ln:" "Unsigned(bits=67)"
"$LHD" compile "$W/iom/use.prp" ln:"$W/iom/ln" -q --result-json "$W/iom/r4.json" >/dev/null 2>&1 \
  && fail "a too-wide argument into an ln:-imported port past an i64 compiled"
grep -q 'may not fit its declared range \[0, 100000000000000000000\]' "$W/iom/r4.json" \
  || fail "the ln: import lost the exact port bound: $(cat "$W/iom/r4.json")"

# The config wrapper needs params before it can publish the reset
# record. The consumer uses both that record and a computed array size.
mkdir -p "$W/late"
cat > "$W/late/params.prp" <<'EOF'
pub type Table = (cfg:U4, addr:U4)
pub comb read(table:Table) -> (out:U4) { out = table.addr | table.cfg }
pub comb params(n=2) -> (cfg) { cfg = (const channels=n, const ways=n+1) }
pub const defaults = params()
EOF
cat > "$W/late/config.prp" <<'EOF'
const p = import("params")
pub const index = p.defaults.ways
pub type State = (pmp:p.Table, other:U4)
pub const initial:State = (pmp=(cfg=0, addr=3), other=0)
EOF
cat > "$W/late/consumer.prp" <<'EOF'
const p = import("params")
const c = import("config")
pub mod consumer(clock:Clock, reset:Reset, x:U4) -> (y:U4@[], z:U4@[]) {
  reg state:c.State:[reset_pin=reset] = c.initial
  y = p.read(table=state.pmp)
  state.pmp.addr = x
  comptime const C = p.params(n=4)
  reg cells:[C.channels]U4 = nil
  z = cells[c.index]
  cells[c.index] = x
}
EOF
"$LHD" compile "$W/late/consumer.prp" --top consumer --workdir "$W/late/good" -q \
  || fail "pending import lost a nested record or its computed array dimension"
sed 's/C.channels/x+1/' "$W/late/consumer.prp" > "$W/late/bad.prp"
"$LHD" compile "$W/late/bad.prp" --top consumer --workdir "$W/late/bad" -q \
  --result-json "$W/late/error.json" >/dev/null 2>&1 && fail "accepted a runtime array size after retry"
grep -q 'not a compile-time value' "$W/late/error.json" || fail "lost array dimension diagnostic after retry"
sed 's/table=state.pmp/table=x/' "$W/late/consumer.prp" > "$W/late/badtuple.prp"
"$LHD" compile "$W/late/badtuple.prp" --top consumer --workdir "$W/late/badtuple" -q \
  --result-json "$W/late/tuple.json" >/dev/null 2>&1 && fail "accepted a scalar as a record after retry"
grep -q 'has no known fields' "$W/late/tuple.json" || fail "lost record diagnostic after retry"

# A specialized child can see its port type one import round before
# the exporting package has published the nested default value.
mkdir -p "$W/defaults"
cat > "$W/defaults/a.prp" <<'EOF'
pub type Q = (valid:U1, key:U8)
pub const idle:Q = (key=5, valid=1)
EOF
cat > "$W/defaults/m.prp" <<'EOF'
const a = import("a")
pub type T = (accepted:U1, snp:a.Q)
pub const idle:T = (accepted=0, snp=a.idle)
EOF
cat > "$W/defaults/ch.prp" <<'EOF'
const m = import("m")
pub mod Child<N=2>(k:U1, remote:m.T=m.idle) -> (v:U1@[], x:U8@[]) {
  v = remote.accepted & k
  x = remote.snp.key
}
EOF
cat > "$W/defaults/t.prp" <<'EOF'
const Child = import("ch.Child")
pub mod Parent(k:U1) -> (v:U1@[], x:U8@[]) {
  const child = Child<N=2>(k)
  v = child.v
  x = child.x
}
test Parent.check {
  mut d = Parent
  d.k = 1
  step
  assert(d.v == 0)
  assert(d.x == 5)
}
EOF
"$LHD" sim "$W/defaults/t.prp" --workdir "$W/defaults/good" -q || fail "nested imported default"
sed -i.orig 's/remote:m.T=m.idle/remote:m.T=(accepted=k,snp=m.idle.snp)/' "$W/defaults/ch.prp"
"$LHD" compile "$W/defaults/t.prp" --top Parent --workdir "$W/defaults/bad" --result-json "$W/defaults/bad.json" -q \
  >/dev/null 2>&1 && fail "accepted runtime input as a default"
grep -q 'reads the runtime input' "$W/defaults/bad.json" || fail "lost nonconstant default diagnostic after retry"

# Nested records can materialize before their imported constants. Only
# the completed walk knows which array fields have actually been set.
mkdir -p "$W/fields"
cat >"$W/fields/Line.prp" <<'EOF'
pub type Key=U8
pub type Query=(valid:U1,key:Key)
pub const idle:Query=(valid=0,key=0)
EOF
cat >"$W/fields/Msg.prp" <<'EOF'
const line=import("Line")
pub const cmd:U7=7
pub type Req=(op:U7,key:line.Key,valid:U1)
pub type Port=(req:Req,ready:U1,done:line.Query)
pub mod Consume(data:[2]Port)->(ops:[2]U7@[],ok:U2@[]) {
  for i in 0..<2 {
    ops[i]=data[i].req.op
    ok#[i]=data[i].req.valid & data[i].ready
  }
}
pub const quiet:Port=(done=line.idle,ready=0,req=(key=0,op=0,valid=0))
EOF
cat >"$W/fields/Mixed.prp" <<'EOF'
const msg=import("Msg")
pub mod Op(valid:U2,key:U8)->(ops:[2]U7@[], ok:U2@[]) {
  wire io:(a:U8,dead:U16)=nil
  io.a=key
  mut ports:[2]msg.Port=nil
  for i in 0..<2 {
    ports[i]=msg.quiet
    ports[i].req=(op=msg.cmd, key=io.a, valid=valid#[i])
    ports[i].ready=1
  }
  const c=msg.Consume(data=ports)
  ops=c.ops
  ok=c.ok
}
EOF
"$LHD" compile "$W/fields/Mixed.prp" --top Op --workdir "$W/fields/build" -q \
  --emit diagnostics:"$W/fields/report" >/dev/null || fail "imported record array"
grep -q 'io.dead' "$W/fields/report" || fail "lost unused wire field after import retry"
if grep -q 'ports\.' "$W/fields/report"; then
  fail "spurious unused array field before import retry"
fi

echo "PASS: pub/import flows (two-invocation, worst-order convergence, chain, cycle/missing/non-foldable errors, dead-branch liveness, 2j closure-capture of imported tuple, ln: io metadata)"
