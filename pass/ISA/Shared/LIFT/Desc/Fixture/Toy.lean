/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# A fixture: the toy ISA, a toy extension module and a clashing module

A small ISA written for the description format's self-test (`pass/ISA/Shared/tests/isa_desc_selftest.sh`),
in Lean notation. It is a fixture, not an ISA anyone runs.

**The toy ISA** (`toy`): 16-bit registers and addresses; a register file `r` of 8 registers whose
`r0` is hard-wired to zero (7 slots); a flags element `f` (bit 0 zero, bit 1 negative, bit 2 carry);
the trap state `epc`, `cause`, `tval`; an interrupt line `irq`. One trap cause, `exc`.

Instructions are one or two 16-bit parcels: a first parcel whose top nibble is `F` starts a 32-bit
instruction (its second parcel an immediate). Formats: `[15:12]` opcode, `[11:9]` rd, `[8:6]` rs1,
`[5:3]` rs2, `[2:0]` a sub-opcode (32-bit).

| opcode | kind | what |
|---|---|---|
| `0` | (illegal encoding) | every word |
| `1` | `ADD rd, rs1, rs2` | rd := rs1 + rs2; flags (helper `flags`) |
| `1` | `NOP` | the word `0x1000` (ADD r0, r0, r0), at a higher priority than ADD |
| `2` | `SUB rd, rs1, rs2` | rd := rs1 - rs2; carry is the borrow |
| `3` | `AND rd, rs1, rs2` | rd := rs1 & rs2 |
| `4` | `LI rd, imm8` | rd := sign-extended imm8 (bit 8 zero) |
| `5` | `LD rd, [rs1]` | rd := 16-bit load |
| `6` | `ST rs2, [rs1]` | 16-bit store |
| `7`, `8` | `BZ off9`, `BNZ off9` | if the zero flag is (not) set, pc := pc + 2 * off9 |
| `9` | `SYS imm8` | a trap with cause `exc` taken at the next instruction |
| `A` | `RETI` | pc := epc (the trap-return effect `reti`) |
| `B` | `JR rs1` | pc := rs1 |
| `C` | `WAIT` | wait for an interrupt (it retires) |
| `D`, `E` | (free) | for extensions |
| `F`, sub 0 | `LIW rd, imm16` | rd := imm16 |
| `F`, sub 1 | `JAL rd, imm16` | rd := next pc; pc := imm16 |
| `F`, sub 2 | `BEQ rs1, rs2, imm16` | if rs1 = rs2, pc := imm16 |

Trap entry: epc := the pc, cause := the cause's code, tval := the value; pc := the configuration
entry `VECTOR` (0x0100). The interrupt hook `irq`: when `irq` is 1, it clears it and takes `exc`.
Memory: RAM at 0x0000-0x7FFF, the exit device at 0xFF00, a counter at 0xFF10. Every failed access
traps with `exc` and the address.

**The extension** (`toyMac`): `MAC rd, rs1, rs2` (opcode `D`) adds `(rs1 * rs2) >> MAC_SHIFT` to its
own accumulator `acc` and writes the sum to rd. **The clashing module** (`toyClash`): `DBL` in
opcode `1` at ADD's priority, refused as `clashEncoding`.
-/
import LIFT.Desc.WF
import LIFT.Desc.Meaning
import LIFT.Desc.Text

namespace LIFT.Desc.Fixture

open LIFT.Desc
open LIFT.ISem (Ty)

/- Every entry of a literal list here has its type written (`(… : Kind)`), and the heartbeat limit
is set explicitly: elaborating a literal list whose entries carry no type grows fast with its length,
so a description's lists, hand-written or generated, type each entry. Instruction kinds, patterns
and the other declarations are lists of records, never one Lean constructor each, so the runtime's
limit on an inductive type's data constructors (244) never bounds a description. -/
set_option maxHeartbeats 400000

/-! ## Notation for the bodies -/

private def R (e : PExpr) : PExpr := .reg "r" e
private def fl (n : String) : PExpr := .fld n
private def rs1 : PExpr := R (fl "rs1")
private def rs2 : PExpr := R (fl "rs2")
private def setFlags (res carry : PExpr) (k : PStmt String) : PStmt String :=
  .wsreg "f" (.call "flags" (.cons res (.cons carry .nil))) k
private def fld (n : String) (hi lo : Nat) : Field := { name := n, slices := [((hi, lo) : Nat × Nat)] }
private def f3 (rd rs1 rs2 : Nat) : List Field :=
  [(fld "rd" 11 9 : Field), (fld "rs1" 8 6 : Field), (fld "rs2" 5 3 : Field)] |>.filter fun f =>
    (f.name == "rd" && rd == 1) || (f.name == "rs1" && rs1 == 1) || (f.name == "rs2" && rs2 == 1)
private def pat (k : String) (n mask bits : Nat) (fields : List Field) (prio : Nat := 0) : Pattern :=
  { kind := k, parcels := n, mask, bits, fields, prio, asm := none }
private def kind (n : String) (fields : List (String × Nat)) (body : PStmt String) : Kind :=
  { name := n, fields, body }

/-! ## The toy ISA -/

def toyFlags : Fn :=
  { name := "flags", args := [(.bv 16 : Ty), (.bool : Ty)], res := .bv 3
    body := .concat (.ofBool (.var 1)) (.concat (.ofBool (.bit 15 (.var 0)))
      (.ofBool (.cmp .eq (.var 0) (.lit 16 0)))) }

def toyKinds : List Kind :=
  let r3 : List (String × Nat) := [(("rd", 3) : String × Nat), (("rs1", 3) : String × Nat), (("rs2", 3) : String × Nat)]
  let f1 (n : String) (w : Nat) : List (String × Nat) := [((n, w) : String × Nat)]
  let f2 (n : String) (w : Nat) (m : String) (v : Nat) : List (String × Nat) :=
    [((n, w) : String × Nat), ((m, v) : String × Nat)]
  let sum := PExpr.bin .add (.zext 17 rs1) (.zext 17 rs2)
  let zero := PExpr.cmp .eq (.extract 0 1 (.sreg "f")) (.lit 1 1)
  let target := PExpr.bin .add .pc (.sext 16 (.concat (fl "off") (.lit 1 0)))
  [ (kind "ADD" r3 (.wreg "r" (fl "rd") (.extract 0 16 sum) (setFlags (.extract 0 16 sum) (.bit 16 sum) .ret)) : Kind),
    (kind "NOP" [] .ret : Kind),
    (kind "SUB" r3
      (.wreg "r" (fl "rd") (.bin .sub rs1 rs2) (setFlags (.bin .sub rs1 rs2) (.cmp .ult rs1 rs2) .ret)) : Kind),
    (kind "AND" r3 (.wreg "r" (fl "rd") (.bin .and rs1 rs2) (setFlags (.bin .and rs1 rs2) (.blit false) .ret)) : Kind),
    (kind "LI" (f2 "rd" 3 "imm" 8) (.wreg "r" (fl "rd") (.sext 16 (fl "imm")) .ret) : Kind),
    (kind "LD" (f2 "rd" 3 "rs1" 3) (.load "mem" .read 2 rs1 (.wreg "r" (fl "rd") (.var 0) .ret)) : Kind),
    (kind "ST" (f2 "rs1" 3 "rs2" 3) (.store "mem" .write 2 rs1 rs2 .ret) : Kind),
    (kind "BZ" (f1 "off" 9) (.ite zero (.setpc target .ret) .ret) : Kind),
    (kind "BNZ" (f1 "off" 9) (.ite zero .ret (.setpc target .ret)) : Kind),
    (kind "SYS" (f1 "imm" 8) (.trapAt "exc" .npc) : Kind),
    (kind "RETI" [] (.eff "reti" .nil (.setpc (.var 0) .ret)) : Kind),
    (kind "JR" (f1 "rs1" 3) (.setpc rs1 .ret) : Kind),
    (kind "WAIT" [] .wait : Kind),
    (kind "LIW" (f2 "rd" 3 "imm" 16) (.wreg "r" (fl "rd") (fl "imm") .ret) : Kind),
    (kind "JAL" (f2 "rd" 3 "imm" 16) (.wreg "r" (fl "rd") .npc (.setpc (fl "imm") .ret)) : Kind),
    (kind "BEQ" ((("rs1", 3) : String × Nat) :: f2 "rs2" 3 "imm" 16)
      (.ite (.cmp .eq rs1 rs2) (.setpc (fl "imm") .ret) .ret) : Kind) ]

def toyPatterns : List Pattern :=
  let imm16 : Field := fld "imm" 31 16
  [ (pat "ADD" 1 0xF007 0x1000 (f3 1 1 1) : Pattern),
    (pat "NOP" 1 0xFFFF 0x1000 [] (prio := 1) : Pattern),
    (pat "SUB" 1 0xF007 0x2000 (f3 1 1 1) : Pattern),
    (pat "AND" 1 0xF007 0x3000 (f3 1 1 1) : Pattern),
    (pat "LI" 1 0xF100 0x4000 [(fld "rd" 11 9 : Field), (fld "imm" 7 0 : Field)] : Pattern),
    (pat "LD" 1 0xF03F 0x5000 (f3 1 1 0) : Pattern),
    (pat "ST" 1 0xFE07 0x6000 (f3 0 1 1) : Pattern),
    (pat "BZ" 1 0xFE00 0x7000 [(fld "off" 8 0 : Field)] : Pattern),
    (pat "BNZ" 1 0xFE00 0x8000 [(fld "off" 8 0 : Field)] : Pattern),
    (pat "SYS" 1 0xFF00 0x9000 [(fld "imm" 7 0 : Field)] : Pattern),
    (pat "RETI" 1 0xFFFF 0xA000 [] : Pattern),
    (pat "JR" 1 0xFE3F 0xB000 (f3 0 1 0) : Pattern),
    (pat "WAIT" 1 0xFFFF 0xC000 [] : Pattern),
    (pat "LIW" 2 0xF1FF 0xF000 [(fld "rd" 11 9 : Field), (imm16 : Field)] : Pattern),
    (pat "JAL" 2 0xF1FF 0xF001 [(fld "rd" 11 9 : Field), (imm16 : Field)] : Pattern),
    (pat "BEQ" 2 0xFE07 0xF002 [(fld "rs1" 8 6 : Field), (fld "rs2" 5 3 : Field), (imm16 : Field)] : Pattern) ]

/-- **The toy ISA** (module header). -/
def toy : IsaDesc where
  config := { name := "toy", regWidth := 16, addrWidth := 16, exts := []
              params := [({ name := "VECTOR", width := 16, value := 0x0100 } : Param)] }
  state :=
    { files := [({ name := "r", width := 16, idxWidth := 3, size := 7, shared := true
                   map := (.fixed 0 : RegIx) :: (List.range 7).map RegIx.slot } : RegFile)]
      scalars := [({ name := "f", ty := .bv 3, reset := 0, shared := false } : Scalar),
                  ({ name := "epc", ty := .bv 16, reset := 0, shared := false } : Scalar),
                  ({ name := "cause", ty := .bv 4, reset := 0, shared := false } : Scalar),
                  ({ name := "tval", ty := .bv 16, reset := 0, shared := false } : Scalar),
                  ({ name := "irq", ty := .bv 1, reset := 0, shared := false } : Scalar)]
      spaces := [({ name := "mem", addrWidth := 16 } : Space)]
      effs := [({ name := "reti", args := [], res := .bv 16, result := .sreg "epc", upds := [], shared := false }
        : Eff)] }
  decode :=
    { parcel := 16, lenRules := [({ mask := 0xF000, bits := 0xF000, parcels := 2 } : LenRule)], lenDefault := 1
      patterns := toyPatterns
      illegal := [({ parcels := 1, mask := 0xF000, bits := 0 } : Enc)] }
  sem := { kinds := toyKinds, fns := [(toyFlags : Fn)] }
  control :=
    { fetch := "mem", commit := .sequential, causeWidth := 4, causes := [({ name := "exc", code := 1 } : Cause)]
      illegal := "exc"
      faults := [((.read, "exc") : Access × String), ((.write, "exc") : Access × String),
                 ((.rmw, "exc") : Access × String), ((.fetch, "exc") : Access × String)]
      vector := .param "VECTOR"
      entry := [(.sreg "epc" (.var 2) : Upd), (.sreg "cause" (.var 0) : Upd), (.sreg "tval" (.var 1) : Upd)]
      ret := some "reti"
      hooks := [({ name := "irq", cond := .cmp .eq (.sreg "irq") (.lit 1 1), cause := "exc"
                   ack := [(.sreg "irq" (.lit 1 0) : Upd)] } : Hook)] }
  platform :=
    { regions := [({ name := "ram", space := "mem", base := 0x0000, size := 0x8000, dev := .ram } : Region),
                  ({ name := "exit", space := "mem", base := 0xFF00, size := 2, dev := .exit } : Region),
                  ({ name := "ctr", space := "mem", base := 0xFF10, size := 2, dev := .counter } : Region)]
      resetPc := 0 }
  hints := { hot := [("r" : String), ("f" : String)], plainRam := [("ram" : String)]
             blockEnds := [("BZ" : String), ("BNZ" : String), ("SYS" : String), ("RETI" : String), ("JR" : String),
               ("JAL" : String), ("BEQ" : String)]
             invalidates := [] }

/-! ## The extension module and the clashing module -/

/-- **The toy extension**: one instruction (`MAC`, opcode `D`, free in the toy), one state element
(`acc`), one configuration entry (`MAC_SHIFT`). -/
def toyMac : Module where
  name := "mac"
  params := [({ name := "MAC_SHIFT", width := 4, value := 0 } : Param)]
  files := []
  scalars := [({ name := "acc", ty := .bv 16, reset := 0, shared := false } : Scalar)]
  effs := []
  patterns := [(pat "MAC" 1 0xF007 0xD000 (f3 1 1 1) : Pattern)]
  illegal := []
  kinds :=
    let v := PExpr.bin .add (.sreg "acc") (.sh .lshr (.bin .mul rs1 rs2) (.param "MAC_SHIFT"))
    [(kind "MAC" [(("rd", 3) : String × Nat), (("rs1", 3) : String × Nat), (("rs2", 3) : String × Nat)]
      (.wsreg "acc" v (.wreg "r" (fl "rd") v .ret)) : Kind)]
  fns := []
  causes := []
  hooks := []

/-- **A clashing module**: `DBL` takes opcode `1`, ADD's, at ADD's priority. -/
def toyClash : Module where
  name := "dbl"
  params := []
  files := []
  scalars := []
  effs := []
  patterns := [(pat "DBL" 1 0xF007 0x1000 (f3 1 1 1) : Pattern)]
  illegal := []
  kinds := [(kind "DBL" [(("rd", 3) : String × Nat), (("rs1", 3) : String × Nat), (("rs2", 3) : String × Nat)]
    (.wreg "r" (fl "rd") (.bin .add rs1 rs1) .ret) : Kind)]
  fns := []
  causes := []
  hooks := []

/-- The toy with the extension composed in. -/
def toyWithMac : IsaDesc := compose toy toyMac

/-! ## Programs for the toy, assembled here -/

namespace Asm
def r3 (op rd a b : Nat) (sub : Nat := 0) : Nat := op <<< 12 ||| rd <<< 9 ||| a <<< 6 ||| b <<< 3 ||| sub
def ADD (rd a b : Nat) : List Nat := [r3 1 rd a b]
def SUB (rd a b : Nat) : List Nat := [r3 2 rd a b]
def AND (rd a b : Nat) : List Nat := [r3 3 rd a b]
def LI (rd imm : Nat) : List Nat := [0x4000 ||| rd <<< 9 ||| imm % 256]
def LD (rd a : Nat) : List Nat := [0x5000 ||| rd <<< 9 ||| a <<< 6]
def ST (b a : Nat) : List Nat := [0x6000 ||| a <<< 6 ||| b <<< 3]
def BZ (off : Int) : List Nat := [0x7000 ||| (off % 512).toNat]
def BNZ (off : Int) : List Nat := [0x8000 ||| (off % 512).toNat]
def SYS (imm : Nat) : List Nat := [0x9000 ||| imm % 256]
def RETI : List Nat := [0xA000]
def JR (a : Nat) : List Nat := [0xB000 ||| a <<< 6]
def WAIT : List Nat := [0xC000]
def MAC (rd a b : Nat) : List Nat := [r3 0xD rd a b]
def LIW (rd imm : Nat) : List Nat := [0xF000 ||| rd <<< 9, imm]
def JAL (rd imm : Nat) : List Nat := [0xF001 ||| rd <<< 9, imm]
def BEQ (a b imm : Nat) : List Nat := [0xF002 ||| a <<< 6 ||| b <<< 3, imm]
/-- A raw word. -/
def W (w : Nat) : List Nat := [w]
end Asm

/-- A program's segment: a byte address and the 16-bit parcels from it. -/
abbrev Seg := Nat × List Nat
/-- A named program. -/
abbrev Prog := String × List Seg

open Asm in
/-- **The test programs**: each a list of (byte address, 16-bit parcels). The handler is at 0x100
(the trap vector). The exit device is at 0xff00, the counter at 0xff10.

| program | what it does | exit |
|---|---|---|
| `p_arith` | LI, LI, ADD, LIW, ST to the exit device | 12 |
| `p_loop` | 3 + 2 + 1 by a loop on SUB's zero flag (BNZ back) | 6 |
| `p_sys` | SYS traps at the next pc; the handler adds and returns (RETI); the word 0x1000 is NOP (priority) | 9 |
| `p_mem` | two counter reads (0, then 1), a RAM store and load, a load from an unmapped address traps | 43 |
| `p_irq` | (run with irq = 1) the interrupt is taken before the first fetch; the handler returns | 45 |
| `p_illegal` | WAIT retires; the word 0x0000 is an illegal encoding | 77 |
| `p_nopattern` | the word 0x3001 matches no pattern | 88 |
| `p_fetchfault` | a jump to an unmapped address; its fetch faults | 99 |
| `p_jump` | BEQ, JAL, SUB into the hard-wired r0, BZ, JR, AND | 4 |
| `p_mac` | MAC twice: 24 with the extension; without it MAC is illegal and the handler exits with 1 | 24 / 1 |
-/
def toyPrograms : List Prog :=
  [ (("p_arith", [((0, LI 1 5 ++ LI 2 7 ++ ADD 3 1 2 ++ LIW 4 0xff00 ++ ST 3 4) : Seg)]) : Prog),
    (("p_loop", [((0, LI 1 3 ++ LI 2 1 ++ LI 3 0 ++ ADD 3 3 1 ++ SUB 1 1 2 ++ BNZ (-2) ++ LIW 4 0xff00 ++
        ST 3 4) : Seg)]) : Prog),
    (("p_sys", [((0, LI 1 9 ++ SYS 1 ++ W 0x1000 ++ LIW 4 0xff00 ++ ST 5 4) : Seg),
        ((0x100, ADD 5 5 1 ++ RETI) : Seg)]) : Prog),
    (("p_mem", [((0, LIW 4 0xff10 ++ LD 1 4 ++ LD 2 4 ++ LIW 5 0x200 ++ LI 3 42 ++ ST 3 5 ++ LD 6 5 ++ ADD 7 6 2 ++
        LIW 5 0x9000 ++ LD 6 5) : Seg), ((0x100, LIW 4 0xff00 ++ ST 7 4) : Seg)]) : Prog),
    (("p_irq", [((0, LI 2 3 ++ ADD 6 6 2 ++ LIW 4 0xff00 ++ ST 6 4) : Seg), ((0x100, LI 6 42 ++ RETI) : Seg)]) : Prog),
    (("p_illegal", [((0, WAIT ++ W 0x0000) : Seg), ((0x100, LIW 4 0xff00 ++ LI 5 77 ++ ST 5 4) : Seg)]) : Prog),
    (("p_nopattern", [((0, W 0x3001) : Seg), ((0x100, LIW 4 0xff00 ++ LI 5 88 ++ ST 5 4) : Seg)]) : Prog),
    (("p_fetchfault", [((0, LIW 1 0x9000 ++ JR 1) : Seg), ((0x100, LIW 4 0xff00 ++ LI 5 99 ++ ST 5 4) : Seg)]) : Prog),
    (("p_jump", [((0, LI 1 5 ++ LI 2 5 ++ BEQ 1 2 0x10 ++ LI 3 1) : Seg),
        ((0x10, JAL 7 0x20 ++ AND 3 1 7 ++ LIW 4 0xff00 ++ ST 3 4) : Seg),
        (0x20, SUB 0 1 2 ++ BZ 2 ++ LI 3 9 ++ JR 7)]) : Prog),
    (("p_mac", [((0, LI 1 3 ++ LI 2 4 ++ MAC 3 1 2 ++ MAC 3 1 2 ++ LIW 4 0xff00 ++ ST 3 4) : Seg),
        (0x100, LIW 4 0xff00 ++ LI 5 1 ++ ST 5 4)]) : Prog) ]

/-- A program as an image: little-endian parcels from each address. -/
def progImage (segs : List (Nat × List Nat)) : HDLProof.Run.Image :=
  { segments := (segs.map fun (a, ws) =>
      let bs := ws.flatMap fun w => [UInt8.ofNat (w % 256), UInt8.ofNat (w / 256 % 256)]
      ({ addr := a, bytes := ⟨bs.toArray⟩, memsz := bs.length } : HDLProof.Run.Segment)).toArray
    entry := 0 }

/-- A program as `$readmemh` text of 16-bit words (`@` gives a word address), for `isa_ref_run`. -/
def progHex (segs : List (Nat × List Nat)) : String :=
  let hx (k n : Nat) : String := let ds := Nat.toDigits 16 n; String.ofList (List.replicate (k - ds.length) '0' ++ ds)
  String.join (segs.map fun (a, ws) => s!"@{hx 1 (a / 2)}\n" ++ " ".intercalate (ws.map (hx 4)) ++ "\n")

/-- A program of `toyPrograms` by name. -/
def toyProgram (n : String) : List (Nat × List Nat) := ((toyPrograms.find? (·.1 == n)).map (·.2)).getD []

/-- A program's exit code after at most 60 steps on a description, from reset (with the interrupt
line set, if asked). -/
def exitOf (d : IsaDesc) (n : String) (irq : Bool) : Option Nat :=
  let s := d.load (progImage (toyProgram n))
  let s := if irq then { s with scal := upd s.scal "irq" (.bv 1 1) } else s
  (d.run 60 s).1.exit

/-- The programs, and whether each starts with the interrupt line set. -/
def toyRuns : List (String × Bool) :=
  [(("p_arith", false) : String × Bool), (("p_loop", false) : String × Bool), (("p_sys", false) : String × Bool),
   (("p_mem", false) : String × Bool), (("p_irq", true) : String × Bool), (("p_illegal", false) : String × Bool),
   (("p_nopattern", false) : String × Bool), (("p_fetchfault", false) : String × Bool),
   (("p_jump", false) : String × Bool), (("p_mac", false) : String × Bool)]

/-! ## Kernel checks of the fixtures -/

/-- The toy ISA is well-formed. -/
theorem toy_wf : toy.WF := by decide +kernel

/-- The extension does not clash with the toy. -/
theorem toyMac_ok : toyMac.OK toy := by decide +kernel

/-- The toy with the extension is well-formed. -/
theorem toyWithMac_wf : toyWithMac.WF := by decide +kernel

/-- The clashing module is refused for its encoding: `DBL` takes ADD's words at ADD's priority. -/
theorem toyClash_faults : toyClash.faults toy = [(.clashEncoding "DBL" "ADD" : Fault)] := by decide +kernel

/-- **The programs' known exit codes on the toy**, decided in the kernel (MAC is illegal on the toy:
the handler exits with 1). -/
theorem toy_exits : toyRuns.map (fun (n, i) => exitOf toy n i) =
    [(some 12 : Option Nat), (some 6 : Option Nat), (some 9 : Option Nat), (some 43 : Option Nat),
     (some 45 : Option Nat), (some 77 : Option Nat), (some 88 : Option Nat), (some 99 : Option Nat),
     (some 4 : Option Nat), (some 1 : Option Nat)] := by decide +kernel

/-- **The same programs on the toy with the extension**: the toy's programs end as on the toy, and MAC
runs (3 * 4 twice: 24). -/
theorem toyWithMac_exits : toyRuns.map (fun (n, i) => exitOf toyWithMac n i) =
    [(some 12 : Option Nat), (some 6 : Option Nat), (some 9 : Option Nat), (some 43 : Option Nat),
     (some 45 : Option Nat), (some 77 : Option Nat), (some 88 : Option Nat), (some 99 : Option Nat),
     (some 4 : Option Nat), (some 24 : Option Nat)] := by decide +kernel

/-! ## Kernel checks of the text form: `parse? (render x) = some x` -/

set_option maxRecDepth 100000 in
/-- The toy ISA's text reads back as the toy ISA. -/
theorem toy_text : IsaDesc.parse? toy.render = some toy := by
  rw [IsaDesc.parse?_render]; decide +kernel

set_option maxRecDepth 100000 in
/-- The extension's text reads back as the extension. -/
theorem toyMac_text : Module.parse? toyMac.render = some toyMac := by
  rw [Module.parse?_render]; decide +kernel

set_option maxRecDepth 100000 in
/-- The clashing module's text reads back as the clashing module. -/
theorem toyClash_text : Module.parse? toyClash.render = some toyClash := by
  rw [Module.parse?_render]; decide +kernel

end LIFT.Desc.Fixture
