/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# LIFT route 1, `Fast_Engine`: checkpoints (`lift-ckpt v1`, milestone M6)

A checkpoint is `Fast_Engine`'s state `M` as bytes, so a run can stop, be saved to a file, and go on
later, on any engine whose state is `M` (the six knob engines: `fast`, `generated` and their cache and
block dispatches; their caches live inside one `run`, so they are not part of the state).

The format (`pass/ISA/formats/isa_engine.md` §6), every number unsigned and little-endian:

| field | bytes |
|---|---|
| the line `lift-ckpt v1` and a newline | 13 |
| `pc` | 4 |
| the number of register entries `n` (33), then each entry (x0..x31, then `RV32_Arch_Model`'s stored `x 0`) | 4, then 4 each |
| `minstret`, `mcycle`, `mtime` | 8 each |
| `mip` | 4 |
| `minc`, `cnt` | 1 each (0 or 1) |
| `mstatus` | 8 |
| `misa`, `mie`, `mtvec`, `mscratch`, `mepc`, `mcause`, `mtval`, `mcountinhibit` | 4 each |
| `mtimecmp` | 8 |
| `tselect` | 4 |
| the privilege | 1 (0 User, 1 Supervisor, 3 Machine) |
| HTIF's `tohost` address: 0 (none), or 1 and the address | 1, then 8 |
| HTIF's `tohost`, `done`, `exit_code`, `cmd_write`, `payload_writes` | 8, 1, 8, 1, 1 |
| the number of pages written `p`, then each: its index (address / 4096) and its 4096 bytes | 4, then 4 + 4096 each |
| the line `end` and a newline | 4 |

- The bounds of the HTIF window (`K.hlo`, `K.hhi`) are not stored: `restore` computes them from the
  `tohost` address (`hBounds`), as `ofArch` does.
- A page never written (empty, reads as zeros) is not stored. The pages are listed by increasing index.
- `restore` refuses a file that is not `lift-ckpt v1`, a truncated or overlong one, a register count
  other than 33, an `x0` entry that is not 0, a privilege, flag or boolean byte out of range, and a page
  index at or past 2^20. It makes no other check: there is no digest.

`save` and `restore` work on a `List UInt8` (the proofs' form); the file is its `ByteArray`. The proof
that `restore (save m) = .ok m` for every state with `Fast_Engine`'s invariant: `Fast_Arch_Proof/Ckpt.lean`.
-/
import LIFTRV32Sail.Fast_Engine.State

namespace LIFTRV32Sail.Fast_Engine.Ckpt

open LIFTRV LIFTRV32Sail.Fast_Engine

/-! ## Numbers as bytes -/

/-- The low `n` bytes of `v`, the lowest first. -/
def encN : Nat → Nat → List UInt8
  | 0, _ => []
  | n + 1, v => UInt8.ofNat v :: encN n (v / 256)

/-- An `n`-byte number, the lowest byte first, and the bytes after it; `none` when fewer than `n`
bytes are left. -/
def decN : Nat → List UInt8 → Option (Nat × List UInt8)
  | 0, l => some (0, l)
  | _ + 1, [] => none
  | n + 1, b :: l => (decN n l).map fun (v, r) => (b.toNat + 256 * v, r)

/-- `n` bytes as they are, and the bytes after them; `none` when fewer than `n` bytes are left. -/
def takeN : Nat → List UInt8 → Option (List UInt8 × List UInt8)
  | 0, l => some ([], l)
  | _ + 1, [] => none
  | n + 1, b :: l => (takeN n l).map fun (bs, r) => (b :: bs, r)

def enc8 (v : UInt8) : List UInt8 := encN 1 v.toNat
def enc32 (v : UInt32) : List UInt8 := encN 4 v.toNat
def enc64 (v : UInt64) : List UInt8 := encN 8 v.toNat
def encB (b : Bool) : List UInt8 := encN 1 (if b then 1 else 0)
def encBV {w : Nat} (n : Nat) (v : BitVec w) : List UInt8 := encN n v.toNat

def dec32 (l : List UInt8) : Option (UInt32 × List UInt8) := (decN 4 l).map fun (v, r) => (v.toUInt32, r)
def dec64 (l : List UInt8) : Option (UInt64 × List UInt8) := (decN 8 l).map fun (v, r) => (v.toUInt64, r)
def decB (l : List UInt8) : Option (Bool × List UInt8) :=
  match decN 1 l with
  | some (0, r) => some (false, r)
  | some (1, r) => some (true, r)
  | _ => none
def decBV (w n : Nat) (l : List UInt8) : Option (BitVec w × List UInt8) :=
  (decN n l).map fun (v, r) => (BitVec.ofNat w v, r)

/-! ## The fields -/

/-- The first line. -/
def magic : List UInt8 := "lift-ckpt v1\n".toUTF8.data.toList

/-- The last line. -/
def trailer : List UInt8 := "end\n".toUTF8.data.toList

def privByte : Priv → Nat
  | .user => 0
  | .supervisor => 1
  | .machine => 3

def decPriv (l : List UInt8) : Option (Priv × List UInt8) :=
  match decN 1 l with
  | some (0, r) => some (.user, r)
  | some (1, r) => some (.supervisor, r)
  | some (3, r) => some (.machine, r)
  | _ => none

/-- `n` values, each read by `p`. -/
def decList {α : Type} (p : List UInt8 → Option (α × List UInt8)) : Nat → List UInt8 → Option (List α × List UInt8)
  | 0, l => some ([], l)
  | n + 1, l => match p l with
    | none => none
    | some (a, l) => (decList p n l).map fun (as, r) => (a :: as, r)

def encHtif (h : RV32_Arch_Model.Htif) : List UInt8 :=
  (match h.tohost_base with
   | none => encN 1 0
   | some b => encN 1 1 ++ encBV 8 b) ++
  encBV 8 h.tohost ++ encB h.done ++ encBV 8 h.exit_code ++ encBV 1 h.cmd_write ++ encBV 1 h.payload_writes

def decHtif (l : List UInt8) : Option (RV32_Arch_Model.Htif × List UInt8) := do
  let (tb, l) ← match decN 1 l with
    | some (0, r) => some (none, r)
    | some (1, r) => (decBV 34 8 r).map fun (b, r) => (some b, r)
    | _ => none
  let (tohost, l) ← decBV 64 8 l
  let (done, l) ← decB l
  let (exit_code, l) ← decBV 64 8 l
  let (cmd_write, l) ← decBV 1 1 l
  let (payload_writes, l) ← decBV 4 1 l
  some ({ tohost_base := tb, tohost, done, exit_code, cmd_write, payload_writes }, l)

def encK (k : K) : List UInt8 :=
  enc64 k.mstatus ++ enc32 k.misa ++ enc32 k.mie ++ enc32 k.mtvec ++ enc32 k.mscratch ++ enc32 k.mepc ++
  enc32 k.mcause ++ enc32 k.mtval ++ enc32 k.mcountinhibit ++ enc64 k.mtimecmp ++ enc32 k.tselect ++
  encN 1 (privByte k.priv) ++ encHtif k.htif

def decK (l : List UInt8) : Option (K × List UInt8) := do
  let (mstatus, l) ← dec64 l
  let (misa, l) ← dec32 l
  let (mie, l) ← dec32 l
  let (mtvec, l) ← dec32 l
  let (mscratch, l) ← dec32 l
  let (mepc, l) ← dec32 l
  let (mcause, l) ← dec32 l
  let (mtval, l) ← dec32 l
  let (mcountinhibit, l) ← dec32 l
  let (mtimecmp, l) ← dec64 l
  let (tselect, l) ← dec32 l
  let (priv, l) ← decPriv l
  let (htif, l) ← decHtif l
  some ({ mstatus, misa, mie, mtvec, mscratch, mepc, mcause, mtval, mcountinhibit, mtimecmp, tselect, priv,
          htif, hlo := (hBounds htif.tohost_base).1, hhi := (hBounds htif.tohost_base).2 }, l)

/-! ## The pages -/

/-- The indices of the pages written (4096 bytes long), increasing. -/
def written (pages : Pages) : List Nat :=
  (List.range pages.size).filter fun i => pages[i]!.size == 4096

/-- A page as stored: its index and its bytes. -/
def encPage (pages : Pages) (i : Nat) : List UInt8 := encN 4 i ++ pages[i]!.data.toList

def encPages (pages : Pages) : List UInt8 :=
  encN 4 (written pages).length ++ (written pages).flatMap (encPage pages)

/-- `n` pages, each set into `acc` at its index (refused at or past the end of `acc`). -/
def decPagesAux : Nat → Pages → List UInt8 → Option (Pages × List UInt8)
  | 0, acc, l => some (acc, l)
  | n + 1, acc, l =>
    match decN 4 l with
    | none => none
    | some (i, l) =>
      match takeN 4096 l with
      | none => none
      | some (bs, l) => if i < acc.size then decPagesAux n (acc.setIfInBounds i ⟨bs.toArray⟩) l else none

def decPages (l : List UInt8) : Option (Pages × List UInt8) :=
  match decN 4 l with
  | none => none
  | some (n, l) => decPagesAux n emptyPages l

/-! ## A state -/

/-- **The checkpoint of `m`**, as a list of bytes. -/
def encode (m : M) : List UInt8 :=
  magic ++ enc32 m.pc ++ encN 4 m.x.size ++ m.x.toList.flatMap enc32 ++ enc64 m.minstret ++ enc64 m.mcycle ++
  enc64 m.mtime ++ enc32 m.mip ++ encB m.minc ++ encB m.cnt ++ encK m.k ++ encPages m.pages ++ trailer

/-- The state a checkpoint holds; `none` when the bytes are not one (see the module's header). -/
def decode (l : List UInt8) : Option M := do
  let (hd, l) ← takeN magic.length l
  if hd != magic then none
  let (pc, l) ← dec32 l
  let (n, l) ← decN 4 l
  if n != 33 then none
  let (xs, l) ← decList dec32 n l
  if xs.head? != some 0 then none
  let x ← if hx : xs.length = 33 then some (⟨xs.toArray, by simp [hx]⟩ : Regs) else none
  let (minstret, l) ← dec64 l
  let (mcycle, l) ← dec64 l
  let (mtime, l) ← dec64 l
  let (mip, l) ← dec32 l
  let (minc, l) ← decB l
  let (cnt, l) ← decB l
  let (k, l) ← decK l
  let (pages, l) ← decPages l
  if l != trailer then none
  some { pc, x, pages, minstret, mcycle, mtime, mip, minc, cnt, k }

/-- **`save`**: the checkpoint of `m`, as the bytes of a file. -/
def save (m : M) : ByteArray := ⟨(encode m).toArray⟩

/-- **`restore`**: the state of a checkpoint file, or why it is not one. -/
def restore (b : ByteArray) : Except String M :=
  if (b.data.toList.take magic.length) != magic then .error "lift-ckpt: not a lift-ckpt v1 file"
  else match decode b.data.toList with
    | some m => .ok m
    | none => .error "lift-ckpt: a lift-ckpt v1 file that is truncated, too long or has a value out of range"

end LIFTRV32Sail.Fast_Engine.Ckpt
