#!/usr/bin/env python3
"""abs_channels.py -- infer a component's valid/ready channels from its certificate's port table.

  abs_channels.py <cert.dcert | _io.json> [--name <comp>] [--manifest] [--json]

Reads the `_io.json` sidecar lhd writes beside a certificate (port names, directions, widths)
and groups the ports into channels. A channel is a handshake with a direction seen from the
component (`in`: it receives the payload; `out`: it sends it), the port that says the payload is
there (valid), the port that says it is taken (ready), and the payload fields. The handshake
families it recognizes, in this order (a port joins at most one channel):

| family | ports | fires on |
|---|---|---|
| valid/ready | `<p>valid<s>` and `<p>ready<s'>` of opposite directions (`<s>`, `<s'>` empty, or `_i`/`_o`) | valid & ready |
| req/gnt | `<p>req<s>` and `<p>gnt<s'>` of opposite directions | req & gnt |
| push/full | an input `push<s>` and an output `full<s'>` | push & !full |
| pop/empty | an input `pop<s>` and an output `empty<s'>` (the channel sends: valid is !empty) | !empty & pop |
| valid only | `<p>valid<s>` (or `<p>rvalid<s>`) with no ready: always taken | valid |

The payload of a channel with a prefix `<p>` (for example `s_aw_`) is every other port of that
prefix and of the valid port's direction; its field names are the rest of the port name. A
channel without a prefix (`valid_i`, `push_i`) takes the ports of the valid port's direction and
suffix that no other channel takes and that are not clocks, resets or test inputs (`data_i`, field
`data`). Ports left over are reported (clocks, resets, configuration inputs, status outputs).

Output: one line per channel (`<name> <dir> fires:<formula> fields:<f>=<port>,...`), or with
`--manifest` the manifest's `chan` lines (formats/abstraction.md) and an `env` line for the
left-over inputs, or with `--json` the same as JSON. A response channel that carries an ID field
(`id`) is reported with the key it may be split by (`key:id`): a spec with one channel per ID
splits it there.
"""
import json
import os
import re
import sys

NON_PAYLOAD = re.compile(r"^(clk|clock|rst|reset|testmode|test_mode|scan)", re.I)


def load_ports(path):
    if path.endswith(".dcert"):
        path = os.path.join(os.path.dirname(path) or ".", os.path.basename(path)[:-len(".dcert")] + "_io.json")
    j = json.load(open(path))
    ports = []
    for kind, d in (("inputs", "in"), ("outputs", "out")):
        for p in sorted(j[kind], key=lambda p: p["ordinal"]):
            ports.append({"name": p["name"], "dir": d, "width": p["width"]})
    return ports, j.get("top", "")


def opp(d):
    return "out" if d == "in" else "in"


def split_name(n, key):
    """(<prefix>, <suffix>) when `n` is <prefix><key><suffix> with <suffix> empty, `_i` or `_o`."""
    m = re.fullmatch(rf"(.*?){key}(_[io])?", n)
    if not m:
        return None
    return m.group(1), m.group(2) or ""


def find_partner(by_name, prefix, key, dir_, used):
    """The port <prefix><key>[<_i|_o>] of direction `dir_` not yet used."""
    for suf in ("", "_i", "_o"):
        p = by_name.get(prefix + key + suf)
        if p and p["dir"] == dir_ and p["name"] not in used:
            return p
    return None


def infer(ports):
    by_name = {p["name"]: p for p in ports}
    used = set()
    chans = []

    def payload(prefix, dir_, suffix, skip):
        out = []
        if prefix:
            for p in ports:
                if p["name"] in used or p["name"] in skip or p["dir"] != dir_:
                    continue
                if p["name"].startswith(prefix) and len(p["name"]) > len(prefix):
                    f = p["name"][len(prefix):]
                    if suffix and f.endswith(suffix):
                        f = f[:-len(suffix)]
                    out.append((f, p))
        return out

    def add(name, dir_, valid, vneg, ready, rneg, fields, family):
        for p in [valid, ready] + [f[1] for f in fields]:
            if p is not None:
                used.add(p["name"])
        c = {"name": name, "dir": dir_, "family": family, "valid": valid["name"], "validNeg": vneg,
             "ready": ready["name"] if ready else None, "readyNeg": rneg,
             "fields": [(f, p["name"], p["width"]) for f, p in fields]}
        if any(f == "id" for f, _, _ in c["fields"]):
            c["key"] = "id"
        chans.append(c)

    # prefixed families first (valid/ready, req/gnt), then the unprefixed ones
    for vkey, rkey, fam in (("valid", "ready", "valid/ready"), ("req", "gnt", "req/gnt")):
        for p in ports:
            if p["name"] in used:
                continue
            s = split_name(p["name"], vkey)
            if not s:
                continue
            prefix, suf = s
            r = find_partner(by_name, prefix, rkey, opp(p["dir"]), used)
            if r is None:
                continue
            fields = payload(prefix, p["dir"], suf, {p["name"], r["name"]})
            name = prefix.rstrip("_") or f"{vkey}_{p['dir']}"
            add(name, p["dir"], p, False, r, False, fields, fam)
    # push/full (receives), pop/empty (sends)
    for p in ports:
        if p["name"] in used or p["dir"] != "in":
            continue
        s = split_name(p["name"], "push")
        if s:
            r = find_partner(by_name, s[0], "full", "out", used)
            if r:
                add((s[0].rstrip("_") or "push"), "in", p, False, r, True, [], "push/full")
                continue
        s = split_name(p["name"], "pop")
        if s:
            e = find_partner(by_name, s[0], "empty", "out", used)
            if e:
                add((s[0].rstrip("_") or "pop"), "out", e, True, p, False, [], "pop/empty")
    # valid only (always taken): <p>valid or <p>rvalid without a ready
    for p in ports:
        if p["name"] in used:
            continue
        s = split_name(p["name"], "rvalid") or split_name(p["name"], "valid")
        if s:
            prefix = s[0]
            fields = payload(prefix, p["dir"], s[1], {p["name"]})
            add((prefix.rstrip("_") or "valid") + ("_r" if "rvalid" in p["name"] else ""), p["dir"], p, False, None,
                False, fields, "valid only")
    # unprefixed channels: the left-over data ports of the channel's direction and suffix
    # (`data_i` for a channel that receives, `data_o` for one that sends); status outputs such as
    # a FIFO's fill level or an arbiter's index stay over
    for c in chans:
        if c["fields"]:
            continue
        sufv = "_i" if c["dir"] == "in" else "_o"
        for p in ports:
            if p["name"] in used or p["dir"] != c["dir"] or NON_PAYLOAD.match(p["name"]):
                continue
            if re.fullmatch(r"(w|r)?data" + sufv, p["name"]):
                c["fields"].append((p["name"][:-2], p["name"], p["width"]))
                used.add(p["name"])
    rest = [p for p in ports if p["name"] not in used]
    return chans, rest


def fires(c):
    v = ("!" if c["validNeg"] else "") + ("in:" if (c["dir"] == "in") else "out:") + c["valid"]
    if c["ready"] is None:
        return v
    r = ("!" if c["readyNeg"] else "") + ("out:" if c["dir"] == "in" else "in:") + c["ready"]
    return f"{v}&{r}"


def manifest_lines(comp, chans, rest):
    L = []
    for c in chans:
        if c["ready"] is None:
            continue   # a valid-only channel has no ready port: reported, not a manifest channel
        v = ("!" if c["validNeg"] else "") + c["valid"]
        r = ("!" if c["readyNeg"] else "") + c["ready"]
        f = ",".join(f"{n}={p}" for n, p, _ in c["fields"])
        L.append(f"chan {comp} {c['name']} {c['dir']} valid:{v} ready:{r} fields:{f}")
    ins = [p["name"] for p in rest if p["dir"] == "in"]
    for c in chans:
        if c["ready"] is None and c["dir"] == "in":
            ins += [c["valid"]] + [p for _, p, _ in c["fields"]]
    if ins:
        L.append(f"env {comp} {','.join(ins)}")
    return L


def main(argv):
    if len(argv) < 2:
        print(__doc__, file=sys.stderr)
        return 2
    ports, top = load_ports(argv[1])
    comp = argv[argv.index("--name") + 1] if "--name" in argv else (top or "comp")
    chans, rest = infer(ports)
    if "--json" in argv:
        json.dump({"component": comp, "channels": chans, "rest": rest}, sys.stdout, indent=1)
        print()
    elif "--manifest" in argv:
        print("\n".join(manifest_lines(comp, chans, rest)))
    else:
        for c in chans:
            key = f" key:{c['key']}" if "key" in c else ""
            print(f"{c['name']} {c['dir']} {c['family']} fires:{fires(c)} "
                  f"fields:{','.join(f'{n}={p}' for n, p, _ in c['fields'])}{key}")
        print("rest: " + " ".join(f"{p['dir']}:{p['name']}" for p in rest))
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
