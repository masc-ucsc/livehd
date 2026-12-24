#!/bin/bash
# This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#
# The Pyrope library inside lhd (`import("prp/<module>")`): found from any
# directory, cached cold and warm, never listed as a file, and ahead of a
# directory of the design with the reserved name.

set -u

LHD="$(pwd)/lhd/lhd"
W="${TEST_TMPDIR:-/tmp/lhd_prp_library_$$}/lib"
mkdir -p "$W/sub/dir"

fail() { echo "FAIL: $*" >&2; exit 1; }

cat > "$W/sub/dir/ring.prp" <<'EOF'
const q = import("prp/cursor")
comptime const rob = (const depth=160, const id=1)
pub mod ring(index:Unsigned(max=159), phase:U1, n:Unsigned(max=8), head:Unsigned(max=159), head_phase:U1)
  -> (next:U8@[], next_phase:U1@[], used:U8@[], full:Bool@[]) {
  const p = q.at<rob>(index=index, phase=phase)
  const h = q.at<rob>(index=head, phase=head_phase)
  const r = q.advance<rob>(p=p, n=n)
  next       = r.index
  next_phase = r.phase
  used       = q.distance<rob>(head=h, p=p)
  full       = q.full<rob>(head=h, tail=p)
}
EOF

# The same ring by hand. An index of 160 or more is outside the ports' type.
cat > "$W/ring_ref.v" <<'EOF'
module ring(input [7:0] index, input phase, input [3:0] n, input [7:0] head, input head_phase,
            output [7:0] next, output next_phase, output [7:0] used, output full);
  wire [8:0] sum    = index + n;
  wire       wraps  = sum >= 9'd160;
  assign next       = wraps ? sum - 9'd160 : sum;
  assign next_phase = phase ^ wraps;
  assign full       = index == head && phase != head_phase;
  assign used       = full ? 8'd160 : index >= head ? index - head : 9'd160 + index - head;
endmodule
EOF

# ── From another directory, cold and warm ────────────────────────────────────
cd "$W/sub" || fail "no work directory"
compile() {  # OUT [args]
  local out=$1
  shift
  "$LHD" compile dir/ring.prp --top ring --emit "verilog:$out.v" --result-json "$out.json" "$@" > "$out.log" 2>&1
}
compile "$W/cold" --workdir "$W/wd" || fail "the library does not compile: $(cat "$W/cold.log")"
compile "$W/warm" --workdir "$W/wd" || fail "the warm compile failed: $(cat "$W/warm.log")"
cmp -s "$W/cold.v" "$W/warm.v" || fail "the warm compile changed the netlist"
if grep -qE '[^/]/[^/]|%' <(sed 's://.*$::; s:/\*[^*]*\*/::g' "$W/cold.v"); then
  fail "a cursor needs no divider or modulo: $(cat "$W/cold.v")"
fi

# ── A module of the library is not a file ────────────────────────────────────
grep -q 'lhd:/' "$W/cold.json" && fail "the result lists a library module as a file: $(cat "$W/cold.json")"
"$LHD" compile dir/ring.prp --top ring --depfile "$W/ring.d" --emit "verilog:$W/dep.v" > "$W/dep.log" 2>&1 || fail "--depfile: $(cat "$W/dep.log")"
[ "$(sed 's/^[^:]*: *//' "$W/ring.d")" = "dir/ring.prp" ] || fail "the depfile must list the design's own file only: $(cat "$W/ring.d")"

# ── Equivalent to the hand-written ring ──────────────────────────────────────
"$LHD" lec --set formal.effort=proof --impl "pyrope:$W/sub/dir/ring.prp" --ref "verilog:$W/ring_ref.v" --top ring \
  --workdir "$W/lec" > "$W/lec.log" 2>&1 || fail "not equivalent to the hand-written ring: $(tail -20 "$W/lec.log")"
grep -q '"verdict":"proven-full"' "$W/lec.log" || fail "the equivalence is not a full proof: $(tail -3 "$W/lec.log")"

# ── A property of the library, proved over every state ───────────────────────
cat > "$W/sub/dir/prop.prp" <<'EOF'
const q = import("prp/cursor")
comptime const rob = (const depth=12, const id=1)
pub mod prop(index:q.Index<rob>, phase:U1, n:q.Count<rob>) -> (ok:Bool@[]) {
  const p = q.at<rob>(index=index, phase=phase)
  const r = q.advance<rob>(p=p, n=n)
  ok = q.distance<rob>(head=p, p=r) == n and q.retreat<rob>(p=r, n=n).index == index
  assert(ok)
}
EOF
"$LHD" formal verify "pyrope:$W/sub/dir/prop.prp" --top prop --workdir "$W/fv" > "$W/fv.log" 2>&1 || fail "formal verify: $(tail -5 "$W/fv.log")"

# ── Emitted Pyrope compiles again to the same queue ──────────────────────────
cat > "$W/sub/dir/fifo.prp" <<'EOF'
const q = import("prp/cursor")
comptime const rob = (const depth=5, const id=1)
mod tail_of(clock:Clock, reset:Reset, push:Bool) -> (p:q.Cursor<rob>@[]) {
  reg r:q.Cursor<rob> = q.at<rob>(index=0, phase=0)
  p = r
  if push { r = q.advance<rob>(p=r, n=1) }
}
pub mod fifo(clock:Clock, reset:Reset, push:Bool, d:U8, pop:Bool) -> (v:Bool@[], o:U8@[], n:q.Count<rob>@[], full:Bool@[]) {
  reg mem:[rob.depth]U8 = nil
  reg head:q.Cursor<rob> = q.at<rob>(index=0, phase=0)
  wire take:Bool
  const tail = tail_of(clock, reset, push=take)
  v    = !q.empty<rob>(head=head, tail=tail)
  full = q.full<rob>(head=head, tail=tail)
  n    = q.distance<rob>(head=head, p=tail)
  o    = mem[head.index]
  take = push and !full
  if take { mem[tail.index] = d }
  if pop and v { head = q.advance<rob>(p=head, n=1) }
}
EOF
"$LHD" compile dir/fifo.prp --top fifo --emit "verilog:$W/fifo.v" --emit-dir "pyrope:$W/again" --workdir "$W/wde" > "$W/e.log" 2>&1 || fail "fifo: $(cat "$W/e.log")"
grep -q 'template-not-emitted' "$W/e.log" && fail "a warning about a template of the library: $(cat "$W/e.log")"
[ -e "$W/again/prp_cursor.prp" ] && fail "a library file without a unit was written"
"$LHD" compile "$W/again/fifo.prp" --top fifo --emit "verilog:$W/again.v" --workdir "$W/wdf" > "$W/f.log" 2>&1 || fail "the emitted Pyrope does not compile: $(cat "$W/f.log")"
"$LHD" lec --impl "pyrope:$W/again/fifo.prp" --ref "pyrope:$W/sub/dir/fifo.prp" --top fifo --workdir "$W/lece" > "$W/lece.log" 2>&1 \
  || fail "the emitted Pyrope is another queue: $(tail -3 "$W/lece.log")"

# ── A certificate of a memory with a cursor-like index ───────────────────────
cat > "$W/sub/dir/pick.prp" <<'EOF'
pub mod pick(clock:Clock, i:U3, j:Unsigned(max=4), d:U8) -> (o:U8@[], p:U8@[]) {
  reg mem:[5]U8 = 0
  o = mem[(i + 1)%5]
  p = mem[(j#[0..] + 1)%5]
  mem[0] = d
}
EOF
"$LHD" compile dir/pick.prp --top pick --emit-dir "lean:$W/lean" --workdir "$W/wdl" > "$W/lean.log" 2>&1 || fail "no certificate: $(cat "$W/lean.log")"

# ── The reserved name wins over ./prp, and says so ───────────────────────────
mkdir -p "$W/shadow/prp"
cp "$W/sub/dir/ring.prp" "$W/shadow/ring.prp"
echo 'pub comb at(a:U8) -> (r:U8) { r = a }' > "$W/shadow/prp/cursor.prp"
cd "$W/shadow" || fail "no shadow directory"
for pass in cold warm; do
  "$LHD" compile ring.prp --top ring --workdir "$W/wds" --emit "verilog:$W/s.v" > "$W/s.log" 2>&1 || fail "$pass: ./prp was used: $(cat "$W/s.log")"
  grep -q 'import-prp-shadow' "$W/s.log" || fail "$pass: no warning about the unused ./prp/cursor.prp: $(cat "$W/s.log")"
done
cmp -s "$W/cold.v" "$W/s.v" || fail "./prp/cursor.prp changed the design"

# ── One unit name, one source ────────────────────────────────────────────────
if "$LHD" compile ring.prp prp/cursor.prp --top ring --workdir "$W/wdc" > "$W/c.log" 2>&1; then
  fail "the design's own prp/cursor was accepted next to the library's"
fi
grep -q 'rename that directory of the design' "$W/c.log" || fail "no hint for the name clash: $(cat "$W/c.log")"

echo "PASS: the library modules inside lhd"
