/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# Test programs for the RV64 engine lockstep: directed self-tests and random programs

No firmware lives in this repository. Every program here is assembled in Lean when the test runs, with RV32's
encoders and two-pass assembler (`LIFTRV32Sail/Sail_Oracle/Asm.lean`, `LIFTRV32Sail/Sail_Oracle/Programs.lean`: the
RV64 base encodings are RV32's) and the RV64 encoders below (the W instructions, LD, LWU, SD, 6-bit shift amounts,
the A extension, SFENCE.VMA). A constant is loaded as a compiler loads it on RV64 (`li64`: `lui`/`addiw` for a
32-bit value, else shifts by 12), and an address by `auipc` (`la64`), since RV32's `lui` sign-extends on RV64.

- `selftests`: small directed programs at 0x80000000, HTIF `tohost` at 0x80001000 (written by one `sd`). Each ends
  by writing `tohost` (exit code 0 when its own checks pass, else the number of the failed check). Together they
  reach: the W instructions and their sign extension, LD, LWU, SD and the narrower loads of a 64-bit word, 6-bit
  shifts, M and its W forms with division's corner cases (`wops`); LR/SC and the AMOs (`amo`); a timer interrupt
  through the CLINT (`timer`); User mode entered by MRET, and its ECALL (`user`); Supervisor mode under Sv39 with
  4 KiB pages, a store and loads through the TLB, an SFENCE.VMA and the same load after it (`sv39`); Supervisor mode
  under Sv39 with a 2 MiB and a 1 GiB page, and a superpage's leaf changed with no SFENCE.VMA (`superpage`); and a
  program that fails on purpose (`fail_control`, exit code 3).
- `smcPrograms`: self-modifying programs, for the engines with a decode cache: an instruction that has run is
  rewritten by SW, SH, SB, by one SD rewriting two instructions, by a SW from another page, by a SW that runs inside a
  block, and by a SW through another virtual page mapped to the code's physical page (Sv39), then run again.
- `randomProgram seed body`: a prologue (trap handler, base registers, random 64-bit register values, the privilege
  MRET enters: User, Supervisor or Machine), a body of random instructions, and an epilogue that writes `tohost`.
  The body mixes RV64I and its W forms, M and its W forms, loads and stores of every width into a RAM window
  (aligned 7 times in 8), LR/SC and AMOs on one word of the window, CLINT accesses, accesses to an unmapped address,
  forward branches and jumps, CSR instructions (accessible, read-only and inaccessible CSRs), ECALL, EBREAK, WFI,
  FENCE, FENCE.I, SFENCE.VMA, MRET (to the next item), and words of unused or partly random encodings. The handler
  skips the trapping instruction (mepc + 4), so every trap is followed by more of the body. Each seed gives one
  program; the generator is RV32's SplitMix64.

The body never writes the reserved registers x26 to x31 (the base registers and the handler's scratch), never jumps
backwards, never writes `mtvec`, `medeleg`, `mideleg`, `stvec` or `satp` (so every trap reaches the handler in
Machine mode and no access is translated), writes `mepc` only just before an MRET to the next item, and never
branches into the middle of an item of several words.
-/
import LIFTRV32Sail.Sail_Oracle.Programs

namespace LIFTRV64Sail.Programs

open LIFTRV32Sail.Asm
open LIFTRV32Sail.Programs (Item assemble W lbl br j Rng pick csrr csrw nop)

/-! ## RV64 encoders -/

def slli64 (rd rs1 sh : Nat) : UInt32 := iType (sh % 64) rs1 1 rd 0x13
def srli64 (rd rs1 sh : Nat) : UInt32 := iType (sh % 64) rs1 5 rd 0x13
def srai64 (rd rs1 sh : Nat) : UInt32 := iType (0x400 + sh % 64) rs1 5 rd 0x13
def addiw (rd rs1 : Nat) (imm : Int) : UInt32 := iType imm rs1 0 rd 0x1B
def slliw (rd rs1 sh : Nat) : UInt32 := iType (sh % 32) rs1 1 rd 0x1B
def srliw (rd rs1 sh : Nat) : UInt32 := iType (sh % 32) rs1 5 rd 0x1B
def sraiw (rd rs1 sh : Nat) : UInt32 := iType (0x400 + sh % 32) rs1 5 rd 0x1B
def addw (rd rs1 rs2 : Nat) : UInt32 := rType 0 rs2 rs1 0 rd 0x3B
def subw (rd rs1 rs2 : Nat) : UInt32 := rType 0x20 rs2 rs1 0 rd 0x3B
def sllw (rd rs1 rs2 : Nat) : UInt32 := rType 0 rs2 rs1 1 rd 0x3B
def srlw (rd rs1 rs2 : Nat) : UInt32 := rType 0 rs2 rs1 5 rd 0x3B
def sraw (rd rs1 rs2 : Nat) : UInt32 := rType 0x20 rs2 rs1 5 rd 0x3B
/-- An M instruction's W form: `f3` 0 MULW, 4 DIVW, 5 DIVUW, 6 REMW, 7 REMUW. -/
def mOpW (f3 rd rs1 rs2 : Nat) : UInt32 := rType 1 rs2 rs1 f3 rd 0x3B
def ld (rd rs1 : Nat) (imm : Int) : UInt32 := iType imm rs1 3 rd 0x03
def lwu (rd rs1 : Nat) (imm : Int) : UInt32 := iType imm rs1 6 rd 0x03
def sd (rs2 rs1 : Nat) (imm : Int) : UInt32 := sType imm rs2 rs1 3 0x23
/-- An A instruction: `f5` the operation (2 LR, 3 SC, 0 AMOADD, 1 AMOSWAP, 4 AMOXOR, 8 AMOOR, 12 AMOAND, 16 AMOMIN,
20 AMOMAX, 24 AMOMINU, 28 AMOMAXU), `f3` 2 for a word, 3 for a double word, `aqrl` the ordering bits. -/
def amo (f5 f3 rd rs1 rs2 : Nat) (aqrl : Nat := 0) : UInt32 :=
  .ofNat (f5 <<< 27 ||| (aqrl % 4) <<< 25 ||| rs2 <<< 20 ||| rs1 <<< 15 ||| f3 <<< 12 ||| rd <<< 7 ||| 0x2F)
def sfenceVma : UInt32 := 0x12000073

/-! ## Constants and addresses -/

/-- `v` as a signed 64-bit number. -/
def signed64 (v : Int) : Int :=
  let u := v % 2 ^ 64
  if u ≥ 2 ^ 63 then u - 2 ^ 64 else u

/-- The low 12 bits of `v`, sign-extended. -/
def lo12i (v : Int) : Int := (v % 4096 + 2048) % 4096 - 2048

/-- The words of `rd := v` (`v` signed, below 2^63 in size): `addi`, or `lui` and `addiw` for a 32-bit value; else
the words of `(v - lo) / 4096`, a shift left by 12 and the low 12 bits `lo`. -/
def liWords (rd : Nat) : Nat → Int → List UInt32
  | 0, _ => []
  | fuel + 1, v =>
    let lo := lo12i v
    let hi := (v - lo) / 4096
    if -2 ^ 31 ≤ v ∧ v < 2 ^ 31 then
      if hi == 0 then [addi rd 0 lo] else [lui rd (bits hi 20), addiw rd rd lo]
    else liWords rd fuel hi ++ [slli64 rd rd 12] ++ (if lo == 0 then [] else [addi rd rd lo])

/-- `rd := v`, for any 64-bit value (taken modulo 2^64). -/
def li64 (rd : Nat) (v : Int) : List Item := (liWords rd 8 (signed64 v)).map Item.w

/-- `rd := target` by `auipc` and `addi` (the target computed from the label addresses). -/
def laRel (rd : Nat) (target : (String → Int) → Int) : List Item :=
  [.rel fun L pc => let off := target L - pc; auipc rd (bits ((off - lo12i off) / 4096) 20),
   .rel fun L pc => addi rd rd (lo12i (target L - (pc - 4)))]

/-- `rd := the address of label l`. -/
def la64 (rd : Nat) (l : String) : List Item := laRel rd fun L => L l

/-- `rd := a` for an address `a`. -/
def laAbs (rd a : Nat) : List Item := laRel rd fun _ => a

-- registers
def gp : Nat := 3
def t2 : Nat := 7
def s1 : Nat := 9
def a4 : Nat := 14

/-- The self-tests' `tohost`. -/
def tohostAt : Nat := 0x80001000

/-- `pass` (exit code 0) and `fail` (exit code = check number in gp) blocks: `tohost` written by one `sd`. -/
def passFail : List Item :=
  [lbl "pass"] ++ li64 t0 tohostAt ++ [W (addi t1 0 1), W (sd t1 t0 0), W (jal 0 0),
   lbl "fail"] ++ li64 t0 tohostAt ++ [W (slli64 t1 gp 1), W (ori t1 t1 1), W (sd t1 t0 0), W (jal 0 0)]

/-- `bne a, b, fail` after `t2 := v`. -/
def expect (a : Nat) (v : Int) : List Item := li64 t2 v ++ [br (bne a t2) "fail"]

/-- Check number `n`: `gp := n`. -/
def check (n : Nat) : List Item := li64 gp n

/-! ## The self-tests -/

/-- The W instructions, 64-bit memory accesses, 6-bit shifts, M and its W forms (Machine mode). -/
def wops : ByteArray := assemble 0x80000000 <|
  check 1 ++ li64 a1 0x7fffffff ++ li64 a2 1 ++ [W (addw a0 a1 a2)] ++ expect a0 0xFFFFFFFF80000000 ++
  check 2 ++ [W (subw a0 a2 a1)] ++ expect a0 0xFFFFFFFF80000002 ++
  check 3 ++ li64 a1 0x123456789 ++ [W (addiw a0 a1 0)] ++ expect a0 0x23456789 ++
    [W (slliw a0 a1 4)] ++ expect a0 0x34567890 ++
  check 4 ++ li64 a1 0xFFFFFFFF80000000 ++ [W (sraiw a0 a1 4)] ++ expect a0 0xFFFFFFFFF8000000 ++
    [W (srliw a0 a1 4)] ++ expect a0 0x08000000 ++ li64 a2 36 ++ [W (sllw a0 a1 a2)] ++ expect a0 0 ++
    li64 a2 4 ++ [W (sraw a0 a1 a2)] ++ expect a0 0xFFFFFFFFF8000000 ++ [W (srlw a0 a1 a2)] ++ expect a0 0x08000000 ++
  check 5 ++ li64 a1 1 ++ [W (slli64 a0 a1 63)] ++ expect a0 0x8000000000000000 ++
    [W (srai64 a0 a0 62)] ++ expect a0 0xFFFFFFFFFFFFFFFE ++ [W (srli64 a0 a0 60)] ++ expect a0 0xF ++
  check 6 ++ li64 a1 0x8000 ++ li64 a2 0x10000 ++ [W (mOpW 0 a0 a1 a2)] ++ expect a0 0xFFFFFFFF80000000 ++
    [W (mOp 0 a0 a1 a2)] ++ expect a0 0x80000000 ++
    li64 a1 0xFFFFFFFFFFFFFFFF ++ li64 a2 0xFFFFFFFFFFFFFFFF ++ [W (mOp 3 a0 a1 a2)] ++ expect a0 0xFFFFFFFFFFFFFFFE ++
  check 7 ++ li64 a1 0xFFFFFFFF80000000 ++ li64 a2 0xFFFFFFFFFFFFFFFF ++ [W (mOpW 4 a0 a1 a2)] ++
    expect a0 0xFFFFFFFF80000000 ++ [W (mOpW 6 a0 a1 a2)] ++ expect a0 0 ++
    li64 a2 0 ++ [W (mOpW 5 a0 a1 a2)] ++ expect a0 0xFFFFFFFFFFFFFFFF ++ [W (mOpW 7 a0 a1 a2)] ++
    expect a0 0xFFFFFFFF80000000 ++
    li64 a1 0x8000000000000000 ++ li64 a2 0xFFFFFFFFFFFFFFFF ++ [W (mOp 4 a0 a1 a2)] ++ expect a0 0x8000000000000000 ++
  check 8 ++ li64 s1 0x80002000 ++ li64 t1 0x8877665544332211 ++ [W (sd t1 s1 0), W (ld a0 s1 0)] ++
    expect a0 0x8877665544332211 ++ [W (lwu a0 s1 4)] ++ expect a0 0x88776655 ++
    [W (lw a0 s1 4)] ++ expect a0 0xFFFFFFFF88776655 ++ [W (lb a0 s1 7)] ++ expect a0 0xFFFFFFFFFFFFFF88 ++
    [W (lhu a0 s1 6)] ++ expect a0 0x8877 ++ [W (sw 0 s1 4), W (ld a0 s1 0)] ++ expect a0 0x44332211 ++
  [j "pass"] ++ passFail

/-- LR/SC and the AMOs on one double word (Machine mode). -/
def amoProgram : ByteArray := assemble 0x80000000 <|
  check 1 ++ li64 s1 0x80002100 ++ li64 t1 5 ++ [W (sd t1 s1 0), W (amo 2 3 a0 s1 0)] ++ expect a0 5 ++
  check 2 ++ li64 t1 7 ++ [W (amo 3 3 a1 s1 t1)] ++ expect a1 0 ++ [W (ld a0 s1 0)] ++ expect a0 7 ++
  check 3 ++ [W (amo 3 3 a1 s1 t1)] ++ expect a1 1 ++
  check 4 ++ li64 t1 3 ++ [W (amo 0 3 a0 s1 t1)] ++ expect a0 7 ++ [W (ld a0 s1 0)] ++ expect a0 10 ++
  check 5 ++ [W (amo 1 2 a0 s1 t1 3)] ++ expect a0 10 ++ [W (lwu a0 s1 0)] ++ expect a0 3 ++
  check 6 ++ li64 t1 0xFFFFFFFFFFFFFFFF ++ [W (amo 16 2 a0 s1 t1)] ++ expect a0 3 ++ [W (lw a0 s1 0)] ++
    expect a0 0xFFFFFFFFFFFFFFFF ++ [W (amo 24 3 a0 s1 t1)] ++ expect a0 0xFFFFFFFF ++
  [j "pass"] ++ passFail

/-- A timer interrupt: `mtimecmp := 60`, MTIE and MIE on, a spin loop until the handler sees the interrupt. -/
def timer : ByteArray := assemble 0x80000000 <|
  check 1 ++ la64 t0 "handler" ++ [W (csrw 0x305 t0)] ++ li64 t0 0x02004000 ++ li64 t1 60 ++ [W (sd t1 t0 0)] ++
  li64 t1 0x80 ++ [W (csrrs 0 0x304 t1), W (csrrsi 0 0x300 8), lbl "spin", W (addi s1 s1 1), j "spin",
   lbl "handler", W (csrr t0 0x342)] ++ expect t0 0x8000000000000007 ++ [br (beq s1 0) "fail", j "pass"] ++ passFail

/-- User mode: MRET with MPP = User, an ADDW and an ECALL there, the handler checks the cause and the result. -/
def user : ByteArray := assemble 0x80000000 <|
  check 1 ++ la64 t0 "handler" ++ [W (csrw 0x305 t0)] ++ li64 t1 0x1800 ++ [W (csrrc 0 0x300 t1)] ++
  la64 t0 "u" ++ [W (csrw 0x341 t0), W mret,
   lbl "u", W (addi a0 0 5), W (addw a0 a0 a0), W ecall,
   lbl "handler", W (csrr t0 0x342)] ++ expect t0 8 ++ check 2 ++ expect a0 10 ++ [j "pass"] ++ passFail

/-- The Sv39 page tables of `sv39`: the root at 0x80004000, one table per level below it; virtual 0x80000000 (the
code), 0x80001000 (`tohost`) map to themselves, 0x80002000 to 0x80008000; 4 KiB pages with A and D set. -/
def sv39Tables : List Item :=
  li64 t0 0x80004010 ++ li64 t1 0x20001401 ++ [W (sd t1 t0 0)] ++
  li64 t0 0x80005000 ++ li64 t1 0x20001801 ++ [W (sd t1 t0 0)] ++
  li64 t0 0x80006000 ++ li64 t1 0x200000CF ++ [W (sd t1 t0 0)] ++ li64 t1 0x200004C7 ++ [W (sd t1 t0 8)] ++
  li64 t1 0x200020C7 ++ [W (sd t1 t0 16)]

/-- Supervisor mode under Sv39: the tables (`sv39Tables`), `satp`, MRET to Supervisor mode; there a store and loads
through the TLB at virtual 0x80002000, an ADDW, an SFENCE.VMA and the same load after it, then ECALL; the handler
(Machine mode, no translation) checks the cause and reads the stored double word at physical 0x80008000. -/
def sv39 : ByteArray := assemble 0x80000000 <|
  check 1 ++ sv39Tables ++ li64 t1 0x8000000000080004 ++ [W (csrw 0x180 t1)] ++
  la64 t0 "handler" ++ [W (csrw 0x305 t0)] ++ li64 t1 0x1800 ++ [W (csrrc 0 0x300 t1)] ++ li64 t1 0x800 ++
  [W (csrrs 0 0x300 t1)] ++ la64 t0 "s" ++ [W (csrw 0x341 t0), W mret, lbl "s"] ++
  check 2 ++ li64 s1 0x80002000 ++ li64 t1 0x1122334455667788 ++ [W (sd t1 s1 0), W (ld a0 s1 0),
   br (bne a0 t1) "fail", W (lwu a0 s1 4)] ++ expect a0 0x11223344 ++
  check 3 ++ li64 a1 0x7fffffff ++ li64 a2 1 ++ [W (addw a3 a1 a2)] ++ expect a3 0xFFFFFFFF80000000 ++
  check 4 ++ li64 t1 0x1122334455667788 ++ [W sfenceVma, W (ld a0 s1 0), br (bne a0 t1) "fail", W (sw 0 s1 0),
   W (ld a0 s1 0)] ++ expect a0 0x1122334400000000 ++ [W ecall,
   lbl "handler", W (csrr t0 0x342)] ++ expect t0 9 ++ check 5 ++ li64 t0 0x80008000 ++ [W (ld a0 t0 0)] ++
  expect a0 0x1122334400000000 ++ [j "pass"] ++ passFail

/-- The page tables of `superpage`: the root at 0x80004000; its entry 2 points to a table at 0x80005000 whose entry 0
maps virtual 0x80000000 to itself as a 2 MiB page; its entry 3 maps virtual 0xC0000000 to physical 0x80000000 as a
1 GiB page. Both leaves are R, W, X with A and D set. -/
def superpageTables : List Item :=
  li64 t0 0x80004010 ++ li64 t1 0x20001401 ++ [W (sd t1 t0 0)] ++ li64 t1 0x200000CF ++ [W (sd t1 t0 8)] ++
  li64 t0 0x80005000 ++ li64 t1 0x200000CF ++ [W (sd t1 t0 0)]

/-- Supervisor mode under Sv39 with superpages (`superpageTables`): the code runs in the 2 MiB page. A store and a
load through the 2 MiB page at a page number that is not 0 modulo 64 (Sail's TLB lookup misses there and walks the
table again), read back through the 1 GiB page; a store through the 1 GiB page, read back through the 2 MiB page, and
a store and load at a page number 0 modulo 64 (Sail's TLB hit). Then the 2 MiB leaf (the code's page) is made
read-only by a store through it, with no SFENCE.VMA: Sail walks the table again for the next store through it, at a
page number that is not 0 modulo 64, which faults (store page fault, cause 15) and writes nothing. -/
def superpage : ByteArray := assemble 0x80000000 <|
  check 1 ++ superpageTables ++ li64 t1 0x8000000000080004 ++ [W (csrw 0x180 t1)] ++
  la64 t0 "handler" ++ [W (csrw 0x305 t0)] ++ li64 t1 0x1800 ++ [W (csrrc 0 0x300 t1)] ++ li64 t1 0x800 ++
  [W (csrrs 0 0x300 t1)] ++ la64 t0 "s" ++ [W (csrw 0x341 t0), W mret, lbl "s"] ++
  check 2 ++ li64 s1 0x80003008 ++ li64 t1 0x1122334455667788 ++ [W (sd t1 s1 0), W (ld a0 s1 0),
   br (bne a0 t1) "fail"] ++ li64 a1 0xC0003008 ++ [W (ld a0 a1 0)] ++ expect a0 0x1122334455667788 ++
  check 3 ++ li64 s1 0xC0010000 ++ li64 t1 0x0102030405060708 ++ [W (sd t1 s1 0)] ++ li64 a1 0x80010000 ++
   [W (ld a0 a1 0)] ++ expect a0 0x0102030405060708 ++ li64 s1 0xC0040000 ++ [W (sd t1 s1 0), W (ld a0 s1 0)] ++
   expect a0 0x0102030405060708 ++
  check 4 ++ li64 t0 0x80005000 ++ li64 t1 0x200000CB ++ [W (sd t1 t0 0)] ++ li64 s1 0x80003010 ++
   [W (sd t1 s1 0), j "fail",
   lbl "handler", W (csrr t0 0x342)] ++ expect t0 15 ++ check 5 ++ li64 t0 0x80003010 ++ [W (ld a0 t0 0)] ++
  expect a0 0 ++ [j "pass"] ++ passFail

/-- A program that fails its check 3 on purpose: verdict FAIL(3). -/
def failControl : ByteArray := assemble 0x80000000 <| check 3 ++ [j "fail"] ++ passFail

/-- The directed programs: a name, the bytes at 0x80000000 (`tohost` at `tohostAt`), the expected verdict. -/
def selftests : List (String × ByteArray × String) :=
  [("wops", wops, "PASS"), ("amo", amoProgram, "PASS"), ("timer", timer, "PASS"), ("user", user, "PASS"),
   ("sv39", sv39, "PASS"), ("superpage", superpage, "PASS"), ("fail_control", failControl, "FAIL(3)")]

/-! ## Self-modifying programs (the cache and block engines) -/

def s2 : Nat := 18
def t3 : Nat := 28

/-- The number of words of an assembler list (labels take none). -/
def itemWords (items : List Item) : Nat :=
  items.foldl (fun n it => match it with | .lbl _ => n | _ => n + 1) 0

/-- A program that runs the word at `patch` (`addi a0, a0, 1`) 3 times, rewrites it with `store` (which may use t0 =
the address of `patch`), runs it 2 more times, and checks that `a0` is `want`. -/
def smcProgram (store : List Item) (want : Int) : ByteArray := assemble 0x80000000 <|
  check 1 ++ li64 a0 0 ++ li64 s2 0 ++ li64 s1 3 ++
  [lbl "loop", lbl "patch", W (addi a0 a0 1), W (addi s1 s1 (-1)), br (bne s1 0) "loop", br (bne s2 0) "check"] ++
  la64 t0 "patch" ++ store ++ li64 s2 1 ++ li64 s1 2 ++ [j "loop", lbl "check"] ++
  expect a0 want ++ [j "pass"] ++ passFail

/-- The same with two words at an 8-byte-aligned `patch` (`addi a0, a0, 1` twice), both rewritten by one SD
(`addi a0, a0, 16; addi a0, a0, 32`): `a0 = 3 * 2 + 2 * 48 = 102`. A cache that dropped only one of the two words'
entries ends with 40 or 70. -/
def smcSd : ByteArray :=
  let pre := check 1 ++ li64 a0 0 ++ li64 s2 0 ++ li64 s1 3
  let pad := if itemWords pre % 2 == 0 then [] else [W nop]
  assemble 0x80000000 <|
    pre ++ pad ++ [lbl "loop", lbl "patch", W (addi a0 a0 1), W (addi a0 a0 1), W (addi s1 s1 (-1)),
      br (bne s1 0) "loop", br (bne s2 0) "check"] ++
    la64 t0 "patch" ++ li64 t1 0x0205051301050513 ++ [W (sd t1 t0 0)] ++ li64 s2 1 ++ li64 s1 2 ++
    [j "loop", lbl "check"] ++ expect a0 102 ++ [j "pass"] ++ passFail

/-- The loop on the page at 0x80002000, rewritten by a SW on the first page. -/
def smcFar : ByteArray :=
  let pre := check 1 ++ li64 a0 0 ++ li64 s1 3 ++ [br (jal 1) "far"] ++
    la64 t0 "patch" ++ li64 t1 0x01050513 ++ [W (sw t1 t0 0)] ++ li64 s1 2 ++ [br (jal 1) "far"] ++
    expect a0 35 ++ [j "pass"] ++ passFail
  assemble 0x80000000 <| pre ++ List.replicate (2048 - itemWords pre) (W 0) ++
    [lbl "far", lbl "patch", W (addi a0 a0 1), W (addi s1 s1 (-1)), br (bne s1 0) "patch", W (jalr 0 1 0)]

/-- A store that runs inside a block and rewrites a word a block runs: the loop `patch: addi a0, a0, k; add t1, t1,
t3; sw t1, 0(t0); addi s1, s1, -1; bne s1, x0, patch` (`t0` = the address of `patch`, `t3` = 1 << 20, so each store
writes the next `addi` with `k + 1`) runs 4 times: `a0 = 1 + 2 + 3 + 4 = 10`. With `next`, the store rewrites the
instruction right after it in the same block: `a0 = 2 + 3 + 4 + 5 = 14`. -/
def smcBlock (next : Bool) : ByteArray := assemble 0x80000000 <|
  check 1 ++ li64 a0 0 ++ li64 s1 4 ++ li64 t1 0x00150513 ++ li64 t3 0x100000 ++ la64 t0 "patch" ++
  (if next then
    [lbl "loop", W (add t1 t1 t3), W (sw t1 t0 0), lbl "patch", W (addi a0 a0 1), W (addi s1 s1 (-1)),
     br (bne s1 0) "loop"]
  else
    [lbl "patch", W (addi a0 a0 1), W (add t1 t1 t3), W (sw t1 t0 0), W (addi s1 s1 (-1)),
     br (bne s1 0) "patch"]) ++
  expect a0 (if next then 14 else 10) ++ [j "pass"] ++ passFail

/-- Supervisor mode under Sv39, the code page also mapped at virtual 0x80003000 (read and write): a load through the
alias (filling its TLB entry), the loop of `smcProgram` at the code's own address, and the rewriting SW through the
alias, so the store hits the software TLB and runs on the fast path; a decode cache keyed by the physical pc must
drop the word (`a0 = 35`). ECALL ends it; the handler checks the cause. -/
def smcAlias : ByteArray := assemble 0x80000000 <|
  check 1 ++ sv39Tables ++ li64 t1 0x200000C7 ++ [W (sd t1 t0 24)] ++ li64 t1 0x8000000000080004 ++
  [W (csrw 0x180 t1)] ++ la64 t0 "handler" ++ [W (csrw 0x305 t0)] ++ li64 t1 0x1800 ++ [W (csrrc 0 0x300 t1)] ++
  li64 t1 0x800 ++ [W (csrrs 0 0x300 t1)] ++ la64 t0 "s" ++ [W (csrw 0x341 t0), W mret, lbl "s"] ++
  check 2 ++ la64 t0 "patch" ++ li64 t3 0x3000 ++ [W (add t0 t0 t3), W (lw t2 t0 0)] ++ li64 t3 0x00150513 ++
  [br (bne t2 t3) "fail"] ++ check 3 ++ li64 a0 0 ++ li64 s2 0 ++ li64 s1 3 ++
  [lbl "loop", lbl "patch", W (addi a0 a0 1), W (addi s1 s1 (-1)), br (bne s1 0) "loop", br (bne s2 0) "check"] ++
  li64 t1 0x01050513 ++ [W (sw t1 t0 0)] ++ li64 s2 1 ++ li64 s1 2 ++ [j "loop", lbl "check"] ++
  expect a0 35 ++ [W ecall, lbl "handler", W (csrr t0 0x342)] ++ expect t0 9 ++ [j "pass"] ++ passFail

/-- The self-modifying programs: an instruction that has run (so a decode cache holds it) is rewritten by a store and
run again; each program checks its own result. `smc_sw`: SW of `addi a0, a0, 16` (`a0 = 35`); `smc_sh`: SH of 0x0025
into the upper half (`addi a0, a0, 2`, `a0 = 7`); `smc_sb`: SB of 0x01 into the top byte (`addi a0, a0, 17`,
`a0 = 37`); `smc_sd`: one SD rewriting two words (`smcSd`); `smc_far`: the loop on another page, rewritten by a SW from
the first page; `smc_block_loop` and `smc_block_next`: the rewriting store runs inside a block (`smcBlock`);
`smc_alias`: the code rewritten through another virtual page mapped to it, under Sv39 (`smcAlias`). Code at
0x80000000, `tohost` at `tohostAt`. -/
def smcPrograms : List (String × ByteArray) :=
  [("smc_sw", smcProgram (li64 t1 0x01050513 ++ [W (sw t1 t0 0)]) 35),
   ("smc_sh", smcProgram (li64 t1 0x0025 ++ [W (sh t1 t0 2)]) 7),
   ("smc_sb", smcProgram (li64 t1 1 ++ [W (sb t1 t0 3)]) 37),
   ("smc_sd", smcSd), ("smc_far", smcFar), ("smc_block_loop", smcBlock false), ("smc_block_next", smcBlock true),
   ("smc_alias", smcAlias)]

/-! ## Random programs -/

/-- The random programs' layout. -/
def rpBase : Nat := 0x80000000
def rpData : Nat := 0x8000C000      -- a 4 KiB RAM window; x30 = rpData + 2048
def rpTohost : Nat := 0x8000F000

/-- The CSRs the random programs read and write. -/
def rpCsrsRW : List Nat := [0x340, 0x342, 0x343, 0x300, 0x304, 0x344, 0x301, 0x320, 0xB00, 0xB02, 0x140, 0x141,
  0x142, 0x143, 0x100, 0x104, 0x144, 0x306, 0x106, 0x30A, 0x10A, 0x7A0]
/-- Read-only CSRs (a write traps), and CSRs the programs only read (`mepc`, `mtvec`, `satp`, the delegations). -/
def rpCsrsRO : List Nat := [0xC00, 0xC01, 0xC02, 0xF11, 0xF12, 0xF13, 0xF14, 0xF15, 0x341, 0x305, 0x180, 0x302,
  0x303, 0x105]
/-- CSRs that are not accessible in this configuration (or not in every privilege). -/
def rpCsrsNA : List Nat := [0x3A0, 0x3B0, 0x747, 0x001, 0x7C0, 0xFC0, 0x5A8, 0x6A8, 0xB03, 0xC03, 0x7B0, 0x7B2]
/-- Opcodes nothing in this configuration decodes. -/
def rpUnusedOpcodes : List Nat := [0x0B, 0x2B, 0x5B, 0x7B, 0x07, 0x27, 0x43, 0x47, 0x4B, 0x4F, 0x53, 0x57, 0x77]

/-- One item of a random body: words, or a jump to the start of the item `k` ahead (its byte offset is known only
when the program is assembled). Items are the branch targets, so no branch lands inside an item of two words. -/
inductive BodyItem where
  | words (ws : List UInt32)
  | fwd (k : Nat) (mk : Int → UInt32)
  /-- `auipc x25, 0; jalr rd, off(x25)` to the start of the item `k` ahead -/
  | fwdJalr (k : Nat) (rd : Nat)

/-- One random body item. Registers: rd in x0..x25. -/
def randomItem (r : Rng) : BodyItem × Rng := Id.run do
  let (k, r) := r.below 1000
  let (rd, r) := r.below 26
  let (rs1, r) := r.below 32
  let (rs2, r) := r.below 32
  let (imm, r) := r.below 4096
  let imm : Int := Int.ofNat imm - 2048
  let (x, r) := r.below 8
  if k < 180 then
    let (op, r) := pick r [add, sub, sll, slt, sltu, xor_, srl, sra, or_, and_]
    return (.words [op rd rs1 rs2], r)
  else if k < 260 then
    let (op, r) := pick r [addw, subw, sllw, srlw, sraw]
    return (.words [op rd rs1 rs2], r)
  else if k < 330 then
    return (.words [mOp x rd rs1 rs2], r)
  else if k < 390 then
    let (f3, r) := pick r [0, 4, 5, 6, 7]
    return (.words [mOpW f3 rd rs1 rs2], r)
  else if k < 480 then
    let (sh, r) := r.below 64
    let ops : List (Nat → Nat → UInt32) := [fun d s => addi d s imm, fun d s => slti d s imm,
      fun d s => sltiu d s imm, fun d s => xori d s imm, fun d s => ori d s imm, fun d s => andi d s imm,
      fun d s => slli64 d s sh, fun d s => srli64 d s sh, fun d s => srai64 d s sh]
    let (op, r) := pick r ops
    return (.words [op rd rs1], r)
  else if k < 530 then
    let (sh, r) := r.below 32
    let ops : List (Nat → Nat → UInt32) := [fun d s => addiw d s imm, fun d s => slliw d s sh,
      fun d s => srliw d s sh, fun d s => sraiw d s sh]
    let (op, r) := pick r ops
    return (.words [op rd rs1], r)
  else if k < 560 then
    let (u, r) := r.below (2 ^ 20)
    return (.words [if x % 2 == 0 then lui rd u else auipc rd u], r)
  else if k < 720 then
    -- loads and stores of every width in the RAM window (x30 = window + 2048), aligned 7 times in 8
    let (kind, r) := r.below 11
    let width : Int := match kind with | 0 | 4 | 7 => 1 | 1 | 5 | 8 => 2 | 2 | 6 | 9 => 4 | _ => 8
    let off : Int := if x == 0 then imm else imm - imm % width
    let w := match kind with
      | 0 => lb rd 30 off | 1 => lh rd 30 off | 2 => lw rd 30 off | 3 => ld rd 30 off | 4 => lbu rd 30 off
      | 5 => lhu rd 30 off | 6 => lwu rd 30 off | 7 => sb rs2 30 off | 8 => sh rs2 30 off | 9 => sw rs2 30 off
      | _ => sd rs2 30 off
    return (.words [w], r)
  else if k < 750 then
    -- LR, SC and the AMOs on the window's middle word (x30), words and double words
    let (f5, r) := pick r [2, 3, 3, 0, 1, 4, 8, 12, 16, 20, 24, 28]
    let (f3, r) := pick r [2, 3]
    return (.words [amo f5 f3 rd 30 (if f5 == 2 then 0 else rs2) (x % 4)], r)
  else if k < 770 then
    -- the CLINT: msip (x27), mtimecmp (x28), mtime (x29 - 8); words and double words, and a few faulting widths
    let (c, r) := r.below 10
    let w := match c with
      | 0 => lw rd 27 0 | 1 => sw rs2 27 0 | 2 => ld rd 28 0 | 3 => sd rs2 28 0 | 4 => sw rs2 28 4
      | 5 => ld rd 29 (-8) | 6 => lw rd 29 (-4) | 7 => sd rs2 29 (-8) | 8 => lh rd 28 0 | _ => sb rs2 27 0
    return (.words [w], r)
  else if k < 780 then
    -- an unmapped address (x26 = 0x10000000): access faults
    return (.words [if x % 2 == 0 then ld rd 26 (imm - imm % 8) else sd rs2 26 (imm - imm % 8)], r)
  else if k < 850 then
    -- forward branches by 1 to 4 items
    let (n, r) := r.below 4
    let ops : List (Int → UInt32) := [beq rs1 rs2, bne rs1 rs2, blt rs1 rs2, bge rs1 rs2, bltu rs1 rs2, bgeu rs1 rs2]
    let (mk, r) := pick r ops
    return (.fwd (n + 1) mk, r)
  else if k < 865 then
    let (n, r) := r.below 4
    return (.fwd (n + 1) (jal rd), r)
  else if k < 875 then
    let (n, r) := r.below 4
    return (.fwdJalr (n + 1) rd, r)
  else if k < 935 then
    let (sel, r) := r.below 3
    let (csr, r) := match sel with
      | 0 => pick r rpCsrsRW
      | 1 => pick r rpCsrsRO
      | _ => pick r rpCsrsNA
    let readOnly := sel == 1
    let (f3, r) := r.below 6
    let f3 := if readOnly then 2 else [1, 2, 3, 5, 6, 7][f3]!
    let src := if readOnly then 0 else rs1
    return (.words [csrOp f3 rd src csr], r)
  else if k < 942 then return (.words [ecall], r)
  else if k < 947 then return (.words [ebreak], r)
  else if k < 950 then return (.words [wfi], r)
  else if k < 958 then return (.words [if x % 2 == 0 then fence else fence_i], r)
  else if k < 962 then return (.words [sfenceVma], r)
  else if k < 967 then
    -- MRET to the next item (mepc := that item; it enters the privilege in MPP)
    return (.words [auipc 25 0, addi 25 25 16, csrw 0x341 25, mret], r)
  else
    -- a word of an unused opcode, or a partly random OP, OP-IMM, OP-32, OP-IMM-32 or MISC-MEM word (rd in x0..x25)
    let (bits, r) := r.below (2 ^ 25)
    let (u, r) := pick r rpUnusedOpcodes
    let (op, r) := pick r [u, 0x33, 0x13, 0x3B, 0x1B, 0x0F]
    let wd := ((bits >>> 5) <<< 12) ||| (rd <<< 7) ||| op
    return (.words [UInt32.ofNat wd], r)

/-- The random program of `seed`, with `bodyLen` body items: its bytes at `rpBase`; `tohost` is `rpTohost`. The
privilege MRET enters (MPP) is User for seeds 0 mod 4, Supervisor for 1 mod 4, Machine otherwise. -/
def randomProgram (seed bodyLen : Nat) : ByteArray := Id.run do
  let mut r : Rng := ⟨UInt64.ofNat seed⟩
  -- 0: jump over the handler; 1..4: the handler (x31 := mepc + 4); 5, 6: x31 := the handler; mtvec := x31
  let mut items : Array Item := (#[jal 0 20, csrr 31 0x341, addi 31 31 4, csrw 0x341 31, mret, auipc 31 0,
    addi 31 31 (-16), csrw 0x305 31].map Item.w)
  -- MPP
  items := items ++ (li64 31 0x1800).toArray.push (Item.w (csrrc 0 0x300 31))
  if seed % 4 != 0 then
    items := items ++ (li64 31 (if seed % 4 == 1 then 0x800 else 0x1800)).toArray.push (Item.w (csrrs 0 0x300 31))
  items := items ++ (laAbs 30 (rpData + 2048) ++ li64 27 0x02000000 ++ li64 28 0x02004000 ++ li64 29 0x0200C000 ++
    li64 26 0x10000000).toArray
  for i in [1:26] do
    let (v, r1) := r.next; r := r1
    let (sel, r2) := r.below 4; r := r2
    -- a random 64-bit value, or (one time in four) a random 32-bit value sign-extended
    let v : Int := if sel == 0 then signed64 (Int.ofNat (v.toNat % 2 ^ 32) - 2 ^ 31) else Int.ofNat v.toNat
    items := items ++ (li64 i v).toArray
  -- mepc := the body's start, so an MRET before the first trap re-enters the body (in the privilege of MPP)
  items := items ++ (la64 31 "b0").toArray.push (Item.w (csrw 0x341 31))
  for i in [0:bodyLen] do
    let (item, r1) := randomItem r; r := r1
    items := items.push (.lbl s!"b{i}")
    match item with
    | .words xs => items := items ++ (xs.map Item.w).toArray
    | .fwd k mk => items := items.push (br mk s!"b{min (i + k) bodyLen}")
    | .fwdJalr k rd =>
      let t := s!"b{min (i + k) bodyLen}"
      items := items ++ #[Item.w (auipc 25 0), .rel fun L pc => jalr rd 25 (L t - (pc - 4))]
  items := items.push (.lbl s!"b{bodyLen}")
  items := items ++ (laAbs 25 rpTohost).toArray ++ (#[addi 24 0 1, sd 24 25 0, jal 0 0].map Item.w)
  return assemble rpBase items.toList

end LIFTRV64Sail.Programs
