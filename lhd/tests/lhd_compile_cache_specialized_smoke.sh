#!/usr/bin/env bash
# This file is distributed under the BSD 3-Clause License. See LICENSE for details.
set -euo pipefail
LHD=${LHD:-lhd/lhd}
W=${TEST_TMPDIR:-$(mktemp -d)}
mkdir -p "$W/src"
cat > "$W/src/child.prp" <<'EOF'
pub mod child(clk:Clock, a:U8, k:U1) -> (y:U8@[1]) {
  reg q:U8:[ordering="old"] = 0
  q = a ^ k
  y = q
}
EOF
cat > "$W/src/top.prp" <<'EOF'
const child = import("child.child")
pub mod top(clk:Clock, a:U8) -> (y:U8@[1]) {
  const c = child(clk=clk, a=a, k=0)
  y = c.y
}
EOF
compile() {
  "$LHD" compile "$W/src/top.prp" --top top --emit-dir "lg:$W/$1" \
    --workdir "$W/$2" --result-json "$W/$1.json" "${@:3}"
}
compile before warm_work
python3 - "$W/src/top.prp" <<'PYEDIT'
from pathlib import Path
import sys
p = Path(sys.argv[1])
p.write_text(p.read_text().replace("y = c.y", "y = c.y ^ 1"))
PYEDIT
compile edited warm_work
compile cold cold_work --set lhd.incremental=false
[ "$("$LHD" tool diff "lg:$W/cold" "lg:$W/edited" --structural -q)" = identical ]
[ "$("$LHD" tool diff "lg:$W/before" "lg:$W/edited" --structural -q)" != identical ]
python3 - "$W/edited.json" <<'PYCHECK'
import json
import sys
v = json.load(open(sys.argv[1]))["incremental"]["compile"]
assert v["hits"] > 0, v
assert v["refused"] == 0 and v["store_failed"] == 0, v
PYCHECK
# A comment-only followup must still restore the corrected generation.
printf '\n// unchanged circuit\n' >> "$W/src/top.prp"
compile comment warm_work
[ "$("$LHD" tool diff "lg:$W/cold" "lg:$W/comment" --structural -q)" = identical ]
# A retained caller still owns the old specialized child when an unrelated
# caller edit rebuilds the clean child's original interface.
mkdir -p "$W/retained/src"
cp "$W/src/child.prp" "$W/retained/src/child.prp"
cat > "$W/retained/src/sibling.prp" <<'EOF'
const child = import("child.child")
pub mod sibling(clk:Clock, a:U8) -> (y:U8@[1]) {
  const c = child(clk=clk, a=a, k=0)
  y = c.y
}
EOF
cat > "$W/retained/src/top.prp" <<'EOF'
const sibling = import("sibling.sibling")
pub mod top(clk:Clock, a:U8) -> (y:U8@[1]) {
  const c = sibling(clk=clk, a=a)
  y = c.y
}
EOF
W="$W/retained"
compile before warm_work
python3 - "$W/src/top.prp" <<'PYEDIT'
from pathlib import Path
import sys
p = Path(sys.argv[1])
p.write_text(p.read_text().replace("y = c.y", "y = c.y ^ 1"))
PYEDIT
compile edited warm_work
compile cold cold_work --set lhd.incremental=false
[ "$("$LHD" tool diff "lg:$W/cold" "lg:$W/edited" --structural -q)" = identical ]
"$LHD" lec --impl "lg:$W/edited" --ref "lg:$W/cold" --top top \
  --workdir "$W/proof" --result-json "$W/proof.json" --set formal.work_budget=5 --set formal.engine=ind
python3 - "$W/proof.json" <<'PYCHECK'
import json
import sys
r = json.load(open(sys.argv[1]))
assert r["lec"]["verdict"] == "proven-full", r
PYCHECK
# A newly specialized generic uses the record layout published by its own file
# wrapper, even when that wrapper was restored from a previous compilation.
W="$W/layout"
mkdir -p "$W/src"
cat > "$W/src/child.prp" <<'EOF'
type Request = (data:U8, valid:Bool)
pub mod child<K>(clk:Clock, a:U8, replay:Bool) -> (y:U8@[]) {
  reg saved:Request:[ordering="old"] = nil
  const incoming:Request = (data=a, valid=a != 0)
  if !replay { saved = incoming }
  const req = if replay { saved } else { incoming }
  y = if req.valid { req.data ^ K } else { 0 }
}
EOF
cat > "$W/src/top.prp" <<'EOF'
const child = import("child.child")
pub mod top(clk:Clock, a:U8, replay:Bool) -> (y:U8@[]) {
  const c = child<3>(clk=clk, a=a, replay=replay)
  y = c.y
}
EOF
compile before warm_work
sed 's/child<3>/child<5>/' "$W/src/top.prp" > "$W/new.prp"
mv "$W/new.prp" "$W/src/top.prp"
compile edited warm_work
compile cold cold_work --set lhd.incremental=false
[ "$("$LHD" tool diff "lg:$W/cold" "lg:$W/edited" --structural -q)" = identical ]
python3 - "$W/edited.json" <<'PYCHECK'
import json
import sys
v = json.load(open(sys.argv[1]))["incremental"]["compile"]
assert v["hits"] > 0 and v["misses"] > 0 and v["refused"] == 0 and v["store_failed"] == 0, v
PYCHECK
# The design itself asks for a generic top at its defaults, and no caller does. An edit below it keeps that one, and the
# totals that --stats prints for the whole run do not keep the other files from being restored.
W="$W/default"
mkdir -p "$W/src"
cat > "$W/src/left.prp" <<'EOF'
pub mod left(clk:Clock, a:U8) -> (y:U8@[1]) {
  reg q:U8:[ordering="old"] = 0
  q = a ^ 1
  y = q
}
EOF
sed 's/mod left/mod right/' "$W/src/left.prp" > "$W/src/right.prp"
cat > "$W/src/top.prp" <<'EOF'
const left = import("left.left")
const right = import("right.right")
pub mod top<K=3>(clk:Clock, a:U8) -> (y:U8@[1]) {
  const l = left(clk=clk, a=a)
  const r = right(clk=clk, a=a ^ K)
  y = l.y ^ r.y
}
EOF
compile before warm_work --stats
sed 's/a ^ 1/a ^ 2/' "$W/src/left.prp" > "$W/new.prp"
mv "$W/new.prp" "$W/src/left.prp"
compile edited warm_work --stats
compile cold cold_work --set lhd.incremental=false
[ "$("$LHD" tool diff "lg:$W/cold" "lg:$W/edited" --structural -q)" = identical ]
[ "$("$LHD" tool diff "lg:$W/before" "lg:$W/edited" --structural -q)" != identical ]
python3 - "$W/edited.json" <<'PYCHECK'
import json
import sys
v = json.load(open(sys.argv[1]))["incremental"]["compile"]
assert v["hits"] > 0 and v["misses"] > 0 and v["refused"] == 0 and v["store_failed"] == 0, v
PYCHECK
# One caller binds a constant and another does not, so the module and a copy of it for the constant both exist. An edit above
# them drops the module with its loop body. The copy has no caller either: it must not keep the other files from being restored.
W="$W/copy"
mkdir -p "$W/src"
cat > "$W/src/slot.prp" <<'EOF'
pub mod slot<N=4>(clk:Clock, a:U8, m:U8, k:U1) -> (y:U8@[]) {
  reg q:U8:[ordering="old"] = 0
  mut x:U8 = 0
  for i in 0..<N {
    if m#[i] != 0 {
      x#[i] = a#[i] ^ q#[i]
    }
  }
  y = if k == 0 { q } else { q ^ m }
  q = x
}
EOF
cat > "$W/src/queue.prp" <<'EOF'
const slot = import("slot.slot")
pub mod queue<N=4>(clk:Clock, a:U8, m:U8, k:U1) -> (y:U8@[]) {
  const s = slot<N>(clk=clk, a=a, m=m, k=0)
  const t = slot<N>(clk=clk, a=a, m=m, k=k)
  y = s.y ^ t.y
}
EOF
cat > "$W/src/leaf.prp" <<'EOF'
pub mod leaf(clk:Clock, a:U8) -> (y:U8@[]) {
  reg q:U8:[ordering="old"] = 0
  q = a ^ 1
  y = q
}
EOF
cat > "$W/src/top.prp" <<'EOF'
const queue = import("queue.queue")
const leaf = import("leaf.leaf")
pub mod top(clk:Clock, a:U8, m:U8, k:U1) -> (y:U8@[]) {
  const q = queue<6>(clk=clk, a=a, m=m, k=k)
  const l = leaf(clk=clk, a=a)
  y = q.y ^ l.y
}
EOF
compile before warm_work
edit() {
  sed "$2" "$W/src/$1.prp" > "$W/new.prp"
  mv "$W/new.prp" "$W/src/$1.prp"
  compile "edited_$1" warm_work
  compile "cold_$1" "cold_work_$1" --set lhd.incremental=false
  [ "$("$LHD" tool diff "lg:$W/cold_$1" "lg:$W/edited_$1" --structural -q)" = identical ]
  python3 - "$W/edited_$1.json" <<'PYCHECK'
import json
import sys
v = json.load(open(sys.argv[1]))["incremental"]["compile"]
assert v["hits"] > 0 and v["misses"] > 0 and v["refused"] == 0 and v["store_failed"] == 0, v
PYCHECK
}
edit leaf 's/a ^ 1/a ^ 2/'
edit top 's/q.y/q.y ^ 1/'
echo "PASS: specialized callee survives incremental caller edits"
