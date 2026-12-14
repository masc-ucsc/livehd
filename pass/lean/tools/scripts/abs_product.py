#!/usr/bin/env python3
"""abs_product.py -- the RTL x spec product the abstraction search runs on.

  abs_product.py <product.json> <base.sv> <module> <out dir>

The product is the implementation's observed top with the spec stepped inside it: a copy of the
spec's state in registers (`ss_<reg>`, all zero at the start, as the spec's `init 0`), and one
instance of the spec's combinational step (`abs_dsl.py`'s `<spec>_step`) per slot, chained in slot
order. Slot i fires on its formula (the `.refmap` grammar, over the top's ports); when it fires, its
step instance takes the channel's `sel` constants and the slot's response words, and the state moves
to the instance's next state; otherwise the state passes through. At the clock edge `ss_<reg>`
takes the state after the last slot. So at every cycle `ss_*` is the spec's state after the events
of the cycles before: the spec run that the refinement check (`sym_refmap refmap`) aligns with the
implementation.

Observer outputs (added by `sym_observe.py`), for `sym_verify conj:` (and its `houdini` mode):
- `p_ok`: every slot that fires is allowed in the spec state reached so far in the cycle, and
  presents the channel's observed words: the refinement's `allow` and `obs` targets, from the start
  state, as one Boolean;
- `p_asm`: the assumptions (the `asm` formula of the product file);
- one Boolean per candidate equality `c_<name>`: spec register `<reg>` at the cycle's start (its copy
  `ss_*`, or for a `free_init` register in its start cycle the map value it takes there) equals the
  implementation expression `<expr>` (a candidate refinement map, alpha);
- one Boolean per implementation invariant candidate `i_<name>`.
A conjunct set that contains `p_ok` and is inductive gives, through its kept equalities, a map
under which the refinement check's step obligations hold (the equalities make `ss_*` the map's
value, and the kept implementation conjuncts are the map's invariant). The product decides nothing
by itself: the verdict is `sym_verify`'s, and the trusted refinement verdict is `sym_refmap`'s on
the `.refmap` written from the kept candidates.

product.json:
  {"spec": {"module": <step module>, "step_sv": <file>, "inputs": [[n, w]], "regs": [[n, w]],
            "chans": {<chan>: {"sel": [[<in>, <v>]], "resp": [<in>...], "obs": [<out>...],
                                "allow": "[!]<out>"}}},
   "clk": "clk_i",
   "slots": [{"chan": <chan>, "fire": <bool>, "resp": [<port>...], "obs": [<word>...]}],
   "asm": <verilog expr or "1">,
   "candidates": [{"name": n, "reg": <spec reg>, "expr": <verilog expr>}],
   "invariants": [{"name": n, "expr": <verilog expr>}],
   "extra_body": [<verilog line>...],
   "free_init": [{"reg": <spec reg>, "cond": <verilog>, "expr": <verilog>}]}
(`free_init`: a spec register whose `init` is free takes `expr` in a cycle where `cond` holds, the
start cycle, instead of its copy: the map's value there),
or, for several specs in one product (Houdini over interface constraints: one spec per constraint),
  "specs": [{"prefix": <p>, "spec": {...}, "slots": [...]}] instead of "spec" and "slots", each spec's
  state `ss<p>_*`, its conjunct `p_ok<p>`, and a candidate's "spec": <p> naming the spec of its register.
A slot's response word may be `expr:<verilog>`, where `{st}` stands for the spec state before the slot
(`{st}<reg>`).
<base.sv> holds the observed top with the line `// @PRODUCT@` where the product's body goes. Writes
<out>/prod_base.sv, <out>/prod.sv (after sym_observe.py), <out>/cands.conj (the conj spec: `ok
p_ok`, one line per candidate) and <out>/product_index.json.
"""
import json
import os
import re
import subprocess
import sys

HERE = os.path.dirname(os.path.abspath(__file__))


def vbool(s):
    """A `.refmap` Boolean as a Verilog expression: atoms `in:p`/`out:p` (nonzero), `<atom>==<n>`,
    `1`, `0`; `!`, `&`, `|`, parentheses."""
    out, i = [], 0
    while i < len(s):
        ch = s[i]
        if ch in "()":
            out.append(ch); i += 1
        elif ch == "!":
            out.append("!"); i += 1
        elif ch == "&":
            out.append(" && "); i += 1
        elif ch == "|":
            out.append(" || "); i += 1
        else:
            m = re.match(r"(in:|out:)?([A-Za-z_][A-Za-z0-9_.\[\]]*)(==(\d+))?|([01])", s[i:])
            if not m:
                raise SystemExit(f"cannot read {s[i:]}")
            if m.group(5):
                out.append(f"1'b{m.group(5)}")
            elif m.group(4) is not None:
                out.append(f"({m.group(2)} == {m.group(4)})")
            else:
                out.append(f"(|{m.group(2)})")
            i += len(m.group(0))
    return "".join(out)


def vword(w):
    """A `.refmap` word: `<port>[<lo>:<len>]?<port>.<bit>` (slice and guard optional)."""
    guard = None
    if "?" in w:
        w, g = w.split("?")
        gp, gb = g.rsplit(".", 1)
        guard = (gp.split(":", 1)[1], int(gb))
    m = re.fullmatch(r"(in:|out:)([A-Za-z_][A-Za-z0-9_]*)(\[(\d+):(\d+)\])?", w)
    if not m:
        raise SystemExit(f"cannot read word {w}")
    e = m.group(2)
    if m.group(3):
        lo, ln = int(m.group(4)), int(m.group(5))
        e = f"{e}[{lo + ln - 1}:{lo}]"
    if guard:
        e = f"({guard[0]}[{guard[1]}] ? {e} : '0)" if guard[1] else f"((|{guard[0]}) ? {e} : '0)"
    return e


def build_chain(S, slots, pre, clk, free_init=()):
    """One spec's chain: its state registers `ss<pre>_<reg>`, one step instance per slot, and the
    conjunct `ok<pre>` (every firing slot allowed, with its observed words)."""
    regs, ins, chans = S["regs"], S["inputs"], S["chans"]
    OW = dict(S.get("outputs", []))
    L = [f"  // ---- spec chain {pre or '(main)'}: {S['module']}"]
    fi = {f["reg"]: f for f in free_init}
    for n, w in regs:
        L.append(f"  reg [{w - 1}:0] ss{pre}_{n};")
        if n in fi:
            L.append(f"  wire [{w - 1}:0] st{pre}0_{n} = ({fi[n]['cond']}) ? {w}'({fi[n]['expr']}) : ss{pre}_{n};")
        else:
            L.append(f"  wire [{w - 1}:0] st{pre}0_{n} = ss{pre}_{n};")
    oks = []
    for i, sl in enumerate(slots):
        c = chans[sl["chan"]]
        L.append(f"  // slot {i}: {sl['chan']}")
        L.append(f"  wire pfire{pre}_{i} = {vbool(sl['fire'])};")
        conns = []
        selv = {k: v for k, v in c["sel"]}
        resp = dict(zip(c["resp"], sl.get("resp", [])))
        for n, w in ins:
            if n in resp:
                src = resp[n]
                src = src[5:].replace("{st}", f"st{pre}{i}_") if src.startswith("expr:") else src.split(":", 1)[1]
                conns.append(f".{n}({w}'({src}))")
            elif n in selv:
                conns.append(f".{n}({w}'d{selv[n]})")
            else:
                conns.append(f".{n}({w}'d0)")
        for n, w in regs:
            L.append(f"  wire [{w - 1}:0] nx{pre}{i}_{n};")
            conns.append(f".{n}(st{pre}{i}_{n})")
            conns.append(f".nx_{n}(nx{pre}{i}_{n})")
        for o in sorted(set([c["allow"].lstrip("!")] + c["obs"])):
            L.append(f"  wire [{OW[o] - 1}:0] pout{pre}{i}_{o};")
            conns.append(f".{o}(pout{pre}{i}_{o})")
        L.append(f"  {S['module']} u_step{pre}{i} ({', '.join(conns)});")
        for n, w in regs:
            L.append(f"  wire [{w - 1}:0] st{pre}{i + 1}_{n} = pfire{pre}_{i} ? nx{pre}{i}_{n} : st{pre}{i}_{n};")
        al = c["allow"]
        allow = f"!(|pout{pre}{i}_{al[1:]})" if al.startswith("!") else f"(|pout{pre}{i}_{al})"
        obs = [f"({vword(wd)} == pout{pre}{i}_{o})" for wd, o in zip(sl.get("obs", []), c["obs"])]
        L.append(f"  wire pok{pre}_{i} = !pfire{pre}_{i} || ({' && '.join([allow] + obs)});")
        oks.append(f"pok{pre}_{i}")
    K = len(slots)
    L.append(f"  always @(posedge {clk}) begin")
    for n, _ in regs:
        L.append(f"    ss{pre}_{n} <= st{pre}{K}_{n};")
    L.append("  end")
    return L, " && ".join(oks) or "1'b1"


def build(P):
    clk = P.get("clk", "clk_i")
    L = ["  // ---- the RTL x spec product (abs_product.py)"]
    specs = P.get("specs") or [{"prefix": "", "spec": P["spec"], "slots": P["slots"]}]
    obs = []
    regw = {}
    for sp in specs:
        body, ok = build_chain(sp["spec"], sp["slots"], sp["prefix"], clk, P.get("free_init", []))
        L += body
        obs.append((f"p_ok{sp['prefix']}", 1, ok))
        for n, w in sp["spec"]["regs"]:
            regw[(sp["prefix"], n)] = w
    L += P.get("extra_body", [])
    obs.append(("p_asm", 1, P.get("asm", "1'b1")))
    for c in P.get("candidates", []):
        pre = c.get("spec", "")
        # the spec state at the cycle's start: the copy, or a free register's map value at the start
        obs.append((f"c_{c['name']}", 1, f"st{pre}0_{c['reg']} == {regw[(pre, c['reg'])]}'({c['expr']})"))
    for c in P.get("invariants", []):
        obs.append((f"i_{c['name']}", 1, c["expr"]))
    return L, obs, [f"p_ok{sp['prefix']}" for sp in specs]


def main(argv):
    if len(argv) < 5:
        print(__doc__, file=sys.stderr)
        return 2
    P = json.load(open(argv[1]))
    base, module, out = argv[2], argv[3], argv[4]
    os.makedirs(out, exist_ok=True)
    body, obs, oks = build(P)
    text = open(base).read()
    if "// @PRODUCT@" not in text:
        raise SystemExit(f"{base}: no // @PRODUCT@ line")
    text = text.replace("// @PRODUCT@", "\n".join(body), 1)
    specs = P.get("specs") or [{"spec": P["spec"]}]
    step = "\n".join(open(f).read() for f in sorted({sp["spec"]["step_sv"] for sp in specs}))
    pb = os.path.join(out, "prod_base.sv")
    with open(pb, "w") as f:
        f.write(text + "\n" + step)
    subprocess.run([sys.executable, "-I", os.path.join(HERE, "sym_observe.py"), pb, module,
                    os.path.join(out, "prod.sv")] + [f"{n}:{w}={e}" for n, w, e in obs], check=True)
    lines = ["# candidates (abs_product.py): the product's refinement check and the candidate equalities"]
    lines += [f"{'ok' + o[4:]} {o}" for o in oks]
    lines += [f"{c['name']} c_{c['name']}" for c in P.get("candidates", [])]
    lines += [f"{c['name']} i_{c['name']}" for c in P.get("invariants", [])]
    open(os.path.join(out, "cands.conj"), "w").write("\n".join(lines) + "\n")
    json.dump({"candidates": P.get("candidates", []), "invariants": P.get("invariants", [])},
              open(os.path.join(out, "product_index.json"), "w"), indent=1)
    print(f"product: {len(specs)} spec chain(s), "
          f"{len(P.get('candidates', []))} candidate equalities, {len(P.get('invariants', []))} invariant candidates")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
