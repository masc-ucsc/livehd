#!/bin/bash
# This file is distributed under the BSD 3-Clause License. See LICENSE for details.
# docs/opt_loop_incr.md L8 focused acceptance: cache gating/telemetry,
# exact comment-only Tier-B reuse, semantic invalidation, corruption recovery,
# structural warm==cold, and ghost-definition elimination.

set -u

LHD=lhd/lhd
W="${TEST_TMPDIR:-/tmp/lhd_compile_cache_$$}"
mkdir -p "$W/src"

# The compile tenant must coexist with the already-landed flat cache/build
# tenants until the shared L7 substrate migrates them. Treat these as owned by
# abc, formal, and sim and prove compile never clears or rewrites them.
mkdir -p "$W/w/abc_cache" "$W/w/sim"
printf 'abc-owned\n' > "$W/w/abc_cache/owner"
printf 'formal-owned\n' > "$W/w/formal_cache.json"
printf 'sim-owned\n' > "$W/w/sim/owner"

fail() {
  echo "FAIL: $*" >&2
  exit 1
}

cat > "$W/src/leaf.prp" <<'EOF'
pub comb add1(a:U8) -> (r:U9) { r = a + 1 }
EOF
cat > "$W/src/side.prp" <<'EOF'
pub comb twice(a:U8) -> (r:U9) { r = a + a }
EOF
cat > "$W/src/top.prp" <<'EOF'
const leaf = import("leaf")
const side = import("side")
mod top(x:U8) -> (y:U9@[]) { y = leaf.add1(a=x) }
EOF

compile() {
  local result=$1
  shift
  "$LHD" compile "$W/src/top.prp" --top top --emit-dir "lg:$W/lg" --emit-dir "verilog:$W/v" --workdir "$W/w" \
    -q --result-json "$result" "$@" || fail "compile failed: $(cat "$result" 2>/dev/null)"
}

compile_lg_only() {
  local result=$1 out=$2
  "$LHD" compile "$W/src/top.prp" --top top --emit-dir "lg:$out" --workdir "$W/w" \
    -q --result-json "$result" || fail "lg-only compile failed: $(cat "$result" 2>/dev/null)"
}

field() {
  python3 - "$1" "$2" <<'PY'
import json, sys
with open(sys.argv[1]) as f:
    value = json.load(f)
for key in sys.argv[2].split('.'):
    value = value[key]
print(str(value).lower() if isinstance(value, bool) else value)
PY
}

has_phase() {
  python3 - "$1" "$2" <<'PY'
import json, sys
with open(sys.argv[1]) as f:
    data = json.load(f)
raise SystemExit(0 if any(p.get("name") == sys.argv[2] for p in data.get("phases", [])) else 1)
PY
}

inode() {
  python3 - "$1" <<'PY'
import os, sys
print(os.stat(sys.argv[1]).st_ino)
PY
}

# Cold: both closure files parse/lower and the exact shared-layout artifacts land.
compile "$W/cold.json"
[ "$(field "$W/cold.json" incremental.compile.enabled)" = true ] || fail "cache not enabled with named workdir"
[ "$(field "$W/cold.json" incremental.compile.misses)" = 3 ] || fail "cold closure did not report three misses"
has_phase "$W/cold.json" pass.upass || fail "cold compile skipped upass"
SCOPE="$W/w/incr/scopes/compile/top"
[ -f "$SCOPE/inventory.json" ] || fail "scope inventory missing"
[ -n "$(find "$SCOPE/ln" -name tree.bin -print -quit)" ] || fail "Tier-A per-unit LNAST cache missing"
[ -f "$SCOPE/lg/graph_inventory.json" ] || fail "Tier-B inventory missing"
cp -R "$W/lg" "$W/cold_lg" || fail "could not preserve the cold lg reference"
ls "$W/v/"*.v >/dev/null 2>&1 || fail "cold compile emitted no verilog"
grep -q 'input.*clock' "$W/v/"*.v && fail "combinational leaf unexpectedly clocked its parent"
# Capture-then-validate: a here-doc fed from a failed $(python3 ...) would set
# both names empty and every later inode-stability assertion would compare
# directory-inode==directory-inode (vacuously green).
SNAPSHOT_NAMES=$(python3 - "$SCOPE/inventory.json" <<'PY'
import json, sys
units = {u["name"]: u for u in json.load(open(sys.argv[1]))["units"]}
print(units["leaf"]["snapshot"], units["side"]["snapshot"])
PY
) || fail "could not read snapshot names from the inventory"
read -r LEAF_SNAPSHOT SIDE_SNAPSHOT <<<"$SNAPSHOT_NAMES"
[ -n "$LEAF_SNAPSHOT" ] && [ -n "$SIDE_SNAPSHOT" ] || fail "inventory reported empty snapshot names"
SIDE_SNAPSHOT_INODE=$(inode "$SCOPE/pyrope/$SIDE_SNAPSHOT") || fail "missing side snapshot"
LEAF_LNAST_INODE=$(inode "$SCOPE/ln/${LEAF_SNAPSHOT%.prp}/tree.bin") || fail "missing leaf compact LNAST"

# Byte-identical warm run: no parser redo and no lower/recipe/formal work.
INVENTORY_INODE=$(inode "$SCOPE/inventory.json") || fail "missing cold inventory"
compile "$W/warm.json"
[ "$(inode "$SCOPE/inventory.json")" = "$INVENTORY_INODE" ] || fail "warm compile republished identical inventory"
[ "$(field "$W/warm.json" incremental.compile.misses)" = 0 ] || fail "warm compile reported a miss"
[ "$(field "$W/warm.json" incremental.compile.hits)" -ge 6 ] || fail "warm compile did not restore parse+graph units"
has_phase "$W/warm.json" pass.upass && fail "warm compile reran upass"
has_phase "$W/warm.json" lnast.tolg && fail "warm compile reran tolg"
[ "$("$LHD" tool diff "lg:$W/cold_lg" "lg:$W/lg" --structural -q)" = identical ] || fail "warm lg is not structurally identical to cold"

# A graph consumer can restore a byte-identical design without opening source
# trees. The dependency file must still list the transitive inputs in full.
for stage in cold warm; do
  "$LHD" compile "$W/src/top.prp" --top top --emit-dir "verilog:$W/lazy_v" \
    --workdir "$W/lazy_w" --set compile.lnast_fmt=false --depfile "$W/lazy_$stage.d" \
    --result-json "$W/lazy_$stage.json" -q || fail "deferred source compile ($stage)"
  has_phase "$W/lazy_$stage.json" compile.cache.load_source_trees && fail "$stage compile decoded redundant source trees"
done
has_phase "$W/lazy_warm.json" pass.upass && fail "warm graph consumer re-elaborated"
[ "$(field "$W/lazy_warm.json" incremental.compile.misses)" = 0 ] || fail "warm graph consumer reparsed"
cmp "$W/lazy_cold.d" "$W/lazy_warm.d" || fail "warm graph restore changed the dependency closure"
for unit in top leaf side; do
  grep -Fq "/$unit.prp" "$W/lazy_warm.d" || fail "warm graph restore lost the $unit dependency"
done

# Header-only validation defers the payload read. If a graph miss later
# needs a damaged payload, recover just that file from the scanner's bytes.
python3 - "$W/lazy_w/incr/scopes/compile/top" <<'PYDAMAGE'
import json, sys
from pathlib import Path
scope = Path(sys.argv[1])
(scope / "lg" / "graph_inventory.json").rename(scope / "previous-graphs.json")
side = next(u for u in json.loads((scope / "inventory.json").read_text())["units"] if u["name"] == "side")
tree = scope / "ln" / Path(side["snapshot"]).stem / "tree.bin"
tree.write_bytes(tree.read_bytes()[:-1])
PYDAMAGE
"$LHD" compile "$W/src/top.prp" --top top --emit-dir "verilog:$W/lazy_v" \
  --workdir "$W/lazy_w" --set compile.lnast_fmt=false --result-json "$W/lazy_repair.json" -q || fail "deferred source recovery failed"
[ "$(field "$W/lazy_repair.json" incremental.compile.misses)" = 1 ] || fail "damaged source did not reparse exactly once"
has_phase "$W/lazy_repair.json" pass.upass || fail "missing graph generation skipped live lowering"

# A clean lg-only consumer reuses the immutable graph artifact as a filesystem
# generation. It must not deserialize either IR merely to materialize a second
# output directory, and the materialized result remains structurally exact.
compile_lg_only "$W/artifact.json" "$W/artifact_lg"
has_phase "$W/artifact.json" compile.cache.lg_artifact || fail "lg-only hit did not use artifact-level reuse"
has_phase "$W/artifact.json" compile.cache.lg_lookup && fail "lg-only artifact hit deserialized the graph library"
has_phase "$W/artifact.json" pass.lnastfmt && fail "lg-only artifact hit materialized cached LNASTs"
[ "$("$LHD" tool diff "lg:$W/cold_lg" "lg:$W/artifact_lg" --structural -q)" = identical ] \
  || fail "artifact-level lg reuse differs structurally from cold"

# Comment-only source change: exactly leaf reparses, canonical LNAST stays the
# same, and the post-formal graph closure still restores without lowering.
python3 - "$W/src/leaf.prp" <<'PY'
from pathlib import Path
p = Path(__import__('sys').argv[1])
p.write_text("// comment-only edit\n" + p.read_text())
PY
compile "$W/comment.json"
[ "$(inode "$SCOPE/inventory.json")" = "$INVENTORY_INODE" ] || fail "comment compile republished identical inventory"
[ "$(field "$W/comment.json" incremental.compile.misses)" = 1 ] || fail "comment edit did not reparse exactly one file"
has_phase "$W/comment.json" pass.upass && fail "comment edit unnecessarily reran upass"
[ "$("$LHD" tool diff "lg:$W/cold_lg" "lg:$W/lg" --structural -q)" = identical ] || fail "comment-hit lg differs structurally from cold"
# The manifest is the Tier-A commit point. A one-file comment update replaces
# that source snapshot only; it must not rebuild the unchanged source object or
# the semantically-identical compact LNAST merely to publish a generation.
[ "$(inode "$SCOPE/pyrope/$SIDE_SNAPSHOT")" = "$SIDE_SNAPSHOT_INODE" ] \
  || fail "comment update republished an unchanged source snapshot"
[ "$(inode "$SCOPE/ln/${LEAF_SNAPSHOT%.prp}/tree.bin")" = "$LEAF_LNAST_INODE" ] \
  || fail "comment update republished a semantically-identical LNAST"
cmp "$W/src/leaf.prp" "$SCOPE/pyrope/$LEAF_SNAPSHOT" >/dev/null \
  || fail "comment update did not publish the exact hermetic source snapshot"

# Appending whole comment lines leaves every prior token and offset intact.
printf '\n  // import("not_a_dependency")\n// trailing comment\n' >> "$W/src/leaf.prp"
compile "$W/append.json"
[ "$(field "$W/append.json" incremental.compile.misses)" = 0 ] || fail "appended comments caused a reparse"
cmp "$W/src/leaf.prp" "$SCOPE/pyrope/$LEAF_SNAPSHOT" || fail "appended comments missing from snapshot"
[ "$("$LHD" tool diff "lg:$W/cold_lg" "lg:$W/lg" --structural -q)" = identical ] || fail "append changed graphs"

# A truncated cache object can look exactly like a clean prefix.
python3 - "$SCOPE/pyrope/$LEAF_SNAPSHOT" <<'PY'
from pathlib import Path
import sys
p = Path(sys.argv[1])
p.write_bytes(p.read_bytes().removesuffix(b"// trailing comment\n"))
PY
compile "$W/truncated.json"
[ "$(field "$W/truncated.json" incremental.compile.refused)" -ge 1 ] || fail "accepted truncated source"
cmp "$W/src/leaf.prp" "$SCOPE/pyrope/$LEAF_SNAPSHOT" || fail "truncated snapshot not repaired"

# A token after a line comment must still reach the parser.
cp "$W/src/leaf.prp" "$W/saved_leaf.prp"
printf '// comment\npub comb broken(\n' >> "$W/src/leaf.prp"
if "$LHD" compile "$W/src/top.prp" --top top --emit-dir "lg:$W/lg" --workdir "$W/w" -q; then
  fail "invalid source after a comment was ignored"
fi
cp "$W/saved_leaf.prp" "$W/src/leaf.prp"

# Context identity is exact manifest data, not a 64-bit authorization hash.
# A mismatched descriptor refuses the entire proposal and rebuilds the scope.
python3 - "$SCOPE/inventory.json" <<'PY'
import json, sys
from pathlib import Path
p = Path(sys.argv[1])
d = json.loads(p.read_text())
d["context"] += "|manufactured-collision"
p.write_text(json.dumps(d, separators=(",", ":")) + "\n")
PY
compile "$W/context_mismatch.json"
[ "$(field "$W/context_mismatch.json" incremental.compile.refused)" -ge 1 ] \
  || fail "exact context mismatch was not refused"
[ "$(field "$W/context_mismatch.json" incremental.compile.misses)" = 3 ] \
  || fail "context mismatch did not rebuild the complete source closure"
[ "$("$LHD" tool diff "lg:$W/cold_lg" "lg:$W/lg" --structural -q)" = identical ] \
  || fail "context-mismatch rebuild differs structurally from cold"

# Semantic exporter edit invalidates the closure and performs a real rebuild.
# First manufacture the only collision that a deterministic unit test can:
# copy the new generation's semantic fingerprints into the old generation
# while leaving its old LNAST/graphs in place. The digest must only propose;
# exact type/name tree comparison must still reject the stale leaf and parent.
python3 - "$W/src/leaf.prp" <<'PY'
from pathlib import Path
p = Path(__import__('sys').argv[1])
p.write_text(p.read_text().replace("a + 1", "a + 2"))
PY
"$LHD" compile "$W/src/top.prp" --top top --emit-dir "lg:$W/collision_probe_lg" --workdir "$W/collision_probe_w" \
  -q --result-json "$W/collision_probe.json" || fail "collision probe cold compile failed"
python3 - "$SCOPE" "$W/collision_probe_w/incr/scopes/compile/top" <<'PY'
import json, sys
from pathlib import Path

old = Path(sys.argv[1])
new = Path(sys.argv[2])

old_inv = json.loads((old / "inventory.json").read_text())
new_inv = json.loads((new / "inventory.json").read_text())
new_semantic = {u["name"]: u["semantic_hash"] for u in new_inv["units"]}
for unit in old_inv["units"]:
    unit["semantic_hash"] = new_semantic[unit["name"]]
(old / "inventory.json").write_text(json.dumps(old_inv, separators=(",", ":")) + "\n")

old_graph = json.loads((old / "lg/graph_inventory.json").read_text())
new_graph = json.loads((new / "lg/graph_inventory.json").read_text())
new_keys = {g["name"]: g.get("unit_key", "") for g in new_graph["graphs"]}
old_graph["closure_key"] = new_graph["closure_key"]
for graph in old_graph["graphs"]:
    graph["unit_key"] = new_keys[graph["name"]]
(old / "lg/graph_inventory.json").write_text(json.dumps(old_graph, separators=(",", ":")) + "\n")
PY
compile "$W/edit.json"
[ "$(field "$W/edit.json" incremental.compile.misses)" = 1 ] || fail "semantic edit did not miss the changed file"
has_phase "$W/edit.json" pass.upass || fail "semantic-hash collision incorrectly restored stale graphs"
[ "$(field "$W/edit.json" incremental.compile.hits)" -ge 2 ] || fail "semantic edit did not reuse the unrelated side unit"
[ "$("$LHD" tool diff "lg:$W/cold_lg" "lg:$W/lg" --structural -q)" != identical ] \
  || fail "structural H5 checker accepted a real semantic edit"

# Partial dirty-cone H5: compare the mixed restored+fresh result against an
# honestly cache-disabled compile of the edited source.
"$LHD" compile "$W/src/top.prp" --top top --emit-dir "lg:$W/edit_cold_lg" --workdir "$W/edit_cold_w" \
  --set lhd.incremental=false -q --result-json "$W/edit_cold.json" || fail "semantic-edit cold reference failed"
[ "$("$LHD" tool diff "lg:$W/edit_cold_lg" "lg:$W/lg" --structural -q)" = identical ] \
  || fail "mixed restored+fresh semantic edit differs from cold"

# A damaged graph body is a refused cold miss, never an assert/abort. The fresh
# rebuild republishes a valid graph generation.
BODY=$(find "$SCOPE/lg" -name body.bin -print -quit)
[ -n "$BODY" ] || fail "no cached graph body to damage"
python3 - "$BODY" <<'PY'
from pathlib import Path
p = Path(__import__('sys').argv[1])
p.write_bytes(b"damaged")
PY
compile_lg_only "$W/damaged.json" "$W/lg"
[ "$(field "$W/damaged.json" incremental.compile.refused)" -ge 1 ] || fail "damaged cache was not attributed as refused"
has_phase "$W/damaged.json" pass.upass || fail "damaged cache did not recover through a cold rebuild"

# A leaf gaining state changes its implicit clock interface and therefore every
# importer/ancestor GraphIO. The unchanged importer must rebuild, not retain a
# stale no-clock boundary; the final mixed result must still equal cold.
cat > "$W/src/leaf.prp" <<'EOF'
pub mod add1(a:U8) -> (r:U9@[1]) {
  reg q:U9:[ordering="old"] = 0
  q = a + 2
  r = q
}
EOF
compile "$W/stateful.json"
has_phase "$W/stateful.json" pass.upass || fail "stateful exporter did not invalidate its importer"
grep -q 'input.*clock' "$W/v/"*.v || fail "leaf state did not re-port the parent clock"
"$LHD" compile "$W/src/top.prp" --top top --emit-dir "lg:$W/stateful_cold_lg" --workdir "$W/stateful_cold_w" \
  --set lhd.incremental=false -q --result-json "$W/stateful_cold.json" || fail "stateful cold reference failed"
STATE_DIFF=$("$LHD" tool diff "lg:$W/stateful_cold_lg" "lg:$W/lg" --structural -q)
STATE_TEXT=$("$LHD" tool diff "lg:$W/stateful_cold_lg" "lg:$W/lg" --top leaf.add1 -q)
[ "$STATE_DIFF" = identical ] || fail "statefulness dirty cone differs from cold: $STATE_DIFF; $STATE_TEXT"

# The inverse mixed cone is equally load-bearing: keep the stateful child clean
# (its cached concrete mod has only a metadata stub) and edit the parent. The
# restored child must retain its declares-reg/reset facts so the freshly lowered
# parent still mints and forwards the implicit clock/reset ABI.
python3 - "$W/src/top.prp" <<'PY'
from pathlib import Path
p = Path(__import__('sys').argv[1])
p.write_text(p.read_text().replace(
    "mod top(x:U8) -> (y:U9@[]) { y = leaf.add1(a=x) }",
    "mod top(x:U8) -> (y:U9@[]) { const changed = x ^ 1; y = leaf.add1(a=changed) }"))
PY
compile "$W/stateful_parent_edit.json"
[ "$(field "$W/stateful_parent_edit.json" incremental.compile.misses)" = 1 ] \
  || fail "stateful-child parent edit did not miss exactly the parent"
[ "$(field "$W/stateful_parent_edit.json" incremental.compile.hits)" -ge 1 ] \
  || fail "stateful-child parent edit did not restore the clean child"
grep -q 'input.*clock' "$W/v/"*.v || fail "restored stateful child lost the parent clock ABI"
"$LHD" compile "$W/src/top.prp" --top top --emit-dir "lg:$W/stateful_parent_edit_cold_lg" \
  --workdir "$W/stateful_parent_edit_cold_w" --set lhd.incremental=false -q \
  --result-json "$W/stateful_parent_edit_cold.json" || fail "stateful-child parent-edit cold reference failed"
[ "$("$LHD" tool diff "lg:$W/stateful_parent_edit_cold_lg" "lg:$W/lg" --structural -q)" = identical ] \
  || fail "restored stateful child with dirty parent differs from cold"

# A metadata-only restored child must also retain TRANSITIVE ABI facts. The
# wrapper has no register of its own; only its restored grandchild needs the
# compiler-minted clock/reset. Editing the parent must not turn that transitive
# fact into a false direct-declaration scan over the wrapper's empty stub.
cat > "$W/src/deep.prp" <<'EOF'
pub mod hold(a:U8) -> (r:U9@[1]) {
  reg q:U9:[ordering="old"] = 0
  q = a + 3
  r = q
}
EOF
cat > "$W/src/leaf.prp" <<'EOF'
const deep = import("deep")
pub mod add1(a:U8) -> (r:U9@[1]) { r = deep.hold(a=a) }
EOF
compile "$W/transitive_seed.json"
python3 - "$W/src/top.prp" <<'PY'
from pathlib import Path
p = Path(__import__('sys').argv[1])
p.write_text(p.read_text().replace("const changed = x ^ 1", "const changed = x ^ 2"))
PY
compile "$W/transitive_parent_edit.json"
[ "$(field "$W/transitive_parent_edit.json" incremental.compile.misses)" = 1 ] \
  || fail "transitive-clock parent edit did not miss exactly the parent"
grep -q 'input.*clock' "$W/v/"*.v || fail "restored transitive state lost the parent clock ABI"
"$LHD" compile "$W/src/top.prp" --top top --emit-dir "lg:$W/transitive_parent_edit_cold_lg" \
  --workdir "$W/transitive_parent_edit_cold_w" --set lhd.incremental=false -q \
  --result-json "$W/transitive_parent_edit_cold.json" || fail "transitive parent-edit cold reference failed"
[ "$("$LHD" tool diff "lg:$W/transitive_parent_edit_cold_lg" "lg:$W/lg" --structural -q)" = identical ] \
  || fail "restored transitive state with dirty parent differs from cold"

# Tier-A damage is also a refused cold miss. Remove the exact source snapshot
# for one unchanged unit; the compile must reparse and republish it cleanly.
SNAPSHOT=$(python3 - "$SCOPE/inventory.json" <<'PY'
import json, sys
with open(sys.argv[1]) as f:
    units = json.load(f)["units"]
print(next(u["snapshot"] for u in units if u["name"] == "top"))
PY
)
rm -f "$SCOPE/pyrope/$SNAPSHOT"
compile "$W/missing_snapshot.json"
[ "$(field "$W/missing_snapshot.json" incremental.compile.refused)" -ge 1 ] \
  || fail "missing Tier-A snapshot was not attributed as refused"
[ "$(field "$W/missing_snapshot.json" incremental.compile.misses)" = 1 ] \
  || fail "missing Tier-A snapshot did not reparse exactly its unit"

[ "$(cat "$W/w/abc_cache/owner")" = abc-owned ] || fail "compile collided with the abc workdir tenant"
[ "$(cat "$W/w/formal_cache.json")" = formal-owned ] || fail "compile collided with the formal workdir tenant"
[ "$(cat "$W/w/sim/owner")" = sim-owned ] || fail "compile collided with the sim workdir tenant"

# The off switch leaves no ambiguity in telemetry and always runs the full path.
"$LHD" compile "$W/src/top.prp" --top top --emit-dir "lg:$W/off_lg" --workdir "$W/off_w" \
  --set lhd.incremental=false -q --result-json "$W/off.json" || fail "cache-off compile failed"
[ "$(field "$W/off.json" incremental.compile.enabled)" = false ] || fail "cache-off telemetry says enabled"
[ "$(field "$W/off.json" incremental.compile.hits)" = 0 ] || fail "cache-off reported hits"
has_phase "$W/off.json" pass.upass || fail "cache-off did not run the full path"
[ ! -e "$W/off_w/incr" ] || fail "cache-off created persistent incremental state"

# I5: publishing failure is never softened into an endlessly recomputed
# success. Make only the compile scope unwritable, require a clean nonzero exit,
# then restore permissions so the test sandbox can clean itself.
mkdir -p "$W/store_fail_w/incr/scopes/compile/top"
chmod 500 "$W/store_fail_w/incr/scopes/compile/top"
if "$LHD" compile "$W/src/top.prp" --top top --emit-dir "lg:$W/store_fail_lg" \
  --workdir "$W/store_fail_w" -q --result-json "$W/store_fail.json"; then
  chmod 700 "$W/store_fail_w/incr/scopes/compile/top"
  fail "compile succeeded after a cache store failure"
fi
chmod 700 "$W/store_fail_w/incr/scopes/compile/top"
[ "$(field "$W/store_fail.json" incremental.compile.store_failed)" -ge 1 ] \
  || fail "cache store failure was not reported"

# Rename/delete: a semantic rebuild prunes the removed graph from both the
# emitted library and the cache generation (no ghost defs).
python3 - "$W/src/top.prp" <<'PY'
from pathlib import Path
p = Path(__import__('sys').argv[1])
p.write_text('mod top(x:U8) -> (y:U9@[0]) { y = x + 2 }\n')
PY
compile "$W/delete.json"
# Capture-then-grep: a pipe would take grep's exit status, so a crashing
# `tool cat` would vacuously pass the ghost checks.
EMITTED_CAT=$("$LHD" tool cat "lg:$W/lg" -q) || fail "tool cat on emitted lg failed"
CACHED_CAT=$("$LHD" tool cat "lg:$SCOPE/lg" -q) || fail "tool cat on cached lg failed"
if grep -q 'leaf.add1' <<<"$EMITTED_CAT"; then
  fail "deleted leaf graph survived in emitted lg"
fi
if grep -q 'leaf.add1' <<<"$CACHED_CAT"; then
  fail "deleted leaf graph survived in cached lg"
fi

# Real shared-workdir coexistence, not just path sentinels: exercise the three
# established sibling tenants in the same workdir, then prove this compile
# scope still hits. Each flow owns its own namespace and may replace the
# sentinel inside that namespace; none may damage incr/scopes/compile/top.
"$LHD" pass abc --top top.top "lg:$W/lg" --emit-dir "lg:$W/shared_net" \
  --set synth.liberty=inou/prp/tests/abc/test.lib --workdir "$W/w" -q \
  --result-json "$W/shared_abc.json" || fail "shared-workdir abc failed"

cat > "$W/src/shared_formal.prp" <<'EOF'
mod shared_formal(sel:U3, en:Bool) -> (value:U16@[0]) {
  reg onehot:U16 = 0
  value = onehot
  assert((onehot & (onehot - 1)) == 0, "onehot invariant")
  if en { onehot = 1 << sel }
}
EOF
"$LHD" formal verify "$W/src/shared_formal.prp" --top shared_formal --workdir "$W/w" \
  --set formal.bound=3 --set formal.simfail_run=false -q \
  --result-json "$W/shared_formal.json" || fail "shared-workdir formal failed"

cat > "$W/src/shared_leaf.prp" <<'EOF'
pub comb shared_leaf(a:U8) -> (r:U8) { r = a }
EOF
cat > "$W/src/shared_tb.prp" <<'EOF'
const leaf = import("shared_leaf.shared_leaf")
test shared_tb.smoke(cycles:U20 = 1) {
  mut dut = leaf
  tick cycles {
    dut.a = 3
    step
  }
}
EOF
"$LHD" sim "$W/src/shared_tb.prp" --setup-only --workdir "$W/w" -q \
  --result-json "$W/shared_sim.json" || fail "shared-workdir sim failed"

# Adding an earlier-sorting dependency moves the unchanged testbench's
# compact snapshot. Both the partial and the next full restore need its
# original source path to select the test.
cat > "$W/src/added.prp" <<'EOF'
pub comb added(a:U8) -> (r:U8) { r = a }
EOF
cat > "$W/src/shared_leaf.prp" <<'EOF'
const helper = import("added.added")
pub comb shared_leaf(a:U8) -> (r:U8) { r = helper(a) }
EOF
for pass in partial full; do
  "$LHD" sim "$W/src/shared_tb.prp" --setup-only --workdir "$W/w" -q \
    --result-json "$W/moved_$pass.json" || fail "lost test after snapshot renumbering ($pass)"
done

compile "$W/post_shared.json"
[ "$(field "$W/post_shared.json" incremental.compile.misses)" = 0 ] \
  || fail "sibling workdir tenants evicted the compile scope"
[ -d "$W/w/abc_cache" ] || fail "shared-workdir abc tenant missing"
[ -s "$W/w/formal_cache.json" ] || fail "shared-workdir formal tenant missing"
[ -d "$W/w/sim" ] || fail "shared-workdir sim tenant missing"

# ---------------------------------------------------------------------------
# A body-only change normally stops at its source unit, except where legalize
# dissolved that callee into a caller to repair a false hierarchy loop. The
# stored caller carries the exact inlined callee name; editing the callee must
# therefore retrigger both graph bodies, while an unrelated unit still hits.
IW="$W/inlined"
mkdir -p "$IW/src"
cat > "$IW/src/callee.prp" <<'EOF'
pub comb split::[timecheck=false](a:U8, b:U8, c:U8, d:U8) -> (o1:U16, o2:U16) {
  o1 = a + b
  o2 = c * d
}
EOF
cat > "$IW/src/side.prp" <<'EOF'
pub comb side(a:U8) -> (r:U8) { r = a ^ 1 }
EOF
cat > "$IW/src/top.prp" <<'EOF'
const split = import("callee.split")
const side = import("side.side")
pub mod top::[timecheck=false](a:U8, b:U8, d:U8, bump:U8) -> (sum:U16@[], prod:U16@[]) {
  wire back:U8 = nil
  mut (o1, o2) = split(a=a, b=b, c=back, d=d)
  back = (o1 + bump) & 0xFF
  wrap sum = o1 + side(a=a)
  prod = o2
}
EOF
icom() {  # RESULT OUTPUT WORKDIR [extra]
  local result=$1 out=$2 work=$3
  shift 3
  "$LHD" compile "$IW/src/top.prp" --top top --set compile.upass.inline=false --emit-dir "lg:$out" --workdir "$work" \
    -q --result-json "$result" "$@" || fail "inlined-dependency compile failed: $(cat "$result" 2>/dev/null)"
}
icom "$IW/cold.json" "$IW/lg" "$IW/w"
ISCOPE="$IW/w/incr/scopes/compile/top"
python3 - "$ISCOPE/lg/graph_inventory.json" <<'PY' || fail "legalize did not persist the inlined-callee record"
import json, sys
rows = json.load(open(sys.argv[1]))["graphs"]
top = next((row for row in rows if row["name"] == "top.top"), None)
if top is None or "callee.split" not in top.get("inlined", []):
    raise SystemExit(f"FAIL: legalize did not persist top.top -> callee.split: {top}")
PY
python3 - "$IW/src/callee.prp" <<'PY'
from pathlib import Path
p = Path(__import__('sys').argv[1])
p.write_text(p.read_text().replace("a + b", "a + b + 1"))
PY
icom "$IW/edit.json" "$IW/lg" "$IW/w"
[ "$(field "$IW/edit.json" incremental.compile.misses)" = 1 ] \
  || fail "inlined callee edit did not reparse exactly one source unit"
has_phase "$IW/edit.json" pass.upass || fail "inlined callee edit restored a stale caller"
icom "$IW/edit_cold.json" "$IW/edit_cold_lg" "$IW/edit_cold_w" --set lhd.incremental=false
[ "$("$LHD" tool diff "lg:$IW/edit_cold_lg" "lg:$IW/lg" --structural -q)" = identical ] \
  || fail "inlined callee edit retained the caller's stale dissolved body"

# ---------------------------------------------------------------------------
# A `pass.formal` WARNING travels WITH the generation instead of poisoning it.
# A DEFERRED warning used to make compile_cache_store_graphs return before it
# ever wrote graph_inventory.json, so a design with one unprovable obligation
# cached no graph at all and every warm compile re-ran upass + tolg + cprop +
# pass.formal for the whole design (measured on minion: five `onehot-deferred`
# warnings, warm 4.5 s against cold 5.0 s). The generation now carries the
# warnings; a TOTAL restore replays them verbatim, and a partial restore -- which
# replays only the clean owners' records while the dirty graph emits its own.
FW="$W/fw"
mkdir -p "$FW/src"
cat > "$FW/src/fleaf.prp" <<'EOF'
pub mod deferred_leaf(a:U4) -> (b:U4@[0]) {
  assert(a != 5)
  wrap b = a + 1
}
EOF
# A third, UNRELATED unit: editing the leaf dirties the leaf and its importer,
# so without this every unit would be dirty and the restore would take the
# "nothing restorable" exit rather than the partial path under test.
cat > "$FW/src/fside.prp" <<'EOF'
pub comb fside_twice(a:U4) -> (r:U5) { r = a + a }
EOF
cat > "$FW/src/froot.prp" <<'EOF'
const fleaf = import("fleaf")
const fside = import("fside")
mod froot(c:U4) -> (d:U4@[0], e:U5@[0]) {
  const s = fleaf.deferred_leaf(a = 3)
  wrap d = s + c
  e = fside.fside_twice(a = c)
}
EOF

fcompile() {  # RESULT_JSON DIAG_JSONL
  local result=$1 diag=$2
  "$LHD" compile "$FW/src/froot.prp" --top froot --set compile.specialize_modules=false --emit-dir "lg:$FW/lg" \
    --workdir "$FW/w" -q --result-json "$result" --emit "diagnostics:$diag" \
    || fail "formal-warning compile failed: $(cat "$result" 2>/dev/null)"
}
fwarns() { grep -c '"pass":"pass.formal"' "$1" 2>/dev/null || true; }

# The whole diagnostic stream as a MULTISET of (pass, code, message, span),
# `seq` dropped. Counts and spans are both load-bearing: the sink dedups on
# (code, span, message) within a step, so a replay that carried the message but
# dropped the span silently collapses N distinct sites into one — measured on
# minion, 44 cold records replaying as 29.
fdiagset() {
  python3 - "$1" <<'PY'
import json, sys
rows = []
with open(sys.argv[1]) as f:
    for line in f:
        line = line.strip()
        if not line:
            continue
        d = json.loads(line)
        sp = d.get("span") or {}
        rows.append((d.get("pass"), d.get("code"), d.get("message"), d.get("hint", ""),
                     sp.get("file", ""), sp.get("start_line"), sp.get("start_col")))
print(json.dumps(sorted(map(list, rows))))
PY
}

fcompile "$FW/cold.json" "$FW/cold.jsonl"
grep -q '"code":"assert-deferred"' "$FW/cold.jsonl" \
  || fail "fixture produced no pass.formal DEFERRED warning: $(cat "$FW/cold.jsonl")"
COLD_WARNS=$(fwarns "$FW/cold.jsonl")
[ "$COLD_WARNS" -ge 1 ] || fail "no pass.formal records to replay"
COLD_DIAGS=$(fdiagset "$FW/cold.jsonl")
FSCOPE="$FW/w/incr/scopes/compile/froot"
[ -f "$FSCOPE/lg/graph_inventory.json" ] \
  || fail "a pass.formal warning still blocks the graph generation from being stored"
cp -R "$FW/lg" "$FW/cold_lg" || fail "could not preserve the formal-warning cold lg"

# Warm, nothing changed: a total restore. No lowering, and the DEFERRED lines
# are reproduced rather than silently dropped.
fcompile "$FW/warm.json" "$FW/warm.jsonl"
has_phase "$FW/warm.json" pass.upass && fail "warm compile reran upass despite a stored generation"
has_phase "$FW/warm.json" pass.formal && fail "warm compile reran pass.formal"
[ "$(fwarns "$FW/warm.jsonl")" = "$COLD_WARNS" ] \
  || fail "warm restore did not replay the pass.formal warnings ($(cat "$FW/warm.jsonl"))"
grep -q '"code":"assert-deferred"' "$FW/warm.jsonl" || fail "replayed record lost its code"
[ "$(fdiagset "$FW/warm.jsonl")" = "$COLD_DIAGS" ] \
  || fail "warm diagnostics differ from cold: $(fdiagset "$FW/cold.jsonl") vs $(fdiagset "$FW/warm.jsonl")"
[ "$("$LHD" tool diff "lg:$FW/cold_lg" "lg:$FW/lg" --structural -q)" = identical ] \
  || fail "warm restore of a warning-carrying generation is not structurally cold-equal"

# Comment-only edit: still a total restore (the unit key is post-parse), so the
# replay path is what the incremental benchmark actually exercises.
python3 - "$FW/src/fleaf.prp" <<'PY'
from pathlib import Path
p = Path(__import__('sys').argv[1])
p.write_text("// comment-only edit\n" + p.read_text())
PY
fcompile "$FW/comment.json" "$FW/comment.jsonl"
has_phase "$FW/comment.json" pass.upass && fail "comment-only edit reran upass"
[ "$(fwarns "$FW/comment.jsonl")" = "$COLD_WARNS" ] \
  || fail "comment-only restore dropped the pass.formal warnings"
[ "$(fdiagset "$FW/comment.jsonl")" = "$COLD_DIAGS" ] \
  || fail "comment-only restore changed the diagnostic stream"
# The generation itself must carry every graph-pipeline record, spans included:
# a store-side drop would only surface on some LATER restore.
python3 - "$FSCOPE/lg/graph_inventory.json" "$COLD_WARNS" <<'PY' || fail "stored pipeline_diags failed validation"
import json, sys
inv = json.load(open(sys.argv[1]))
stored = inv.get("pipeline_diags")
if stored is None:
    raise SystemExit("FAIL: generation carries no pipeline_diags array")
if len(stored) < int(sys.argv[2]):
    raise SystemExit(f"FAIL: generation stored {len(stored)} records, cold emitted {sys.argv[2]}")
# The whole Diagnostic rides, not a hand-picked subset: a field dropped here is
# a field a warm restore silently loses.
for stored_row in stored:
    if "owner" not in stored_row or "diagnostic" not in stored_row:
        raise SystemExit(f"FAIL: stored record has no owner/diagnostic envelope: {stored_row}")
    row = stored_row["diagnostic"]
    for key in ("severity", "pass", "code", "category", "message", "hint", "span", "see", "notes",
                "deferred", "verdict", "engine", "duration_ms", "attrs"):
        if key not in row:
            raise SystemExit(f"FAIL: stored record is missing '{key}': {row}")
    if row["severity"] == "error":
        raise SystemExit(f"FAIL: an error-severity record was cached: {row}")
PY

# Semantic edit: only the leaf is dirty. The restored root remains visible to
# pass.formal for root/submodule classification, but only the leaf is checked;
# its live warning replaces the stored leaf warning without blocking reuse.
python3 - "$FW/src/fleaf.prp" <<'PY'
from pathlib import Path
p = Path(__import__('sys').argv[1])
p.write_text(p.read_text().replace("a + 1", "a + 3"))
PY
fcompile "$FW/edit.json" "$FW/edit.jsonl"
has_phase "$FW/edit.json" pass.upass || fail "semantic edit did not re-lower the dirty cone"
[ "$(field "$FW/edit.json" incremental.compile.refused)" = 0 ] \
  || fail "a warning-bearing partial restore was unnecessarily refused"
[ "$(field "$FW/edit.json" incremental.compile.hits)" -ge 3 ] \
  || fail "a warning-bearing partial restore did not retain the clean graphs"
[ "$(fwarns "$FW/edit.jsonl")" = "$COLD_WARNS" ] \
  || fail "semantic edit did not reproduce the pass.formal warnings live"
"$LHD" compile "$FW/src/froot.prp" --top froot --set compile.specialize_modules=false --emit-dir "lg:$FW/edit_cold_lg" \
  --workdir "$FW/edit_cold_w" --set lhd.incremental=false -q --result-json "$FW/edit_cold.json" \
  || fail "formal-warning cold reference failed"
[ "$("$LHD" tool diff "lg:$FW/edit_cold_lg" "lg:$FW/lg" --structural -q)" = identical ] \
  || fail "refused partial restore diverged from cold"

# A damaged graph generation is a counted refusal followed by a complete live
# rebuild. Validation happens before any cached body is merged, so corruption
# cannot leave a half-finished transplant or turn the successful cold fallback
# into a config error.
python3 - "$FW/src/fleaf.prp" <<'PY'
from pathlib import Path
p = Path(__import__('sys').argv[1])
p.write_text(p.read_text().replace("a + 3", "a + 4"))
PY
FBODY=$(find "$FSCOPE/lg" -name 'body.bin' -print 2>/dev/null | head -1)
[ -n "$FBODY" ] || fail "no cached graph body to damage"
printf 'damaged' > "$FBODY"
fcompile "$FW/ovdmg.json" "$FW/ovdmg.jsonl"
[ "$(field "$FW/ovdmg.json" incremental.compile.refused)" -ge 1 ] \
  || fail "damaged warning-bearing graph generation was not refused"
has_phase "$FW/ovdmg.json" pass.upass || fail "damaged graph generation did not rebuild live"
"$LHD" compile "$FW/src/froot.prp" --top froot --set compile.specialize_modules=false --emit-dir "lg:$FW/ovdmg_cold_lg" \
  --workdir "$FW/ovdmg_cold_w" --set lhd.incremental=false -q --result-json "$FW/ovdmg_cold.json" \
  || fail "overlay-declined cold reference failed"
[ "$("$LHD" tool diff "lg:$FW/ovdmg_cold_lg" "lg:$FW/lg" --structural -q)" = identical ] \
  || fail "a declined overlay changed the compile result"
# This run republishes a healthy generation, so the NEXT compile is warm again.
fcompile "$FW/ovheal.json" "$FW/ovheal.jsonl"
has_phase "$FW/ovheal.json" pass.upass && fail "healthy generation did not restore after damage recovery"

# A clean generic `mod` is NOT an ordinary restored Sub body. A dirty caller
# needs the template statements to materialize its concrete specialization.
# Storing every mod metadata-only used to leave `g.madd` registered but
# non-inlinable here, after which tolg tried to instantiate the nonexistent
# unspecialized GraphIO. Keep this as a genuinely mixed hit/miss run: editing
# leaf dirties leaf+top while the generic owner and its u8 specialization hit.
GW="$W/generic"
mkdir -p "$GW/src"
cat > "$GW/src/g.prp" <<'EOF'
pub mod madd<T>(a:T, b:T) -> (r:T@[0]) { r = a ^ b }
EOF
cat > "$GW/src/leaf.prp" <<'EOF'
pub comb bump(a:U8) -> (r:U8) { wrap r = a + 1 }
EOF
cat > "$GW/src/top.prp" <<'EOF'
const madd = import("g.madd")
const leaf = import("leaf")
mod top(x:U8) -> (y:U8@[0]) {
  const v = leaf.bump(a=x)
  y = madd<U8>(a=v, b=x)
}
EOF
gcompile() {  # RESULT_JSON OUTPUT_LG WORKDIR [extra options]
  local result=$1 out=$2 work=$3
  shift 3
  "$LHD" compile "$GW/src/top.prp" --top top --emit-dir "lg:$out" --workdir "$work" \
    -q --result-json "$result" "$@" || fail "generic-template compile failed: $(cat "$result" 2>/dev/null)"
}
gcompile "$GW/cold.json" "$GW/lg" "$GW/w"
python3 - "$GW/src/leaf.prp" <<'PY'
from pathlib import Path
p = Path(__import__('sys').argv[1])
p.write_text(p.read_text().replace("a + 1", "a + 2"))
PY
gcompile "$GW/mixed.json" "$GW/lg" "$GW/w"
[ "$(field "$GW/mixed.json" incremental.compile.hits)" -ge 2 ] \
  || fail "generic-template mixed run restored no clean units"
[ "$(field "$GW/mixed.json" incremental.compile.misses)" -ge 1 ] \
  || fail "generic-template semantic edit reported no dirty unit"
GCAT=$("$LHD" tool cat "lg:$GW/lg" -q) || fail "could not inspect generic-template mixed output"
grep -q 'g.madd__U8_U8' <<<"$GCAT" \
  || fail "generic-template mixed run did not retain the concrete specialization"
gcompile "$GW/edit_cold.json" "$GW/edit_cold_lg" "$GW/edit_cold_w" --set lhd.incremental=false
[ "$("$LHD" tool diff "lg:$GW/edit_cold_lg" "lg:$GW/lg" --structural -q)" = identical ] \
  || fail "generic-template mixed restored+fresh result differs from cold"

# The IDENTITY-specialization twin of the block above: a generic `mod` with
# CONCRETE ports, called with every generic at its declaration default (the
# shape a parameterized Verilog module takes in generated Pyrope). Its
# specialization is named after the template itself, so the stored lnast_order
# legally repeats `g.madd`. The partial restore rebuilt the cached forest
# through a single-slot name map, hit the second `g.madd` with nothing left,
# and REFUSED -- after it had already handed the restored graphs to the caller.
# The fallback full re-lower then deleted every restored body under those
# handles: SIGBUS in opt, "graph is no longer valid" in dbg. lhdsuite's minion
# (61 such pairs) died on every one-module edit. `hits` was bumped before the
# refusal, so only `refused` tells a real partial restore from the old crash
# path's full re-lower.
IW="$W/identity"
mkdir -p "$IW/src"
cat > "$IW/src/g.prp" <<'EOF'
pub mod madd<W=8>(a:U8, b:U8) -> (r:U8@[0]) { r = (a ^ b) & ((1 << W) - 1) }
EOF
cat > "$IW/src/leaf.prp" <<'EOF'
pub comb bump(a:U8) -> (r:U8) { wrap r = a + 1 }
EOF
cat > "$IW/src/top.prp" <<'EOF'
const madd = import("g.madd")
const leaf = import("leaf")
mod top(x:U8) -> (y:U8@[0]) {
  const v = leaf.bump(a=x)
  y = madd(a=v, b=x)
}
EOF
icompile() {  # RESULT_JSON OUTPUT_LG WORKDIR [extra options]
  local result=$1 out=$2 work=$3
  shift 3
  "$LHD" compile "$IW/src/top.prp" --top top --emit-dir "lg:$out" --workdir "$work" \
    -q --result-json "$result" "$@" || fail "identity-specialization compile failed: $(cat "$result" 2>/dev/null)"
}
icompile "$IW/cold.json" "$IW/lg" "$IW/w"
python3 - "$IW/src/leaf.prp" <<'PY'
from pathlib import Path
p = Path(__import__('sys').argv[1])
p.write_text(p.read_text().replace("a + 1", "a + 2"))
PY
icompile "$IW/mixed.json" "$IW/lg" "$IW/w"
[ "$(field "$IW/mixed.json" incremental.compile.refused)" -eq 0 ] \
  || fail "identity-specialization mixed run refused its partial restore"
[ "$(field "$IW/mixed.json" incremental.compile.hits)" -ge 1 ] \
  || fail "identity-specialization mixed run restored no clean unit"
[ "$(field "$IW/mixed.json" incremental.compile.misses)" -ge 1 ] \
  || fail "identity-specialization semantic edit reported no dirty unit"
icompile "$IW/edit_cold.json" "$IW/edit_cold_lg" "$IW/edit_cold_w" --set lhd.incremental=false
[ "$("$LHD" tool diff "lg:$IW/edit_cold_lg" "lg:$IW/lg" --structural -q)" = identical ] \
  || fail "identity-specialization mixed restored+fresh result differs from cold"

# POST-MUTATION refusal: the cached post-upass trees are decoded only AFTER the
# destination library was merged (load_merge) and the dirty bodies deleted. A
# tree that fails to decode must leave `var` untouched, or the full re-lower
# tombstones every restored handle still parked in var.graphs -- the same SIGBUS
# as above with no duplicate name involved. The block above cannot cover this:
# with the name collision gone it never refuses.
IDX=$(python3 - "$IW/w/incr/scopes/compile/top/lg/graph_inventory.json" <<'PY'
import json, sys
print(json.load(open(sys.argv[1]))["lnast_order"].index("g.madd"))
PY
)
printf 'damaged' > "$IW/w/incr/scopes/compile/top/lg/lowered_ln/$(printf 'unit_%08d' "$IDX")/tree.bin"
python3 - "$IW/src/leaf.prp" <<'PY'
from pathlib import Path
p = Path(__import__('sys').argv[1])
p.write_text(p.read_text().replace("a + 2", "a + 3"))
PY
icompile "$IW/dmg.json" "$IW/lg" "$IW/w"
[ "$(field "$IW/dmg.json" incremental.compile.refused)" -ge 1 ] \
  || fail "damaged cached post-upass tree was not attributed as refused"
icompile "$IW/dmg_cold.json" "$IW/dmg_cold_lg" "$IW/dmg_cold_w" --set lhd.incremental=false
[ "$("$LHD" tool diff "lg:$IW/dmg_cold_lg" "lg:$IW/lg" --structural -q)" = identical ] \
  || fail "refused (post-merge) partial restore diverged from cold"
python3 - "$IW/src/leaf.prp" <<'PY'
from pathlib import Path
p = Path(__import__('sys').argv[1])
p.write_text(p.read_text().replace("a + 3", "a + 4"))
PY
icompile "$IW/heal.json" "$IW/lg" "$IW/w"
[ "$(field "$IW/heal.json" incremental.compile.refused)" -eq 0 ] \
  || fail "scope did not heal after a refused post-merge restore"

# GENERIC BINDING FLIP over a warm workdir: the caller (dirty) changes
# `sib<W=4>` to `sib<W=5>` while the generic callee file stays clean. The clean
# unit's cached specialization (minted by the caller's OLD binding) used to be
# restored next to the template and shadow it, so the warm run failed with a
# bogus "call to undefined function 'wrap'" in the unchanged callee (sim:
# "names input '__generic_arg'") and kept failing until the workdir was wiped.
# A restored specialization now lives only while a restored call site still
# mints it; the template (with its generic port width) re-specializes the rest.
# The warnings match too: wsib's `wrap` is unnecessary for W >= 5 only. After
# the flip back to W=4 the dropped W=5 specialization's stored warning was
# replayed with g's other trees (and stored again) although nothing emitted it.
GW="$W/generic_flip"
mkdir -p "$GW/src"
cat > "$GW/src/g.prp" <<'EOF'
pub mod sib<W=4>(a:Unsigned(bits=W * 2)) -> (y:Unsigned(bits=W)@[0]) { wrap y = a }
pub mod wsib<W=4>(a:U5) -> (y:Unsigned(bits=W)@[0]) { wrap y = a }
pub mod other(a:U5) -> (y:U5@[0]) { y = a }
EOF
cat > "$GW/src/top.prp" <<'EOF'
const sib = import("g.sib")
const wsib = import("g.wsib")
const other = import("g.other")
pub mod top(a:U8, b:U5) -> (y:U8@[0], v:U8@[0], z:U5@[0]) {
  const s = sib<W=4>(a=a)
  y = s.y
  const u = wsib<W=4>(a=b)
  v = u.y
  const o = other(a=b)
  z = o.y ^ 1
}
EOF
gcompile() {  # RESULT_JSON OUTPUT_LG WORKDIR [extra options]
  local result=$1 out=$2 work=$3
  shift 3
  "$LHD" compile "$GW/src/top.prp" --top top --emit-dir "lg:$out" --workdir "$work" \
    -q --result-json "$result" "$@" || fail "generic-flip compile failed: $(cat "$result" 2>/dev/null)"
}
gflip() {  # FROM TO: rebind the caller, compile warm, compare with cold
  python3 - "$GW/src/top.prp" "$1" "$2" <<'PY'
import sys
from pathlib import Path
p = Path(sys.argv[1])
p.write_text(p.read_text().replace(f"sib<W={sys.argv[2]}>", f"sib<W={sys.argv[3]}>"))
PY
  gcompile "$GW/warm_$2.json" "$GW/lg" "$GW/w"
  [ "$(field "$GW/warm_$2.json" incremental.compile.refused)" -eq 0 ] \
    || fail "generic-binding flip to W=$2 refused its partial restore"
  rm -rf "$GW/cold_lg" "$GW/cold_w"
  gcompile "$GW/cold_$2.json" "$GW/cold_lg" "$GW/cold_w" --set lhd.incremental=false
  [ "$("$LHD" tool diff "lg:$GW/cold_lg" "lg:$GW/lg" --structural -q)" = identical ] \
    || fail "generic-binding flip to W=$2 over a warm workdir differs from cold"
  [ "$(field "$GW/warm_$2.json" diagnostics_count.warnings)" = "$(field "$GW/cold_$2.json" diagnostics_count.warnings)" ] \
    || fail "generic-binding flip to W=$2: warm warnings differ from cold"
}
gcompile "$GW/first.json" "$GW/lg" "$GW/w"
gflip 4 5
gflip 5 4  # flipping back: the scope must not stay poisoned
# The same flips with no lg: emit (the scope's own library, as `lhd sim` uses).
vcompile() {  # VERILOG [extra options]
  local out=$1
  shift
  "$LHD" compile "$GW/src/top.prp" --top top --emit verilog:"$out" -q --result-json "$GW/v.json" "$@" \
    || fail "generic-flip verilog compile failed: $(cat "$GW/v.json" 2>/dev/null)"
}
vcompile "$GW/v_first.v" --workdir "$GW/wv"
python3 - "$GW/src/top.prp" <<'PY'
from pathlib import Path
import sys
p = Path(sys.argv[1])
p.write_text(p.read_text().replace("sib<W=4>", "sib<W=5>"))
PY
vcompile "$GW/v_warm.v" --workdir "$GW/wv"
vcompile "$GW/v_cold.v"
cmp -s "$GW/v_warm.v" "$GW/v_cold.v" || fail "generic-binding flip to W=5 (no lg: emit) differs from cold"

# RESTORED IO METADATA: a clean unit restored from the compact cache skips
# upass.ssa, so a dirty caller sees exactly the io_meta the cache stored. Each
# case edits only its caller; the warm run restores the clean callee and must
# match a cold compile, or fail with the cold compile's error.
#   dflt: has_default -- a caller omitting `b` bound nothing ("missing arg").
#   big:  the exact bounds of a port past an i64 (wide_range_*): without them
#         the port reads back as its 67-bit window and a too-wide argument
#         compiled warm while the cold compile rejects it.
#   grid: the inner dims of a multi-dimensional output: without them `t[i][j]`
#         of the inlined `[2][4]U8` output read a packed row as one element.
#         A second array inline (pick) is named `inl<N>_m` whether grid was
#         restored converged (warm) or unrolled its loops in the splice (cold);
#         the loop iterations used to advance N (inl10_m cold, inl2_m warm).
MW="$W/io_meta"
mkdir -p "$MW/src"
cat > "$MW/src/lib.prp" <<'EOF'
pub comb dflt(a:U8, b:U8 = 3) -> (y:U9) { y = a + b }
pub comb big(a:Unsigned(max=100000000000000000000)) -> (y:Unsigned(max=100000000000000000000)) { y = a }
pub comb grid(a:U4) -> (r:[2][4]U8) {
  for i in 0..<2 {
    for j in 0..<4 {
      r[i][j] = a + i * 4 + j
    }
  }
}
pub comb pick(m:[2][4]U8, i:U1, j:U2) -> (y:U8) { y = m[i][j] }
EOF
cat > "$MW/src/tdflt.prp" <<'EOF'
const lib = import("lib")
pub mod tdflt(x:U8) -> (d:U9@[0]) { d = lib.dflt(a=x) }
EOF
cat > "$MW/src/tbig.prp" <<'EOF'
const lib = import("lib")
pub mod tbig(w:Unsigned(max=100000000000000000000)) -> (z:Unsigned(max=100000000000000000000)@[0]) { z = lib.big(a=w) }
EOF
cat > "$MW/src/tgrid.prp" <<'EOF'
const lib = import("lib")
pub mod tgrid(x:U4, i:U1, j:U2) -> (o:U8@[0], p:U8@[0], q:U8@[0]) {
  const t = lib.grid(a=x)
  o = t[1][2]
  p = t[i][j]
  q = lib.pick(m=t, i=i, j=j ^ 1)
}
EOF
mcompile() {  # TOP RESULT_JSON OUTPUT_LG WORKDIR [extra options]
  local top=$1 result=$2 out=$3 work=$4
  shift 4
  "$LHD" compile "$MW/src/$top.prp" --top "$top" --emit-dir "lg:$out" --workdir "$work" -q --result-json "$result" "$@"
}
medit() {  # FILE FROM TO
  python3 - "$MW/src/$1" "$2" "$3" <<'PY'
import sys
from pathlib import Path
p = Path(sys.argv[1])
text = p.read_text()
assert sys.argv[2] in text, sys.argv[2]
p.write_text(text.replace(sys.argv[2], sys.argv[3]))
PY
}
mwarm_equals_cold() {  # TOP: the caller was edited; warm must restore and equal cold
  local top=$1
  mcompile "$top" "$MW/$top.warm.json" "$MW/lg_$top" "$MW/w_$top" \
    || fail "$top: warm compile over a restored callee failed: $(cat "$MW/$top.warm.json" 2>/dev/null)"
  [ "$(field "$MW/$top.warm.json" incremental.compile.hits)" -ge 1 ] || fail "$top: the clean callee was not restored"
  [ "$(field "$MW/$top.warm.json" incremental.compile.refused)" -eq 0 ] || fail "$top: the partial restore was refused"
  mcompile "$top" "$MW/$top.cold.json" "$MW/cold_$top" "$MW/cw_$top" --set lhd.incremental=false \
    || fail "$top: cold compile failed: $(cat "$MW/$top.cold.json" 2>/dev/null)"
  [ "$("$LHD" tool diff "lg:$MW/cold_$top" "lg:$MW/lg_$top" --structural -q)" = identical ] \
    || fail "$top: warm compile over a restored callee differs from cold"
}
for top in tdflt tbig tgrid; do
  mcompile "$top" "$MW/$top.first.json" "$MW/lg_$top" "$MW/w_$top" \
    || fail "$top: first compile failed: $(cat "$MW/$top.first.json" 2>/dev/null)"
done
medit tdflt.prp "lib.dflt(a=x)" "lib.dflt(a=x ^ 1)"
mwarm_equals_cold tdflt
medit tgrid.prp "p = t[i][j]" "p = t[i][j] ^ t[0][3]"
mwarm_equals_cold tgrid
medit tbig.prp "(w:Unsigned(max=100000000000000000000))" "(w:Unsigned(max=100000000000000000000), k:U1)"
mwarm_equals_cold tbig
medit tbig.prp "(w:Unsigned(max=100000000000000000000), k:U1)" "(w:Unsigned(bits=67), k:U1)"
mcompile tbig "$MW/tbig.wide.json" "$MW/lg_tbig" "$MW/w_tbig" && fail "a too-wide argument into a restored callee compiled warm"
[ "$(field "$MW/tbig.wide.json" incremental.compile.hits)" -ge 1 ] || fail "tbig: the clean callee was not restored"
mcompile tbig "$MW/tbig.wide_cold.json" "$MW/cold_tbig_wide" "$MW/cw_tbig_wide" --set lhd.incremental=false \
  && fail "a too-wide argument compiled cold"
[ "$(field "$MW/tbig.wide.json" error.message)" = "$(field "$MW/tbig.wide_cold.json" error.message)" ] \
  || fail "warm and cold reject the too-wide argument differently: $(field "$MW/tbig.wide.json" error.message)"

# User ruling 2026-12-04: a constant that reaches a register's clock never ticks
# it: a warning (the register is simplified away), reported warm exactly as
# cold. The check reads the callee's lowered body, which the restore keeps; the
# restored unit's metadata-only LNAST has no body, so a scan of it found no
# register and the warm compile used to stay silent.
cat > "$MW/src/clklib.prp" <<'EOF'
pub mod cleaf(clk:Clock, d:U4) -> (q:U4@[1]) {
  reg r:U4:[ordering="old"] = 0
  r = d
  q = r
}
pub mod cmid(clk:Clock, d:U4) -> (q:U4@[1]) {
  const l = cleaf(d=d)
  q = l.q
}
EOF
cat > "$MW/src/tclk.prp" <<'EOF'
const cl = import("clklib")
pub mod tclk(clk:Clock, d:U4) -> (q:U4@[1]) {
  const m = cl.cmid(clk=clk, d=d)
  q = m.q
}
EOF
mcompile tclk "$MW/tclk.first.json" "$MW/lg_tclk" "$MW/w_tclk" \
  || fail "tclk: first compile failed: $(cat "$MW/tclk.first.json" 2>/dev/null)"
medit tclk.prp "cl.cmid(clk=clk" "cl.cmid(clk=0"
clock_warning() {  # DIAGNOSTICS_JSONL: the clock-const-bind warning message
  python3 - "$1" <<'PY'
import json, sys
with open(sys.argv[1]) as stream:
    hits = [d['message'] for line in stream if line.strip() for d in [json.loads(line)]
            if d.get('severity') == 'warning' and d.get('code') == 'clock-const-bind']
print(' || '.join(hits))
PY
}
mcompile tclk "$MW/tclk.const.json" "$MW/lg_tclk" "$MW/w_tclk" --emit diagnostics:"$MW/tclk.const.diag" \
  || fail "a constant clock into a restored callee did not compile warm: $(cat "$MW/tclk.const.json" 2>/dev/null)"
[ "$(field "$MW/tclk.const.json" incremental.compile.hits)" -ge 1 ] || fail "tclk: the clean callee was not restored"
mcompile tclk "$MW/tclk.cold.json" "$MW/cold_tclk" "$MW/cw_tclk" --set lhd.incremental=false \
  --emit diagnostics:"$MW/tclk.cold.diag" \
  || fail "a constant clock into a callee did not compile cold: $(cat "$MW/tclk.cold.json" 2>/dev/null)"
clock_warning "$MW/tclk.const.diag" | grep -q 'it clocks register .r. of .cleaf.: it never ticks and is simplified away' \
  || fail "warm: no constant-clock warning naming the register: $(clock_warning "$MW/tclk.const.diag")"
[ "$(clock_warning "$MW/tclk.const.diag")" = "$(clock_warning "$MW/tclk.cold.diag")" ] \
  || fail "warm and cold warn about the constant clock differently: $(clock_warning "$MW/tclk.const.diag")"

# A call into a RESTORED `mod` runs the call-site checks warm exactly as cold:
# its typed output into a narrower `y`, an untyped output's derived range
# (ruling 28), a too-wide argument (ruling 1). The restored unit has no body to
# splice, so the runner used to stop before binding the call: every check was
# skipped and the warm compile silently truncated.
cat > "$MW/src/mlib.prp" <<'EOF'
pub mod mcnt(a:U4) -> (o:U5@[0], u@[0]) {
  o = a + 1
  u = a + 2
}
EOF
cat > "$MW/src/tmod.prp" <<'EOF'
const ml = import("mlib")
pub mod tmod(x:U4) -> (y:U8@[0], v:U8@[0]) {
  const c = ml.mcnt(a=x)
  y = c.o
  v = c.u
}
EOF
mcompile tmod "$MW/tmod.first.json" "$MW/lg_tmod" "$MW/w_tmod" \
  || fail "tmod: first compile failed: $(cat "$MW/tmod.first.json" 2>/dev/null)"
for edit in "y:U8@[0], v:U8@[0]|y:U4@[0], v:U8@[0]" "y:U4@[0], v:U8@[0]|y:U8@[0], v:U4@[0]" \
  "tmod(x:U4) -> (y:U8@[0], v:U4@[0])|tmod(x:U8) -> (y:U8@[0], v:U8@[0])"; do
  medit tmod.prp "${edit%%|*}" "${edit##*|}"
  mcompile tmod "$MW/tmod.warm.json" "$MW/lg_tmod" "$MW/w_tmod" && fail "tmod ($edit): a call into a restored mod compiled warm"
  [ "$(field "$MW/tmod.warm.json" incremental.compile.hits)" -ge 1 ] || fail "tmod ($edit): the clean callee was not restored"
  mcompile tmod "$MW/tmod.cold.json" "$MW/cold_tmod" "$MW/cw_tmod" --set lhd.incremental=false \
    && fail "tmod ($edit): the call compiled cold"
  [ "$(field "$MW/tmod.warm.json" error.message)" = "$(field "$MW/tmod.cold.json" error.message)" ] \
    || fail "tmod ($edit): warm and cold reject the call differently: $(field "$MW/tmod.warm.json" error.message)"
done

echo "PASS: incremental Pyrope compile cache"
