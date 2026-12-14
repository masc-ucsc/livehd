#!/usr/bin/env python3
"""abs_rank.py -- progress ranks from templates, chosen per channel by the refinement checker.

A `.refmap` proves progress when every channel carries a rank and a selector (`chan ...
rank:<rank>/<sel>`) and the environment's requirements are listed (`req`). The checker's rank
obligations of a channel (`rankLe`, `rankLt`, `rankSel`) read only that channel's rank and selector
(and the map, the invariant and the requirements), so the ranks of different channels can be
searched independently: this module builds every candidate of every channel as observer outputs
of one observed top, writes one `.refmap` per candidate index k (channel c takes its k-th candidate,
or its last one when it has fewer), runs `sym_refmap` on each, and takes for each channel the first
k under which none of its rank obligations failed. The final `.refmap` with the chosen ranks is then
checked once more as a whole (the trusted verdict). Untrusted search: only that run counts.

Rank templates (`templates`), each a candidate (rank Verilog, rank width, selector Verilog), from the
most specific to the most general; a design family instantiates them on its channels and storage
structures (`abs_search.structures`):
- `zero(own)`: rank 0; the selector names the channel's own requirement (it fires once the
  environment does its part: a buffer whose ready is "not full", a slave that accepts whenever the
  spec allows);
- `blocked(ready, own, other)`: rank `!ready`; the selector waits on the own requirement while
  ready, else on another requirement (a queue that frees when another channel fires);
- `drain(ready, head, done, own, other)`: rank `ready ? 0 : head - done + 1`; a queue whose head
  entry needs `head - done` more events of another channel before the channel is ready (the head
  burst's beats still to come);
- `slot_dist(at, k, pw, own)`: a slot-form channel of slot k on a circular buffer whose events use
  the slot a pointer names: the events still needed before the pointer reaches k;
- `head_key(valid, key, k, own)`: rank `(valid && key == k) ? 0 : 1`: a keyed output (one spec
  channel per key) served from a queue's head: key k's channel waits until its entry is the head;
- `cost_ahead(entries, k, own, internal)`: a keyed output whose queue entries take several events
  each: the rank is the cost of every entry ahead of key k's first one (`cost(entry)`), plus its own
  first step; the selector waits on the output while it is busy and on internal work otherwise.

Selectors are the `.refmap`'s: 0 internal work, j+1 the j-th `req` line.

    abs_rank.py fails <sym_refmap log>        (print the failed targets by channel)
"""
import json
import os
import re
import sys
from concurrent.futures import ThreadPoolExecutor


def clog2(n):
    return max(1, (n - 1).bit_length())


# ---------------------------------------------------------------------------------------------
# templates


def zero(own):
    return ("1'b0", 1, f"{own}")


def blocked(ready, own, other):
    return (f"!({ready})", 1, f"({ready}) ? {own} : {other}")


def drain(ready, head, done, own, other, w=9):
    return (f"({ready}) ? {w}'d0 : {w}'({head}) - {w}'({done}) + {w}'d1", w, f"({ready}) ? {own} : {other}")


def slot_dist(at, k, pw, own):
    """A slot-form channel of slot k (`abs_dsl.Buffers.cert_spec`) on a circular buffer whose
    events use the slot `at` names (a write or read pointer of `pw` bits): the rank is the number of
    events before the pointer reaches k (`k - at` modulo the depth), each the channel's own
    requirement."""
    return (f"{pw}'({pw}'d{k} - {at})", pw, f"{own}")


def head_key(valid, key, k, own):
    return (f"!(({valid}) && ({key}) == {k})", 1, f"{own}")


def cost_ahead(entries, k, own, internal="0", busy=None, head_cost_busy=None, w=12):
    """`entries`: [(valid, key, cost)] from the head, Verilog each; key k's first entry p: the rank
    is the costs of the entries before p plus its own first step (1, or 0 when the head is busy and
    p is the head). `busy` and `head_cost_busy`: the head's cost while busy (its remaining events);
    the selector waits on `own` while busy, on `internal` otherwise."""
    parts = []
    costs = []
    for p, (v, key, c) in enumerate(entries):
        cp = f"(({busy}) ? {w}'({head_cost_busy}) : {w}'({c}))" if (p == 0 and busy) else f"{w}'({c})"
        costs.append(cp)
        before = " && ".join(f"!(({entries[q][0]}) && ({entries[q][1]}) == {k})" for q in range(p))
        first = f"({v}) && ({key}) == {k}" + (f" && {before}" if before else "")
        ahead = " + ".join(costs[:p]) or f"{w}'d0"
        own_step = f"(({busy}) ? {w}'d0 : {w}'d1)" if (p == 0 and busy) else f"{w}'d1"
        parts.append(f"(({first}) ? ({ahead} + {own_step}) : {w}'d0)")
    sel = f"({busy}) ? {own} : {internal}" if busy else f"{own}"
    return (" | ".join(parts) or f"{w}'d0", w, sel)


# ---------------------------------------------------------------------------------------------
# the search


def observers(cands, sel_w=4):
    """Observer outputs for every candidate: [(name, width, Verilog)]; cands {chan: [(rank, w, sel)]}."""
    out = []
    for c, L in cands.items():
        for k, (rk, w, sl) in enumerate(L):
            out.append((f"rk_{c}_{k}", w, rk))
            out.append((f"sl_{c}_{k}", sel_w, f"{sel_w}'({sl})"))
    return out


def with_ranks(lines, choice, strip=False):
    """The `.refmap` lines with each `chan <c>` line given `rank:rk_<c>_<k>/sl_<c>_<k>` (`choice`
    {chan: k}); an existing `rank:` is replaced. With `strip`, a channel not in `choice` (or chosen
    None) loses its `rank:`: it is checked for safety only, and progress is not claimed for it."""
    out = []
    for l in lines:
        w = l.split()
        if len(w) >= 2 and w[0] == "chan" and (w[1] in choice or strip):
            w = [x for x in w if not x.startswith("rank:")]
            k = choice.get(w[1])
            if k is not None:
                w.append(f"rank:rk_{w[1]}_{k}/sl_{w[1]}_{k}")
            l = " ".join(w)
        out.append(l)
    return out


def fails(log_text):
    """The failed targets of a `sym_refmap` run, by channel: {chan: [rankLe|rankLt|rankSel|...]};
    the key `None` holds the failures that name no ranked channel (safety)."""
    m = re.findall(r"RESULT: NOT A REFINEMENT[^\[]*\[([^\]]*)\]", log_text)
    out = {}
    if not m:
        return out
    for t in m[-1].split(","):
        t = t.strip()
        mm = re.fullmatch(r"(rankLe|rankLt|rankSel)\s+(\S+)", t)
        if mm:
            out.setdefault(mm.group(2), []).append(mm.group(1))
        elif t:
            out.setdefault(None, []).append(t)
    return out


def search(lines, cands, run, out, jobs=3):
    """Pick per channel the first candidate whose rank obligations hold. `lines`: the `.refmap`
    lines (the observed top must carry `observers(cands)`); `run(refmap path, tag)` runs
    `sym_refmap` and returns its log text. Returns (choice {chan: k or None}, records)."""
    K = max(len(L) for L in cands.values())
    os.makedirs(out, exist_ok=True)

    def one(k):
        choice = {c: min(k, len(L) - 1) for c, L in cands.items()}
        f = os.path.join(out, f"rank_k{k}.refmap")
        open(f, "w").write("\n".join(with_ranks(lines, choice)) + "\n")
        return k, choice, run(f, f"k{k}")

    with ThreadPoolExecutor(max_workers=jobs) as ex:
        res = sorted(ex.map(one, range(K)))
    recs, best = [], {c: None for c in cands}
    for k, choice, text in res:
        F = fails(text)
        ok = "REFINEMENT PROVED" in text
        recs.append({"k": k, "proved": ok, "fails": {str(c): v for c, v in F.items()}})
        for c in cands:
            if best[c] is None and choice[c] == min(k, len(cands[c]) - 1) and (ok or c not in F) and None not in F:
                best[c] = choice[c]
    return best, recs


def main(argv):
    if len(argv) >= 3 and argv[1] == "fails":
        print(json.dumps({str(k): v for k, v in fails(open(argv[2]).read()).items()}))
        return 0
    print(__doc__, file=sys.stderr)
    return 2


if __name__ == "__main__":
    sys.exit(main(sys.argv))
