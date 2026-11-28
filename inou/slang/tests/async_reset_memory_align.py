#!/usr/bin/env python3
# This file is distributed under the BSD 3-Clause License. See LICENSE for details.
"""Helpers of async_reset_memory_align_test.sh.

`cert <lean-dir> <top>`: the canonical form of a verified-compiler
certificate. Reads `<dir>/<top>_Lgraph.lean` and `<dir>/<top>_io.json` (what
`lhd compile --emit-dir lean:<dir> --set formal.lean.mode=verified_compiler`
writes) and prints one line per memory record, flop record and output.
Slot numbers and node origins depend on how a frontend built the LGraph, so a
slot is printed as the expression it computes instead: a primary input by its
NAME, a constant by width and value, an operator by its op, width and operands,
recursively. A one-operand Or/And of the operand's own width is the identity
and is skipped. A memory record prints aw, dw, depth, its clock's name, the
power-on contents and the expressions of asyncImg (the stored image with the
asynchronous reset applied) and nextImg (the image after the commit). A long
subterm is numbered (#k=...) where it first appears in a line and written #k
after that.

`decl <unit.prp> <memory>`: the declaration of a register memory in a Pyrope
unit, normalized for comparison: attributes whose name starts with `__` (the
reader's internal ones) are dropped; a `reset_pin=` that names a signal that
is not a port of the module is written `reset_pin=<wire>` (the name of an
internal wire is free; what it computes is compared through the certificate);
and a multi-dimensional `[a][b]T` with a nested-tuple initializer is written
as the flat `[a*b]T` with the row-major flat tuple. Prints the normalized line,
then `flattened` on a second line when the last rule applied.
"""

import json
import re
import sys


def split_top_level(body, sep=","):
  parts, depth, cur = [], 0, []
  for ch in body:
    if ch in "([{":
      depth += 1
    elif ch in ")]}":
      depth -= 1
    if ch == sep and depth == 0:
      parts.append("".join(cur).strip())
      cur = []
    else:
      cur.append(ch)
  if "".join(cur).strip():
    parts.append("".join(cur).strip())
  return parts


def field_array(text, name):
  """The top-level `name := #[ ... ]` array of the design certificate."""
  m = re.search(r"\b" + name + r"\s*:=\s*#\[", text)
  if not m:
    return []
  i, depth = m.end(), 1
  start = i
  while depth:
    if text[i] == "[":
      depth += 1
    elif text[i] == "]":
      depth -= 1
    i += 1
  return split_top_level(text[start:i - 1])


def record_fields(rec):
  rec = rec.strip()
  assert rec.startswith("{") and rec.endswith("}"), rec
  out = {}
  for part in split_top_level(rec[1:-1]):
    k, _, v = part.partition(":=")
    out[k.strip()] = v.strip()
  return out


def parse_int(tok):
  tok = tok.strip()
  while tok.startswith("(") and tok.endswith(")"):
    tok = tok[1:-1].strip()
  m = re.fullmatch(r"Int\.ofNat\s+(\d+)", tok)
  if m:
    return int(m.group(1))
  m = re.fullmatch(r"Int\.negSucc\s+(\d+)", tok)
  if m:
    return -int(m.group(1)) - 1
  return int(tok)


def nat_list(v):
  v = v.strip()
  assert v.startswith("#[") and v.endswith("]"), v
  inner = v[2:-1].strip()
  return [int(x) for x in split_top_level(inner)] if inner else []


class Cert:
  def __init__(self, lean_dir, top):
    with open(f"{lean_dir}/{top}_Lgraph.lean") as f:
      text = f.read()
    m = re.search(r"def\s+\S+_designCert\s*:\s*DesignCert\s*:=", text)
    text = text[m.end():] if m else text
    with open(f"{lean_dir}/{top}_io.json") as f:
      io = json.load(f)
    self.inputs = {d["ordinal"]: d["name"] for d in io.get("inputs", [])}
    self.outputs_io = {d["ordinal"]: d["name"] for d in io.get("outputs", [])}
    self.mem_io = {d["ordinal"]: d for d in io.get("memories", [])}
    self.flop_io = {d.get("ordinal", i): d for i, d in enumerate(io.get("flops", []))}
    self.sources = field_array(text, "sources")
    self.nodes = [record_fields(n) for n in field_array(text, "nodes")]
    self.outputs = [record_fields(o) for o in field_array(text, "outputs")]
    self.flops = [record_fields(f) for f in field_array(text, "flops")]
    self.memories = [record_fields(mm) for mm in field_array(text, "memories")]
    self.clocks = [record_fields(c).get("name", "").strip('"') for c in field_array(text, "clocks")]
    self.memo = {}

  def leaf(self, slot):
    s = self.sources[slot]
    toks = s.split(None, 1)
    kind = toks[0].split(".")[-1]
    args = toks[1] if len(toks) > 1 else ""
    if kind == "input":
      idx, w = args.split()
      return f"in:{self.inputs.get(int(idx), idx)}/{w}"
    if kind == "const":
      w, v = args.split(None, 1)
      return f"c{w}:{parse_int(v)}"
    if kind == "memImg":
      idx = int(args.split()[0])
      return f"mem:{self.mem_name(idx)}"
    if kind in ("flopQ", "flopQAsync"):
      idx = int(args.split()[0])
      return f"{kind}:{self.flop_name(idx)}({' '.join(args.split()[1:])})"
    return f"{kind}({args})"

  def mem_name(self, idx):
    d = self.mem_io.get(idx)
    return d.get("inst") or d.get("name") if d else str(idx)

  def flop_name(self, idx):
    d = self.flop_io.get(idx)
    return d.get("name", str(idx)) if d else str(idx)

  def expr(self, slot, table):
    """Hash-consed expression text of `slot`; `table` numbers shared subterms."""
    if slot < len(self.sources):
      return self.leaf(slot)
    n = self.nodes[slot - len(self.sources)]
    op = n["op"].replace("LGraphOp.", "")
    w = int(n["width"])
    deps = nat_list(n["deps"])
    if op in ("Op_Or", "Op_And") and len(deps) == 1 and self.width(deps[0]) == w:
      return self.expr(deps[0], table)
    key = (op, w, tuple(self.expr(d, table) for d in deps))
    text = f"{op}/{w}(" + ", ".join(key[2]) + ")"
    if len(text) > 60:
      if key in table:
        return f"#{table[key]}"
      table[key] = len(table)
      return f"#{table[key]}={text}"
    return text

  def width(self, slot):
    if slot < len(self.sources):
      toks = self.sources[slot].split()
      kind = toks[0].split(".")[-1]
      if kind == "input":
        return int(toks[2])
      if kind == "const":
        return int(toks[1])
      return -1
    return int(self.nodes[slot - len(self.sources)]["width"])

  def lines(self, memories_only):
    out = []
    for i, mm in enumerate(self.memories):
      table = {}
      clock = int(mm.get("clock", "0"))
      asy = mm.get("asyncImg", "none")
      asy_text = "none" if asy == "none" else self.expr(int(asy.split()[-1]), table)
      out.append(f"memory {self.mem_name(i)}: aw={mm['aw']} dw={mm['dw']} depth={mm.get('depth', '-')} "
                 f"clock={self.clocks[clock] if clock < len(self.clocks) else clock} init={mm.get('init', '#[]')} "
                 f"commits={mm.get('commits', '#[]')}")
      out.append(f"memory {self.mem_name(i)}: asyncImg={asy_text}")
      if not memories_only:
        out.append(f"memory {self.mem_name(i)}: nextImg={self.expr(int(mm['nextImg']), table)}")
    if memories_only:
      return out
    for i, fl in enumerate(self.flops):
      table = {}
      fields = {k: v for k, v in fl.items() if k not in ("din", "enable", "resetPin")}
      out.append(f"flop {self.flop_name(i)}: {sorted(fields.items())} din={self.expr(int(fl['din']), table)}")
    for i, o in enumerate(self.outputs):
      table = {}
      out.append(f"output {self.outputs_io.get(i, i)}: {self.expr(int(o['slot']), table)}")
    return out


def flatten_tuple(text):
  """`((1, 2), (3, 4))` -> `(1, 2, 3, 4)`; a scalar stays as it is."""
  text = text.strip()
  if not text.startswith("("):
    return text
  items = []

  def walk(t):
    t = t.strip()
    if t.startswith("(") and t.endswith(")"):
      for part in split_top_level(t[1:-1]):
        walk(part)
    else:
      items.append(t)

  walk(text)
  return "(" + ", ".join(items) + ")"


def mem_decl(prp, mem):
  with open(prp) as f:
    text = f.read()
  header = re.search(r"^\s*(?:pub\s+)?mod\s+[^(]*\(([^)]*)\)", text, re.M)
  ports = set()
  if header:
    for p in split_top_level(header.group(1)):
      ports.add(p.split(":")[0].strip())
  m = re.search(r"^\s*reg\s+" + re.escape(mem) + r":.*$", text, re.M)
  if not m:
    return None, False
  line = m.group(0).strip()
  # reg <mem>:<dims><elem>:[<attrs>] = <init>
  d = re.fullmatch(r"reg\s+(\w+):((?:\[\d+\])+)(\w+)(?::\[(.*)\])?\s*=\s*(.*)", line)
  if not d:
    return line, False
  name, dims, elem, attrs, init = d.groups()
  sizes = [int(x) for x in re.findall(r"\[(\d+)\]", dims)]
  flattened = len(sizes) > 1
  total = 1
  for x in sizes:
    total *= x
  kept = []
  for a in split_top_level(attrs or ""):
    key, _, val = a.partition("=")
    if key.strip().startswith("__"):
      continue
    if key.strip() == "reset_pin" and val.strip() not in ports:
      a = "reset_pin=<wire>"
    kept.append(a.strip())
  out = f"reg {name}:[{total}]{elem}"
  if attrs is not None:
    out += ":[" + ", ".join(kept) + "]"
  out += " = " + (flatten_tuple(init) if flattened else init.strip())
  return out, flattened


def main():
  if len(sys.argv) >= 4 and sys.argv[1] == "cert":
    cert = Cert(sys.argv[2], sys.argv[3])
    for line in cert.lines("--memories-only" in sys.argv[4:]):
      print(line)
    return 0
  if len(sys.argv) == 4 and sys.argv[1] == "decl":
    line, flattened = mem_decl(sys.argv[2], sys.argv[3])
    if line is None:
      print(f"no register memory '{sys.argv[3]}' in {sys.argv[2]}", file=sys.stderr)
      return 1
    print(line)
    if flattened:
      print("flattened")
    return 0
  print(__doc__, file=sys.stderr)
  return 2


if __name__ == "__main__":
  sys.exit(main())
