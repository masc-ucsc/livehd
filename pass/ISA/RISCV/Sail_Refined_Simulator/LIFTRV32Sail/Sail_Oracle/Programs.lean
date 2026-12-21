/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# Test programs for `lift_lockstep`: directed self-tests and random programs

No firmware lives in this repository. Every program here is assembled in Lean, with the encoders of
`Asm.lean`, when the test runs.

- `selftests`: small directed programs at 0x80000000, HTIF `tohost` at 0x80001000. Each ends by
  writing `tohost` (exit code 0 when its own checks pass). Together they reach what riscv-tests
  rarely reach: the timer and software interrupts through the CLINT, vectored `mtvec`, User mode
  (entered by `MRET` while `mstatus.MPP` has its reset value 0b00), the counters and
  `mcountinhibit`, `misa` writes, `tselect`, `mstatus.FS`/`SD`, the HTIF console, the HTIF
  window's lower edge, and (`compressed`, milestone M4: C) every RV32 compressed instruction.
- `randomProgram seed`: a prologue (trap handler, base registers, random register values), a body
  of random instructions, and an epilogue that writes `tohost`. The body mixes RV32I and M
  arithmetic, loads and stores into a RAM window, CLINT accesses, accesses to unmapped addresses,
  forward branches and jumps, CSR instructions (accessible, read-only and inaccessible CSRs),
  ECALL, EBREAK, WFI, FENCE, FENCE.I, MRET (to the next instruction), and words of unused or
  partly random encodings. The handler skips the trapping instruction (mepc + 4), so every trap
  is followed by more of the body. Each seed gives one program; the generator is a fixed
  SplitMix64.

The body never writes the reserved registers x26 to x31 (the base registers and the handler's
scratch), never jumps backwards, never writes `mtvec`, writes `mepc` only just before an MRET to
the next item, never branches into the middle of an item of several words, and makes loads only
from the RAM window, the CLINT and unmapped addresses. Sail's memory map fails on a byte that was
never written; these rules keep the programs inside the bytes Sail has.
-/
import LIFTRV32Sail.Sail_Oracle.Asm
import Std.Data.HashMap

namespace LIFTRV32Sail.Programs

open LIFTRV32Sail.Asm

/-! ## A two-pass assembler with labels -/

/-- One item of a program: a word, a label, or a word computed from the label addresses and its
own address. -/
inductive Item where
  | w (x : UInt32)
  | lbl (name : String)
  | rel (f : (String → Int) → Int → UInt32)

/-- The program's bytes at `base`. -/
def assemble (base : Nat) (items : List Item) : ByteArray := Id.run do
  let mut labels : Std.HashMap String Int := {}
  let mut pc : Int := base
  for it in items do
    match it with
    | .lbl n => labels := labels.insert n pc
    | _ => pc := pc + 4
  let L : String → Int := fun n => labels.getD n 0
  let mut ws : List UInt32 := []
  pc := base
  for it in items do
    match it with
    | .lbl _ => pure ()
    | .w x => ws := x :: ws; pc := pc + 4
    | .rel f => ws := f L pc :: ws; pc := pc + 4
  return toBytes ws.reverse

def W (x : UInt32) : Item := .w x
def lbl (n : String) : Item := .lbl n
/-- A branch to a label (`mk` takes the byte offset). -/
def br (mk : Int → UInt32) (l : String) : Item := .rel fun L pc => mk (L l - pc)
/-- `jal x0, label`. -/
def j (l : String) : Item := br (jal 0) l
/-- `rd := v` (two words). -/
def li (rd : Nat) (v : Int) : List Item :=
  let u := (v % 2 ^ 32).toNat
  [W (lui rd (hi20 u)), W (addi rd rd (lo12 u))]
/-- `rd := address of label` (two words). -/
def la (rd : Nat) (l : String) : List Item :=
  [.rel fun L _ => lui rd (hi20 (L l).toNat), .rel fun L _ => addi rd rd (lo12 (L l).toNat)]
def csrr (rd csr : Nat) : UInt32 := csrrs rd csr 0
def csrw (csr rs : Nat) : UInt32 := csrrw 0 csr rs
def nop : UInt32 := addi 0 0 0

-- registers
def gp : Nat := 3
def t2 : Nat := 7
def s1 : Nat := 9
def a4 : Nat := 14
def s2 : Nat := 18
def s3 : Nat := 19
def t3 : Nat := 28
def t4 : Nat := 29

/-- The self-tests' `tohost`. -/
def tohostAt : Nat := 0x80001000

/-- `pass` (exit code 0) and `fail` (exit code = test number in gp) blocks. -/
def passFail : List Item :=
  [lbl "pass", W (lui t0 (hi20 tohostAt)), W (addi t1 0 1), W (sw t1 t0 0), W (sw 0 t0 4), W (jal 0 0),
   lbl "fail", W (lui t0 (hi20 tohostAt)), W (slli t1 gp 1), W (ori t1 t1 1), W (sw t1 t0 0),
   W (sw 0 t0 4), W (jal 0 0)]

/-- `bne a, b, fail` after `t2 := v`. -/
def expect (a : Nat) (v : Int) : List Item := li t2 v ++ [br (bne a t2) "fail"]

/-! ## The self-tests -/

/-- `lift_oracle`'s self-test: 5 + 7 compared with `want`; exit code 0 when equal, else 1. -/
def addProgram (want : Int) : ByteArray :=
  toBytes [
    addi a0 0 5, addi a1 0 7, add a2 a0 a1, addi a3 0 want,
    bne a2 a3 24,
    lui t0 0x80001, addi t1 0 1, sw t1 t0 0, sw 0 t0 4,
    jal 0 0,
    lui t0 0x80001, addi t1 0 3, sw t1 t0 0, sw 0 t0 4,
    jal 0 0]

/-- The handler of `traps`: s1 := mcause, s2 := mtval, mepc += 4. -/
def skipHandler : List Item :=
  [lbl "handler", W (csrr s1 0x342), W (csrr s2 0x343), W (csrr t3 0x341), W (addi t3 t3 4),
   W (csrw 0x341 t3), W mret]

/-- Synchronous traps: ECALL, EBREAK, an illegal word, misaligned and faulting loads and stores, a
CLINT half-word load, CSRs that are not accessible or read-only, the all-zero (compressed)
illegal instruction, a jump to a 2-aligned address with C off, M with `misa.M` off, and SRET. -/
def traps : ByteArray := assemble 0x80000000 <|
  la t0 "handler" ++ [W (csrw 0x305 t0)] ++
  li gp 2 ++ [W ecall] ++ expect s1 11 ++
  li gp 3 ++ [lbl "ebreak", W ebreak] ++ expect s1 3 ++ la a0 "ebreak" ++ [br (bne s2 a0) "fail"] ++
  li gp 4 ++ [W 0xFFFFFFFF] ++ expect s1 2 ++ expect s2 (-1) ++
  li gp 5 ++ [W (lui a0 0x80002), W (lw a1 a0 1)] ++ expect s1 4 ++ expect s2 0x80002001 ++
  li gp 6 ++ [W (lui a0 0x10000), W (lw a1 a0 0)] ++ expect s1 5 ++
  li gp 7 ++ [W (sw a1 a0 0)] ++ expect s1 7 ++
  li gp 8 ++ [W (lui a0 0x80002), W (sh a1 a0 1)] ++ expect s1 6 ++
  li gp 9 ++ [W (lui a0 0x02000), W (lh a1 a0 0)] ++ expect s1 5 ++
  li gp 10 ++ [W (csrr a1 0x180)] ++ expect s1 2 ++
  li gp 11 ++ [W (csrw 0xF11 a1)] ++ expect s1 2 ++
  li gp 12 ++ [W 0x00000000] ++ expect s1 2 ++ expect s2 0 ++
  -- C off (misa.C := 0), then JALR to pc + 10: bit 1 set, so the jump faults (cause 0)
  li gp 13 ++ [W (csrrci 0 0x301 4), W (auipc t0 0), W (jalr 0 t0 10), W (csrrsi 0 0x301 4)] ++ expect s1 0 ++
  -- M off (misa.M := 0): MUL is illegal
  li gp 14 ++ li t0 0x1000 ++ [W (csrrc 0 0x301 t0), W (mOp 0 a0 a0 a0), W (csrrs 0 0x301 t0)] ++ expect s1 2 ++
  -- SRET without S mode is illegal
  li gp 15 ++ [W 0x10200073] ++ expect s1 2 ++
  [j "pass"] ++ skipHandler ++ passFail

/-- The machine timer: `mtimecmp := mtime + 20`, MTIE and MIE on, spin until the handler has run
(cause 0x80000007); the handler pushes `mtimecmp` far away. -/
def timer : ByteArray := assemble 0x80000000 <|
  la t0 "handler" ++ [W (csrw 0x305 t0)] ++ li gp 2 ++ li s1 0 ++
  [W (lui a0 0x0200C), W (lw a1 a0 (-8)), W (addi a1 a1 20), W (lui a2 0x02004), W (sw a1 a2 0)] ++
  li t0 0x80 ++ [W (csrrs 0 0x304 t0), W (csrrsi 0 0x300 8)] ++
  [lbl "spin", br (beq s1 0) "spin"] ++ expect s1 0x80000007 ++ [j "pass"] ++
  [lbl "handler", W (csrr s1 0x342), W (addi t4 0 (-1)), W (sw t4 a2 4), W mret] ++ passFail

/-- The software interrupt: MSIP := 1 through the CLINT, MSIE and MIE on; the handler (cause
0x80000003) clears MSIP, which then reads 0. -/
def msip : ByteArray := assemble 0x80000000 <|
  la t0 "handler" ++ [W (csrw 0x305 t0)] ++ li gp 2 ++ li s1 0 ++
  li t0 8 ++ [W (csrrs 0 0x304 t0), W (csrrsi 0 0x300 8), W (lui a0 0x02000), W (addi t1 0 1), W (sw t1 a0 0)] ++
  [lbl "spin", br (beq s1 0) "spin"] ++ expect s1 0x80000003 ++ [W (lw t1 a0 0)] ++ expect t1 0 ++ [j "pass"] ++
  [lbl "handler", W (csrr s1 0x342), W (sw 0 a0 0), W mret] ++ passFail

/-- User mode: `mstatus.MPP` is 0b00 after reset, so `MRET` enters User mode (U is not supported,
but Sail does this). In User mode ECALL has cause 8, and `cycle`, WFI and MRET trap as illegal
(mcounteren is 0). The handler checks the cause and that MPP is 0b00 (the trap came from User),
and returns to User. -/
def user : ByteArray := assemble 0x80000000 <|
  la t0 "handler" ++ [W (csrw 0x305 t0)] ++ la t0 "user" ++ [W (csrw 0x341 t0), W mret] ++
  [lbl "user"] ++ li gp 2 ++ [W ecall] ++ li gp 3 ++ [W (csrr a0 0xC00), W wfi, W mret] ++ li gp 4 ++ [j "pass"] ++
  [lbl "handler", W (csrr s1 0x342)] ++ li t2 2 ++ [br (beq gp t2) "h2"] ++ li t2 3 ++ [br (beq gp t2) "h3", j "fail"] ++
  [lbl "h2"] ++ expect s1 8 ++ [j "hret"] ++
  [lbl "h3"] ++ expect s1 2 ++
  [lbl "hret", W (csrr t0 0x300), W (srli t0 t0 11), W (andi t0 t0 3), br (bne t0 0) "fail",
   W (csrr t3 0x341), W (addi t3 t3 4), W (csrw 0x341 t3), W mret] ++ passFail

/-- Counters and CSR details: instret counts each instruction; `mcountinhibit.IR` stops it; a write
to `minstret` is not followed by its own increment; `tselect` reads back complemented;
`mstatus.FS` is writable and sets SD; `misa := 0` keeps I and clears C and M; time, cycle and WFI. -/
def counters : ByteArray := assemble 0x80000000 <|
  li gp 2 ++ [W (csrr a0 0xC02), W (csrr a1 0xC02), W (sub a2 a1 a0)] ++ expect a2 1 ++
  li gp 3 ++ li t0 4 ++ [W (csrw 0x320 t0), W (csrr a0 0xC02), W nop, W (csrr a1 0xC02), br (bne a0 a1) "fail",
    W (csrw 0x320 0)] ++
  li gp 4 ++ [W (csrw 0xB02 0), W (csrr a0 0xB02)] ++ expect a0 0 ++
  li gp 5 ++ [W (csrw 0x7A0 0), W (csrr a0 0x7A0)] ++ expect a0 (-1) ++
  li gp 6 ++ li t0 0x6000 ++ [W (csrrs 0 0x300 t0), W (csrr a0 0x300), W (srli a1 a0 31)] ++ expect a1 1 ++
    [W (csrrc 0 0x300 t0), W (csrr a0 0x300), W (srli a1 a0 31)] ++ expect a1 0 ++
  li gp 7 ++ [W (csrr s3 0x301), W (csrw 0x301 0), W (csrr a0 0x301), W (andi a1 a0 4)] ++ expect a1 0 ++
    [W (srli a1 a0 8), W (andi a1 a1 1)] ++ expect a1 1 ++ [W (csrw 0x301 s3), W (csrr a0 0x301)] ++
    [br (bne a0 s3) "fail"] ++
  li gp 8 ++ [W (csrr a0 0xC01), W wfi, W (csrr a1 0xC00), W (csrr a2 0xC81), W (csrr a3 0xB80), W fence,
    W fence_i] ++
  [j "pass"] ++ passFail

/-- HTIF: a store that ends at `tohost` falls in Sail's HTIF window and faults (cause 7), and so
does a load (cause 5); then a console command (device 1, putchar 'A'), after which HTIF resets
and `tohost` reads 0. -/
def htif : ByteArray := assemble 0x80000000 <|
  la t0 "handler" ++ [W (csrw 0x305 t0)] ++
  li gp 2 ++ [W (lui a0 (hi20 tohostAt)), W (sw 0 a0 (-4))] ++ expect s1 7 ++
  li gp 3 ++ [W (lw a1 a0 (-4))] ++ expect s1 5 ++
  li gp 4 ++ [W (addi t1 0 0x41), W (sw t1 a0 0)] ++ li t1 0x01010000 ++ [W (sw t1 a0 4), W (lw a1 a0 0)] ++
    expect a1 0 ++
  [j "pass"] ++ skipHandler ++ passFail

/-- Vectored traps: `mtvec` mode 1 is kept and a reserved mode (3) leaves the old mode; an
exception goes to the base, the machine timer interrupt to base + 4 × 7. -/
def vectored : ByteArray := assemble 0x80000000 <|
  la t0 "vtab" ++ [W (ori t0 t0 1), W (csrw 0x305 t0), W (csrr a0 0x305), W (andi a0 a0 3)] ++ li gp 2 ++ expect a0 1 ++
  li gp 3 ++ [W (csrr a1 0x305), W (ori a2 a1 3), W (csrw 0x305 a2), W (csrr a3 0x305), br (bne a3 a1) "fail"] ++
  li gp 4 ++ li s1 0 ++ [W ecall] ++ expect s1 11 ++
  li gp 5 ++ li s1 0 ++
  [W (lui a0 0x0200C), W (lw a1 a0 (-8)), W (addi a1 a1 10), W (lui a2 0x02004), W (sw a1 a2 0)] ++
  li t0 0x80 ++ [W (csrrs 0 0x304 t0), W (csrrsi 0 0x300 8)] ++
  [lbl "spin", br (beq s1 0) "spin"] ++ expect s1 0x80000007 ++ [j "pass"] ++
  [lbl "vtab", j "vsync", j "fail", j "fail", j "fail", j "fail", j "fail", j "fail", j "vtimer"] ++
  [lbl "vsync", W (csrr s1 0x342), W (csrr t3 0x341), W (addi t3 t3 4), W (csrw 0x341 t3), W mret] ++
  [lbl "vtimer", W (csrr s1 0x342), W (addi t4 0 (-1)), W (sw t4 a2 4), W mret] ++ passFail

/-- x15 and x2 (sp), for `compressed`. -/
def a5 : Nat := 15
def sp : Nat := 2

/-- The handler of `compressed`: s1 := mcause, s2 := mtval, mepc += 2 (every trap of the program is a
compressed instruction). -/
def cHandler : List Item :=
  [lbl "chandler", W (csrr s1 0x342), W (csrr s2 0x343), W (csrr t3 0x341), W (addi t3 t3 2),
   W (csrw 0x341 t3), W mret]

/-- Compressed instructions (C, milestone M4), as two 16-bit parcels per word, the low half first (the
encodings in the comments). Every RV32 C instruction of the configuration: the arithmetic (C.LI,
C.ADDI, C.SLLI, C.MV, C.ADD, C.LUI with a negative immediate, C.SRLI, C.SRAI, C.ANDI, C.SUB, C.XOR, C.OR,
C.AND, C.NOP), the stack and memory (C.ADDI16SP, C.ADDI4SPN, C.SWSP, C.LWSP, C.SW, C.LW, round trips
through RAM), the control flow (C.J, C.BEQZ and C.BNEZ taken and not, C.JAL and C.JALR with C.JR back), a
32-bit instruction at a 2-aligned pc, C.EBREAK (cause 3, `mtval` its pc) and a reserved encoding
(0x0004, illegal: cause 2, `mtval` the parcel). The handler steps over the trapping parcel. -/
def compressed : ByteArray := assemble 0x80000000 <|
  la t0 "chandler" ++ [W (csrw 0x305 t0)] ++ li sp 0x80003000 ++
  li gp 2 ++
  [W 0x15754515,  -- c.li a0, 5; c.addi a0, -3
   W 0x059245FD,  -- c.li a1, 31; c.slli a1, 4
   W 0x962A862E,  -- c.mv a2, a1; c.add a2, a0
   W 0x777D6685] ++  -- c.lui a3, 1; c.lui a4, -1
  expect a0 2 ++ expect a1 496 ++ expect a2 498 ++ expect a3 0x1000 ++ expect a4 0xFFFFF000 ++
  li gp 3 ++
  [W 0x8371577D,  -- c.li a4, -1; c.srli a4, 28
   W 0x878957C1,  -- c.li a5, -16; c.srai a5, 2
   W 0x853A9BE1,  -- c.andi a5, -8; c.mv a0, a4
   W 0x85BA8D1D,  -- c.sub a0, a5; c.mv a1, a4
   W 0x863A8DBD,  -- c.xor a1, a5; c.mv a2, a4
   W 0x86BA8E5D,  -- c.or a2, a5; c.mv a3, a4
   W 0x00018EFD] ++  -- c.and a3, a5; c.nop
  expect a4 15 ++ expect a5 (-8) ++ expect a0 23 ++ expect a1 (-9) ++ expect a2 (-1) ++ expect a3 8 ++
  li gp 4 ++
  [W 0x0028713D,  -- c.addi16sp sp, -32; c.addi4spn a0, sp, 8
   W 0xC22E459D,  -- c.li a1, 7; c.swsp a1, 4(sp)
   W 0x56ED4612,  -- c.lwsp a2, 4(sp); c.li a3, -5
   W 0x4158C154,  -- c.sw a3, 4(a0); c.lw a4, 4(a0)
   W 0x610547B2] ++  -- c.lwsp a5, 12(sp); c.addi16sp sp, 32
  expect a0 0x80002FE8 ++ expect a2 7 ++ expect a4 (-5) ++ expect a5 (-5) ++ expect sp 0x80003000 ++
  li gp 5 ++
  [W 0x45814501,  -- c.li a0, 0; c.li a1, 0
   W 0x4585A011,  -- c.j L1; c.li a1, 1 (skipped)
   W 0x4589C111,  -- L1: c.beqz a0, L2 (taken); c.li a1, 2 (skipped)
   W 0x0591E111,  -- L2: c.bnez a0, L3 (not taken); c.addi a1, 4
   W 0xE211460D,  -- L3: c.li a2, 3; c.bnez a2, L4 (taken)
   W 0x201945A5,  -- c.li a1, 9 (skipped); L4: c.jal F
   W 0xA01905A1,  -- c.addi a1, 8; c.j L5
   W 0x808205C1,  -- F: c.addi a1, 16; c.jr ra
   W 0x00000317,  -- L5: auipc t1, 0
   W 0x93020331,  -- c.addi t1, 12 (t1 := G); c.jalr t1
   W 0xA0190585,  -- c.addi a1, 1; c.j L6
   W 0x808205F9,  -- G: c.addi a1, 30; c.jr ra
   W 0x06930001,  -- L6: c.nop; addi a3, x0, 0x123 (its low half: at a 2-aligned pc)
   W 0x00011230] ++  -- (its high half); c.nop
  expect a0 0 ++ expect a1 59 ++ expect a2 3 ++ expect a3 0x123 ++
  li gp 6 ++ li s1 0 ++ [lbl "cebreak", W 0x00019002] ++  -- c.ebreak; c.nop
  expect s1 3 ++ la a0 "cebreak" ++ [br (bne s2 a0) "fail"] ++
  li gp 7 ++ li s1 0 ++ [W 0x00010004] ++  -- a reserved encoding (C.ADDI4SPN with a zero immediate); c.nop
  expect s1 2 ++ expect s2 4 ++
  [j "pass"] ++ cHandler ++ passFail

/-- The self-tests: name, program (at 0x80000000, `tohost` at 0x80001000), the expected verdict. -/
def selftests : List (String × ByteArray × String) :=
  [("add", addProgram 12, "PASS"), ("add_control", addProgram 13, "FAIL(1)"),
   ("traps", traps, "PASS"), ("timer", timer, "PASS"), ("msip", msip, "PASS"), ("user", user, "PASS"),
   ("counters", counters, "PASS"), ("htif", htif, "PASS"), ("vectored", vectored, "PASS"),
   ("compressed", compressed, "PASS")]

/-! ## Random programs -/

/-- SplitMix64. -/
structure Rng where
  s : UInt64

def Rng.next (r : Rng) : UInt64 × Rng :=
  let s := r.s + 0x9E3779B97F4A7C15
  let z := (s ^^^ (s >>> 30)) * 0xBF58476D1CE4E5B9
  let z := (z ^^^ (z >>> 27)) * 0x94D049BB133111EB
  (z ^^^ (z >>> 31), ⟨s⟩)

/-- A number below `n` (n > 0). -/
def Rng.below (r : Rng) (n : Nat) : Nat × Rng :=
  let (x, r) := r.next
  (x.toNat % n, r)

/-- The random programs' layout. -/
def rpBase : Nat := 0x80000000
def rpData : Nat := 0x8000C000      -- a 4 KiB RAM window; x30 = rpData + 2048
def rpTohost : Nat := 0x8000F000

/-- The CSRs the random programs read and write. -/
def rpCsrsRW : List Nat := [0x340, 0x342, 0x343, 0x300, 0x310, 0x304, 0x344, 0x301, 0x320, 0xB00, 0xB02,
  0xB80, 0xB82, 0x7A0]
/-- Read-only CSRs (a write traps), and CSRs the programs only read (`mepc`, `mtvec`). -/
def rpCsrsRO : List Nat := [0xC00, 0xC01, 0xC02, 0xC80, 0xC81, 0xC82, 0xF11, 0xF12, 0xF13, 0xF14, 0xF15, 0x341, 0x305]
/-- CSRs that are not accessible in this configuration. -/
def rpCsrsNA : List Nat := [0x180, 0x3A0, 0x3B0, 0x302, 0x303, 0x106, 0x306, 0x30A, 0x747, 0x001, 0x7C0, 0xFC0, 0x100]
/-- Opcodes nothing in this configuration decodes. -/
def rpUnusedOpcodes : List Nat := [0x0B, 0x2B, 0x5B, 0x7B, 0x07, 0x27, 0x43, 0x47, 0x4B, 0x4F, 0x53, 0x2F, 0x1B,
  0x3B, 0x57, 0x77]

def pick {α} [Inhabited α] (r : Rng) (xs : List α) : α × Rng :=
  let (i, r) := r.below xs.length
  (xs[i]!, r)

/-- One item of a random body: words, or a jump to the start of the item `k` ahead (its byte
offset is known only when the program is assembled). Items are the branch targets, so no branch
lands inside an item of two words. -/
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
  if k < 250 then
    let ops := [add, sub, sll, slt, sltu, xor_, srl, sra, or_, and_]
    let (op, r) := pick r ops
    return (.words [op rd rs1 rs2], r)
  else if k < 350 then
    return (.words [mOp x rd rs1 rs2], r)
  else if k < 480 then
    let (sh, r) := r.below 32
    let ops : List (Nat → Nat → UInt32) := [fun d s => addi d s imm, fun d s => slti d s imm,
      fun d s => sltiu d s imm, fun d s => xori d s imm, fun d s => ori d s imm, fun d s => andi d s imm,
      fun d s => slli d s sh, fun d s => srli d s sh, fun d s => srai d s sh]
    let (op, r) := pick r ops
    return (.words [op rd rs1], r)
  else if k < 510 then
    let (u, r) := r.below (2 ^ 20)
    return (.words [if x % 2 == 0 then lui rd u else auipc rd u], r)
  else if k < 660 then
    -- loads and stores in the RAM window (x30 = window + 2048), aligned 7 times in 8
    let (kind, r) := r.below 8
    let width := match kind with | 0 | 3 | 5 => 1 | 1 | 4 | 6 => 2 | _ => 4
    let off : Int := if x == 0 then imm else imm - imm % width
    let w := match kind with
      | 0 => lb rd 30 off | 1 => lh rd 30 off | 2 => lw rd 30 off | 3 => lbu rd 30 off | 4 => lhu rd 30 off
      | 5 => sb rs2 30 off | 6 => sh rs2 30 off | _ => sw rs2 30 off
    return (.words [w], r)
  else if k < 690 then
    -- the CLINT: msip (x27), mtimecmp (x28), mtime (x29 - 8); words, and a few faulting widths
    let (c, r) := r.below 10
    let w := match c with
      | 0 => lw rd 27 0 | 1 => sw rs2 27 0 | 2 => lw rd 28 0 | 3 => sw rs2 28 0 | 4 => sw rs2 28 4
      | 5 => lw rd 29 (-8) | 6 => lw rd 29 (-4) | 7 => sw rs2 29 (-8) | 8 => lh rd 28 0 | _ => sb rs2 27 0
    return (.words [w], r)
  else if k < 710 then
    -- an unmapped address (x26 = 0x10000000): access faults
    return (.words [if x % 2 == 0 then lw rd 26 (imm - imm % 4) else sw rs2 26 (imm - imm % 4)], r)
  else if k < 790 then
    -- forward branches by 1 to 4 items
    let (n, r) := r.below 4
    let ops : List (Int → UInt32) := [beq rs1 rs2, bne rs1 rs2, blt rs1 rs2, bge rs1 rs2, bltu rs1 rs2, bgeu rs1 rs2]
    let (mk, r) := pick r ops
    return (.fwd (n + 1) mk, r)
  else if k < 810 then
    let (n, r) := r.below 4
    return (.fwd (n + 1) (jal rd), r)
  else if k < 820 then
    -- auipc x25, 0; jalr rd, off(x25): a forward indirect jump by 1 to 4 items
    let (n, r) := r.below 4
    return (.fwdJalr (n + 1) rd, r)
  else if k < 900 then
    let (sel, r) := r.below 3
    let (csr, r) := match sel with
      | 0 => pick r rpCsrsRW
      | 1 => pick r rpCsrsRO
      | _ => pick r rpCsrsNA
    let readOnly := csr == 0x341 || csr == 0x305
    let (f3, r) := r.below 6
    let f3 := if readOnly then 2 else [1, 2, 3, 5, 6, 7][f3]!
    let src := if readOnly then 0 else rs1
    return (.words [csrOp f3 rd src csr], r)
  else if k < 910 then return (.words [ecall], r)
  else if k < 920 then return (.words [ebreak], r)
  else if k < 925 then return (.words [wfi], r)
  else if k < 935 then return (.words [if x % 2 == 0 then fence else fence_i], r)
  else if k < 940 then
    -- MRET to the next item (mepc := that item; with MPP = 0b00 it enters User mode)
    return (.words [auipc 25 0, addi 25 25 16, csrw 0x341 25, mret], r)
  else
    -- a word of an unused opcode, or a partly random OP, OP-IMM or MISC-MEM word (rd in x0..x25)
    let (bits, r) := r.below (2 ^ 25)
    let (u, r) := pick r rpUnusedOpcodes
    let (op, r) := pick r [u, 0x33, 0x13, 0x0F]
    let wd := ((bits >>> 5) <<< 12) ||| (rd <<< 7) ||| op
    return (.words [UInt32.ofNat wd], r)

/-- The random program of `seed`, with `bodyLen` body items: its bytes at `rpBase`; `tohost` is
`rpTohost`. -/
def randomProgram (seed bodyLen : Nat) : ByteArray := Id.run do
  let mut r : Rng := ⟨UInt64.ofNat seed⟩
  -- 0: jump over the handler; 1..4: the handler (x31 := mepc + 4)
  let mut ws : Array UInt32 := #[jal 0 20, csrr 31 0x341, addi 31 31 4, csrw 0x341 31, mret]
  -- mtvec := handler; MPP := 0b11 for three seeds in four (else it keeps its reset value 0b00)
  ws := ws ++ #[lui 31 0x80000, addi 31 31 4, csrw 0x305 31]
  if seed % 4 != 0 then ws := ws.push (csrw 0x300 0)
  let dataMid := rpData + 2048
  ws := ws ++ #[lui 30 (hi20 dataMid), addi 30 30 (lo12 dataMid), lui 27 0x02000, lui 28 0x02004,
    lui 29 0x0200C, lui 26 0x10000]
  for i in [1:26] do
    let (u, r1) := r.below (2 ^ 20); r := r1
    let (l, r2) := r.below 4096; r := r2
    ws := ws ++ #[lui i u, addi i i (Int.ofNat l - 2048)]
  -- mepc := the body's start, so an MRET before the first trap re-enters the body (in User mode
  -- when MPP still has its reset value)
  let mut items : Array Item := ws.map Item.w
  items := items ++ #[.rel fun L _ => lui 31 (hi20 (L "b0").toNat), .rel fun L _ => addi 31 31 (lo12 (L "b0").toNat),
    Item.w (csrw 0x341 31)]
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
  items := items ++ (#[lui 25 (hi20 rpTohost), addi 24 0 1, sw 24 25 (lo12 rpTohost), sw 0 25 (lo12 rpTohost + 4),
    jal 0 0].map Item.w)
  return assemble rpBase items.toList

end LIFTRV32Sail.Programs
