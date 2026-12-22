#!/bin/bash
# This file is distributed under the BSD 3-Clause License. See LICENSE for details.
# Verify the individual goals, since another failing goal can also give exit 10.
set -eu
lhd="$PWD/lhd/lhd"
cd "${TEST_TMPDIR:-$(mktemp -d)}"

verify() {
  local expected=$1 rc=0
  shift
  "$lhd" formal verify "$@" --set formal.bound=4 --workdir "w_$1_$expected" > result 2>&1 || rc=$?
  if [ "$rc" -ne "$expected" ]; then
    echo "Expected exit $expected for $*, got $rc"
    cat result
    exit 1
  fi
}

goal() {
  grep -E '^  (assume|assert) ' result | grep -F "'$1'" | grep -F "$2" || { cat result; exit 1; }
}

# Only the chosen top may treat a precondition as an environment constraint.
cat > child.prp <<'EOF'
pub mod core(a:U8) -> (o:U8@[])
  requires(a < 100, "small")
  ensures(o < 100, "limited")
{
  o = a
}
EOF
cat > parent.prp <<'EOF'
const child = import("child.core")
pub mod core(a:U8) -> (o:U8@[]) {
  o = child(a=a)
}
EOF
verify 0 child.prp
goal requires.small UNCHECKED
goal ensures.limited PROVEN-full
verify 10 parent.prp --top parent.core
goal requires.small REFUTED-cex

# A generic call can inline into the sole graph without becoming the top.
cat > generic.prp <<'EOF'
comb small<W>(a:Unsigned(bits=W)) -> (o:U8)
  requires(a < 100, "small")
{
  o = a
}
pub mod outer(a:U8) -> (o:U8@[])
  ensures(o == a, "identity")
{
  o = small<W=8>(a)
}
EOF
verify 10 generic.prp --set compile.upass.inline=true
goal requires.small REFUTED-cex

# An assignment in a helper could otherwise make its own assertion true.
cat > write.verify.prp <<'EOF'
const dut = import("child.core")
formal core.change {
  mut d = dut
  d.o = 0
  assert(d.o == 0, "bogus")
}
EOF
verify 2 child.prp write.verify.prp --top child.core
grep -F "unsupported statement in formal block" result || { cat result; exit 1; }

# A protocol-only signature supplies a model to the helper. The sender can
# change data during a stall and can issue twice before a response.
cat > Link.prp <<'EOF'
pub protocol link(a) -> (d)
  token tx::[max=1](
    req=(port=a, stable=true),
    resp=(port=d),
    pair=order,
  )
EOF
cat > unstable.prp <<'EOF'
const link = import("Link.link")
pub mod unstable(ready:Bool, resp:Bool, x:U4) -> (o:U4@[], v:Bool@[])
  uses bus = link(a=(data=o, retry=!ready, valid=v), d=(valid=resp))
{
  v = true
  o = x
}
EOF
cat > unstable.verify.prp <<'EOF'
const dut = import("unstable.unstable")
formal unstable.count {
  mut m = dut
  assert(m.bus.tx.len() <= 1, "limit")
}
EOF
verify 10 unstable.prp unstable.verify.prp --top unstable
goal token.bus.tx.stable.req REFUTED-cex
goal token.bus.tx.capacity REFUTED-cex
goal limit PROVEN-full

# The tag is part of the stalled token even without a separate data field.
cat > tagshift.prp <<'EOF'
pub mod tagshift(x:U4) -> (id:U4@[], v:Bool@[])
  token tx(
    req=(valid=v, retry=true, tag=id, stable=true),
    resp=(valid=false),
    pair=one,
  )
{
  v = true
  id = x
}
EOF
verify 10 tagshift.prp
goal token.tx.stable.req REFUTED-cex

cat > relaxed.prp <<'EOF'
pub mod relaxed(x:U4) -> (o:U4@[], v:Bool@[])
  token tx(
    req=(valid=v, retry=true, stable=false, data=o),
    resp=(valid=false),
    pair=one,
  )
  ensures(v, "offered")
{
  v = true
  o = x
}
EOF
verify 0 relaxed.prp
goal ensures.offered PROVEN-full

# A stalled offer cannot bypass a false hop condition.
cat > late.prp <<'EOF'
pub mod late(go:Bool, x:U4) -> (o:U4@[], v:Bool@[])
  token tx(
    req=(valid=go, data=x),
    resp=(valid=v, retry=true, when=false, data=o),
    pair=order,
  )
{
  v = go
  o = x
}
EOF
verify 10 late.prp
goal token.tx.order REFUTED-cex

# A computed index of a one-entry queue can only select its one slot.
cat > slot.prp <<'EOF'
pub mod slot(push:Bool, x:U4) -> (o:U4@[], v:Bool@[])
  token tx(
    req=(valid=push, data=x),
    resp=(valid=v, data=o),
    pair=one,
  )
  ensures(!v or tx[tx.len() - 1] == o, "last")
{
  reg q:U4 = 0
  reg full:Bool = false
  v = full
  o = q
  q = x
  full = push
}
EOF
verify 0 slot.prp
goal ensures.last PROVEN
