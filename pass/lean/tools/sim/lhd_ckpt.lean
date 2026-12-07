/-
# `lhd_ckpt` — check, compare and make `lhdcert-ckpt v1` checkpoints

```
lhd_ckpt check     <cert> <ckpt>                 parse (digest) and validate against the certificate
lhd_ckpt diff      <a.ckpt> <b.ckpt>             first difference, or SAME
lhd_ckpt seal      <in.ckpt> <out.ckpt>          recompute the digest of a hand-edited checkpoint
lhd_ckpt normalize <in.ckpt> <out.ckpt>          sort words, drop words equal to the default, reseal
lhd_ckpt init      <cert> <out.ckpt> [reset|zero]  the power-on state (default reset) at cycle 0
lhd_ckpt to-state  <cert> <ckpt> <out>           the same state as an lgraph-sim `--state` file
lhd_ckpt import-lhd <cert> <lhd-sim ckpt dir> <out.ckpt> [inst:<prefix>] [map:<file>] [fill] [emit-map]
                    [sim:<lhd sim folder>]
```

`import-lhd` converts a checkpoint `lhd sim` wrote into `lhdcert-ckpt v1`, so the C++ simulator can
fast-forward and a Lean route continue. It reads `lhd sim`'s checkpoint folder
`<simroot>/ckpt/<test>/c<N>/` (the layout since 2026-11-21): `state.bin` (the DUT state words),
`frame.bin` (the testbench's, not read) and `meta.json` (`cycle`, `words`). The layout of
`state.bin` comes from `<simroot>/sim/drv.tb.json` (each test's instances: `var`, `stem`, `base`,
the instance's first word) and `<simroot>/sim/<stem>.dut.json` (each field's `name`, `kind` 2 flop /
3 memory, `bits`, `word`, `entries`, and a memory's `stride_bits`). A value is `bits` bits from bit
`(base + word) * 64`, low bits first; memory entry `e` is `e * stride_bits` bits further. The stride
is lhd sim's, recorded in the `.dut.json` by its state layout rule (`Native_array_layout` in
LiveHD's core/sim_native_abi.hpp); this reader does not re-derive it. `sim:<dir>` gives the
`sim` folder when the checkpoint was moved. The earlier layout (`ckp<N>/` with `regs.json`), which
`lhd sim` has not written since 2026-11-21, is refused (exit 2), naming the current one.
Flops and memories are matched by identity: the `_io.json` beside the certificate (schema 2) gives
each one's `sim`, the name `lhd sim` gives it (its `.dut.json` field's `name`, computed by lhd sim's
own rules, LiveHD's graph/sim_names.hpp), hierarchical designs included:
- flop `k` is the flop field (kind 2) `<inst>.<sim>`, memory `k` the memory field (kind 3)
  `<inst>.<sim>`: the keys `lhd sim --list-signals` prints. `inst` is the testbench's instance name
  (`var`), found when the checkpoint holds one instance unless given.
- A sidecar without `schema_version` 2 (schema 1 has no `sim`) is refused (exit 2), naming the file
  and what is missing, with nothing written. A `null` `sim` (the exporter could not know lhd sim's
  name: an element with no name, or a name two elements share) gives no key.
- `map:<file>` overrides names, one line each: `flop <ordinal> <key>` or `mem <ordinal> <key>` (a
  key as `lhd sim --list-signals` names it, `<inst>.<field>`). `emit-map` prints the mapping used,
  in that format.
- A flop or memory with no key, or whose key the checkpoint does not have, is refused, naming it;
  `fill` takes its power-on value instead and says so. Flop keys no flop claims are listed. A
  field whose width is not the certificate's is refused.
- A memory word past the memory's depth must be 0. The cycle is `meta.json`'s `cycle`.
- The layout's version, `layout_version` in `meta.json` and in each `.dut.json`, must be one this
  reader knows (1, `knownLayout`); another is refused (exit 2), naming the file and the version.
  Every key it reads must be there: `meta.json`'s `cycle`, `words` (which must match `state.bin`'s
  size) and `layout_version`, a `.dut.json`'s `layout_version` and `fields`, each field's `name`,
  `kind`, `bits`, `word` and `entries`, and a memory's `stride_bits`. A missing one is a layout
  this reader does not know: refused (exit 2), naming the file and the key, with nothing written.

`<cert>` is a DCERT4 file, admitted with `CertIO.readCertChecked`. Exit codes: 0 ok / SAME, 1 refused / DIFFER,
2 usage or I/O, 3 the checkpoint does not parse.

The format and every refusal are in `Compiler/Ckpt.lean`; `pass/lean/tools/formats/ckpt.md`
documents them.
-/
import LeanSemanticPrimitives.Compiler.Ckpt
import LeanSemanticPrimitives.Compiler.CertIOCodec
import LeanSemanticPrimitives.Compiler.DirectTrace
import HDLProof.Run.IoMeta

open Compiler Compiler.Ckpt

/-- `CertIO.loadCert`: read the file, admit it with `readCertChecked`. -/
def loadCert (path : String) : IO DesignCert := CertIO.loadCert path

def readCkpt (path : String) (checkDigest : Bool := true) : IO (Except String Ckpt) := do
  return parse (← IO.FS.readBinFile path) checkDigest

def usage : String :=
  "usage: lhd_ckpt check <cert> <ckpt> | diff <a> <b> | seal <in> <out> | normalize <in> <out>\n" ++
  "       | init <cert> <out> [reset|zero] | to-state <cert> <ckpt> <out>\n" ++
  "       | import-lhd <cert> <lhd-sim ckpt dir> <out> [inst:<prefix>] [map:<file>] [fill] [emit-map]\n" ++
  "         [sim:<lhd sim folder>]"

/-! ## Importing an `lhd sim` checkpoint -/

/-- An `lhd sim` checkpoint as `import-lhd` reads it. -/
structure Snap where
  cycle  : Nat
  /-- what the flop keys come from, for messages -/
  src    : String
  /-- every flop key (`<inst>.<name>`) with its value -/
  regs   : Array (String × Nat)
  /-- each flop key's width -/
  bits   : Array (String × Nat)
  /-- the instances the checkpoint holds -/
  insts  : List String
  /-- a memory's nonzero words (address, value) and its word width; `none` when there is no
  memory with that key -/
  memWords : String → Option (Except String (Array (Nat × Nat) × Nat))

/-- `w` bits of `b` from bit `off`, low bits first (little-endian words). -/
def bitsAt (b : ByteArray) (off w : Nat) : Nat := Id.run do
  if w == 0 then return 0
  let lo := off / 8
  let hi := (off + w + 7) / 8
  let mut v := 0
  for i in [lo:hi] do
    v := v + (b.get! i).toNat <<< (8 * (i - lo))
  return (v >>> (off % 8)) % 2 ^ w

/-- The `lhd sim` state layout this reader knows: `layout_version` 1, LiveHD's
`native_layout_version` for `Native_array_layout` (core/sim_native_abi.hpp). Where a memory's
entries lie is read from the `.dut.json` (`stride_bits`), never computed here; the version says
that the file's keys mean what this reader takes them to mean. -/
def knownLayout : Nat := 1

/-- A JSON file, parsed. -/
def readJson (path : System.FilePath) : IO (Except String Lean.Json) := do
  unless ← path.pathExists do return .error s!"{path}: no such file"
  return (Lean.Json.parse (← IO.FS.readFile path)).mapError fun e => s!"{path}: {e}"

/-- One field of a `.dut.json`. -/
structure DutField where
  name    : String
  kind    : Nat
  bits    : Nat
  word    : Nat
  entries : Nat
  /-- a memory's: the bits from one entry to the next (`stride_bits`); 0 for any other field -/
  stride  : Nat := 0

/-- `lhd sim`'s checkpoint: `state.bin` and `meta.json`, laid out by the `sim` folder's
`drv.tb.json` and `<stem>.dut.json` files (module header). -/
def readSnapState (dir : System.FilePath) (simDir : Option String) : IO (Except String Snap) := do
  let fail (m : String) : IO (Except String Snap) := pure (.error m)
  let metaJ ← match ← readJson (dir / "meta.json") with
    | .ok j => pure j
    | .error e => return .error e
  let some cycle := (metaJ.getObjValAs? Nat "cycle").toOption
    | fail s!"{dir}/meta.json: no cycle"
  -- a key of the layout that is missing means a layout this reader does not know, never a
  -- default (lhd sim's own reader requires every one of them)
  let unknown (file key : String) : String := s!"{file}: no `{key}`: not a layout import-lhd knows"
  -- the layout's version, in meta.json and in each .dut.json: one this reader knows, or refused
  let layoutOf (file : String) (j : Lean.Json) : Option String :=
    match (j.getObjValAs? Nat "layout_version").toOption with
    | none => some (unknown file "layout_version")
    | some v => if v == knownLayout then none else
      some s!"{file}: `layout_version` {v}: not a layout import-lhd knows (it reads {knownLayout})"
  let some words := (metaJ.getObjValAs? Nat "words").toOption
    | fail (unknown s!"{dir}/meta.json" "words")
  if let some e := layoutOf s!"{dir}/meta.json" metaJ then return .error e
  -- `<simroot>/ckpt/<test>/c<N>`: the test's folder and the simulation root
  let some testDir := dir.parent | fail s!"{dir}: not inside a test's checkpoint folder"
  let some testName := testDir.fileName | fail s!"{dir}: not inside a test's checkpoint folder"
  let sim : System.FilePath := match simDir with
    | some d => d
    | none => ((testDir.parent.bind (·.parent)).getD ".") / "sim"
  let man ← match ← readJson (sim / "drv.tb.json") with
    | .ok j => pure j
    | .error e => return .error s!"{e} (sim:<dir> names the lhd sim folder)"
  -- the test whose folder this is: its name with every character but letters and digits as `_`
  let safe (n : String) : String := String.map (fun c => if c.isAlphanum then c else '_') n
  let tests := ((man.getObjValAs? (Array Lean.Json) "tests").toOption).getD #[]
  let some t := tests.find? (fun t => ((t.getObjValAs? String "name").toOption.map safe) == some testName)
    | fail s!"{sim}/drv.tb.json: no test whose checkpoint folder is `{testName}`"
  let insts := ((t.getObjValAs? (Array Lean.Json) "instances").toOption).getD #[]
  let st ← IO.FS.readBinFile (dir / "state.bin")
  if words * 8 != st.size then
    return .error s!"{dir}/state.bin: {st.size} bytes, meta.json says {words} words"
  -- each instance's fields, and every flop's value
  let mut regs : Array (String × Nat) := #[]
  let mut bits : Array (String × Nat) := #[]
  let mut vars : List String := []
  let mut mems : Array (String × DutField × Nat) := #[]
  for i in insts do
    let some var := (i.getObjValAs? String "var").toOption | return .error s!"{sim}/drv.tb.json: an instance without `var`"
    let some stem := (i.getObjValAs? String "stem").toOption | return .error s!"{sim}/drv.tb.json: an instance without `stem`"
    let some base := (i.getObjValAs? Nat "base").toOption | return .error s!"{sim}/drv.tb.json: an instance without `base`"
    vars := vars ++ [var]
    let dut ← match ← readJson (sim / s!"{stem}.dut.json") with
      | .ok j => pure j
      | .error e => return .error e
    let dutFile := s!"{sim}/{stem}.dut.json"
    if let some e := layoutOf dutFile dut then return .error e
    let some fields := (dut.getObjValAs? (Array Lean.Json) "fields").toOption
      | return .error (unknown dutFile "fields")
    for f in fields do
      let some name := (f.getObjValAs? String "name").toOption
        | return .error (unknown s!"{dutFile}: a field" "name")
      let mut vals : Array Nat := #[]
      for k in ["kind", "bits", "word", "entries"] do
        match (f.getObjValAs? Nat k).toOption with
        | some v => vals := vals.push v
        | none => return .error (unknown s!"{dutFile}: field `{name}`" k)
      let fd : DutField := { name, kind := vals[0]!, bits := vals[1]!, word := vals[2]!, entries := vals[3]! }
      let key := s!"{var}.{fd.name}"
      if fd.kind == 2 && fd.bits > 0 then
        let off := (base + fd.word) * 64
        if off + fd.bits > st.size * 8 then
          return .error s!"{dir}/state.bin: {key} lies past the end of the file"
        regs := regs.push (key, bitsAt st off fd.bits)
        bits := bits.push (key, fd.bits)
      else if fd.kind == 3 && fd.bits > 0 then
        -- where entry `e` lies is the descriptor's, not re-derived here
        let some stride := (f.getObjValAs? Nat "stride_bits").toOption
          | return .error (unknown s!"{dutFile}: memory `{name}`" "stride_bits")
        if stride < fd.bits then
          return .error s!"{dutFile}: memory `{name}`: `stride_bits` {stride} is less than its `bits` {fd.bits}"
        mems := mems.push (key, { fd with stride := stride }, base)
  return .ok {
    cycle, src := "state.bin", regs, bits, insts := vars
    memWords := fun key => (mems.find? (·.1 == key)).map fun (_, fd, base) => Id.run do
      let stride := fd.stride
      let start := (base + fd.word) * 64
      if start + fd.entries * stride > st.size * 8 then
        return .error s!"{dir}/state.bin: memory {key} lies past the end of the file"
      let mut ws : Array (Nat × Nat) := #[]
      for e in [0:fd.entries] do
        let v := bitsAt st (start + e * stride) fd.bits
        if v != 0 then ws := ws.push (e, v)
      return .ok (ws, fd.bits) }

/-- The sidecar's identities (`_io.json` schema 2): each flop's and each memory's `sim`, lhd sim's
name for it, by ordinal; `none` for a `null` one. A sidecar without `schema_version` 2, or an entry
without `sim`, is an error that names what is missing. -/
def readSimNames (p : System.FilePath) :
    IO (Except String (Array (Nat × Option String) × Array (Nat × Option String))) := do
  let j ← match ← readJson p with
    | .ok j => pure j
    | .error e => return .error e
  match (j.getObjValAs? Nat "schema_version").toOption with
  | some 2 => pure ()
  | some v => return .error (s!"{p}: `schema_version` {v} has no `sim` (lhd sim's name of each flop and " ++
      "memory, schema 2): export the certificate again with an lhd that writes it")
  | none => return .error s!"{p}: no `schema_version`: not a sidecar import-lhd knows (it reads 2)"
  let table (key : String) : Except String (Array (Nat × Option String)) := do
    let some arr := (j.getObjValAs? (Array Lean.Json) key).toOption
      | throw s!"{p}: no `{key}`"
    arr.mapM fun e => do
      let some k := (e.getObjValAs? Nat "ordinal").toOption
        | throw s!"{p}: an entry of `{key}` without `ordinal`"
      match e.getObjVal? "sim" with
      | .ok .null => pure (k, none)
      | .ok (.str s) => pure (k, some s)
      | _ => throw s!"{p}: `{key}` {k}: no `sim` (lhd sim's name, or null)"
  match table "flops", table "memories" with
  | .ok f, .ok m => return .ok (f, m)
  | .error e, _ => return .error e
  | _, .error e => return .error e

def importLhd (cert dir out : String) (opts : List String) : IO UInt32 := do
  let D ← loadCert cert
  let io ← HDLProof.Run.IoMeta.load cert
  let d := System.FilePath.mk dir
  let simDir := opts.findSome? fun o => if o.startsWith "sim:" then some (o.drop 4).toString else none
  -- lhd sim's checkpoint folder has state.bin; the earlier layout (regs.json) is no longer read
  unless ← (d / "state.bin").pathExists do
    let current := "the current one, `<workdir>/ckpt/<test>/c<N>/` with state.bin, frame.bin and meta.json"
    if ← (d / "regs.json").pathExists then
      IO.eprintln (s!"import-lhd: {d} is the earlier lhd sim layout (`ckp<N>/` with regs.json), which " ++
        s!"lhd sim has not written since 2026-11-21 and import-lhd no longer reads; it reads {current}")
    else IO.eprintln s!"import-lhd: {d} has no state.bin; import-lhd reads lhd sim's checkpoint folder, {current}"
    return 2
  let S ← match ← readSnapState d simDir with
    | .ok s => pure s
    | .error e => do IO.eprintln s!"import-lhd: {e}"; return 2
  -- each flop's and memory's identity, lhd sim's name for it
  let sims ← match ← readSimNames (HDLProof.Run.ioPath cert) with
    | .ok t => pure t
    | .error e => do IO.eprintln s!"import-lhd: {e}"; return 2
  let flopSim : Array (Nat × Option String) := sims.1
  let memSim : Array (Nat × Option String) := sims.2
  let cycle := S.cycle
  let regs := S.regs
  let fill := opts.contains "fill"
  let emitMap := opts.contains "emit-map"
  -- the instance prefix
  let given := opts.findSome? fun o => if o.startsWith "inst:" then some (o.drop 5).toString else none
  let inst ← match given with
    | some i => pure i
    | none =>
      match S.insts with
      | [p] => pure p
      | [] => do IO.eprintln s!"import-lhd: {S.src}'s test has no instance; give inst:<prefix>"; return 2
      | ps => do IO.eprintln s!"import-lhd: several instances ({ps}); give inst:<prefix>"; return 2
  -- name overrides
  let mut flopKey : Array (Nat × String) := #[]
  let mut memKeys : Array (Nat × String) := #[]
  if let some mp := opts.findSome? (fun o => if o.startsWith "map:" then some (o.drop 4).toString else none) then
    for l in (← IO.FS.readFile mp).splitOn "\n" do
      match (l.splitOn " ").filter (· ≠ "") with
      | ["flop", k, key] => if let some k := k.toNat? then flopKey := flopKey.push (k, key)
      | ["mem", k, f] => if let some k := k.toNat? then memKeys := memKeys.push (k, f)
      | [] => pure ()
      | _ => if !l.startsWith "#" then IO.eprintln s!"{mp}: ignored `{l}`"
  if io.flops.size != D.flops.size then
    IO.eprintln s!"import-lhd: the sidecar names {io.flops.size} flops, the certificate has {D.flops.size}"
    return 3
  -- flops
  let mut flops : Array (Nat × Nat) := #[]
  let mut used : Array String := #[]
  let mut notes : Array String := #[]
  let mut mapOut : Array String := #[]
  for k in [0:D.flops.size] do
    let f := D.flops[k]!
    let nm := (io.flops.find? (·.ordinal == k)).map (·.name) |>.getD s!"flop_{k}"
    -- a map: line, else the field lhd sim names `sim`
    let key? : Option String := match flopKey.find? (·.1 == k) with
      | some (_, key) => some key
      | none => ((flopSim.find? (·.1 == k)).bind (·.2)).map (s!"{inst}.{·}")
    let some key := key?
      | if fill then
          flops := flops.push (f.width, (f.resetValue % (2 ^ f.width : Int)).toNat)
          notes := notes.push s!"flop {k} ({nm}): the sidecar gives no lhd sim name, took its power-on value"
          continue
        else
          IO.eprintln (s!"REFUSED: flop {k} ({nm}): the sidecar gives no lhd sim name (`sim` is null) " ++
            "(map:<file> names it; fill takes the power-on value)")
          return 1
    mapOut := mapOut.push s!"flop {k} {key}"
    match regs.find? (·.1 == key) with
    | some (_, v) =>
      if let some (_, b) := S.bits.find? (·.1 == key) then
        if b != f.width then
          IO.eprintln s!"REFUSED: flop {k} ({nm}): `{key}` has {b} bits in {S.src}, the certificate's flop {f.width}"
          return 1
      flops := flops.push (f.width, v % 2 ^ f.width); used := used.push key
    | none =>
      if fill then
        flops := flops.push (f.width, (f.resetValue % (2 ^ f.width : Int)).toNat)
        notes := notes.push s!"flop {k} ({nm}): no key `{key}`, took its power-on value"
      else
        IO.eprintln s!"REFUSED: flop {k} ({nm}): {S.src} has no key `{key}` (map:<file> names it; fill takes the power-on value)"
        return 1
  -- keys no flop claims
  let extra := regs.filter fun (k, _) => !used.contains k
  -- memories
  let mut mems : Array Ckpt.MemCk := #[]
  for k in [0:D.memories.size] do
    let md := D.memories[k]!
    let mp := io.memories.find? (·.ordinal == k)
    let nm := (mp.map (·.name)).getD s!"mem_{k}"
    -- a map: line, else the field lhd sim names `sim` (the sidecar's `name` is a wire's)
    let key? : Option String := match memKeys.find? (·.1 == k) with
      | some (_, f) => some f
      | none => ((memSim.find? (·.1 == k)).bind (·.2)).map (s!"{inst}.{·}")
    let some key := key?
      | if fill then
          mems := mems.push (Ckpt.saveMem md md.powerOnImg)
          notes := notes.push s!"memory {k} ({nm}): the sidecar gives no lhd sim name, took its power-on image"
          continue
        else
          IO.eprintln (s!"REFUSED: memory {k} ({nm}): the sidecar gives no lhd sim name (`sim` is null) " ++
            "(map:<file> names it; fill takes the power-on image)")
          return 1
    mapOut := mapOut.push s!"mem {k} {key}"
    match S.memWords key with
    | some (.error e) => IO.eprintln s!"import-lhd: {e}"; return 3
    | some (.ok (ws, b)) =>
      if b != md.dw then
        IO.eprintln s!"REFUSED: memory {k} ({nm}): `{key}` has {b}-bit words in {S.src}, the certificate's memory {md.dw}"
        return 1
      let mut words : Array (Nat × Nat) := #[]
      for (a, v) in ws do
        let v := v % 2 ^ md.dw
        if a ≥ md.depth then
          if v != 0 then
            IO.eprintln s!"REFUSED: memory {k} ({nm}): {key} has a nonzero word at {a}, past the depth {md.depth}"
            return 1
        else words := words.push (a, v)
      mems := mems.push (Ckpt.normalizeMem { aw := md.aw, dw := md.dw, depth := md.depth, dflt := 0, words })
    | none =>
      if fill then
        mems := mems.push (Ckpt.saveMem md md.powerOnImg)
        notes := notes.push s!"memory {k} ({nm}): no memory `{key}`, took its power-on image"
      else
        IO.eprintln s!"REFUSED: memory {k} ({nm}): no memory `{key}` in {dir} (map:<file> names it; fill takes the power-on image)"
        return 1
  let c : Ckpt := { design := designHash D, cycle, flops, mems }
  if let some e := validate D (designHash D) c then
    IO.eprintln s!"REFUSED: the imported state does not fit the certificate: {e}"
    return 1
  IO.FS.writeBinFile out (render c)
  if emitMap then for l in mapOut do IO.println l
  for n in notes do IO.println s!"note: {n}"
  unless extra.isEmpty do
    IO.println s!"note: {extra.size} {S.src} keys no flop claims: {", ".intercalate (extra.toList.take 8 |>.map (·.1))}"
  IO.println s!"OK: imported cycle {cycle}: {flops.size} flops, {mems.size} memories (instance `{inst}`)"
  return 0

def main (args : List String) : IO UInt32 := do
  try
    match args with
    | ["check", cert, ck] =>
      let D ← loadCert cert
      match ← readCkpt ck with
      | .error e => IO.eprintln e; return 3
      | .ok c =>
        match validate D (designHash D) c with
        | some e => IO.println s!"REFUSED: {e}"; return 1
        | none =>
          IO.println (s!"OK: cycle {c.cycle}, {c.flops.size} flops, {c.mems.size} memories, " ++
                      s!"{c.exts.size} ext sections")
          return 0
    | ["diff", a, b] =>
      let ra ← readCkpt a
      let rb ← readCkpt b
      match ra, rb with
      | .error e, _ => IO.eprintln e; return 3
      | _, .error e => IO.eprintln e; return 3
      | .ok ca, .ok cb =>
        match Ckpt.diff ca cb with
        | none   => IO.println "SAME"; return 0
        | some d => IO.println s!"DIFFER: {d}"; return 1
    | ["seal", i, o] =>
      match ← readCkpt i (checkDigest := false) with
      | .error e => IO.eprintln e; return 3
      | .ok c => IO.FS.writeBinFile o (render c); return 0
    | ["normalize", i, o] =>
      match ← readCkpt i (checkDigest := false) with
      | .error e => IO.eprintln e; return 3
      | .ok c => IO.FS.writeBinFile o (render (normalize c)); return 0
    | "init" :: cert :: o :: rest =>
      let D ← loadCert cert
      let s ← match rest with
        | [] | ["reset"] => pure (Direct.resetState D)
        | ["zero"]       => pure (Direct.zeroState D)
        | _ => throw (IO.userError usage)
      IO.FS.writeBinFile o (render (save D (designHash D) 0 #[] s))
      return 0
    | "import-lhd" :: cert :: dir :: o :: rest => importLhd cert dir o rest
    | ["to-state", cert, ck, o] =>
      let D ← loadCert cert
      match ← readCkpt ck with
      | .error e => IO.eprintln e; return 3
      | .ok c =>
        match validate D (designHash D) c with
        | some e => IO.println s!"REFUSED: {e}"; return 1
        | none => IO.FS.writeFile o (toStateText c); return 0
    | _ => IO.eprintln usage; return 2
  catch e =>
    IO.eprintln s!"lhd_ckpt: {e}"
    return 2
