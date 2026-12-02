/-
# A few RV32I encoders, for test programs assembled at test time

No firmware lives in this repository: a test program is a list of instructions written here and
encoded by these functions (the RISC-V unprivileged ISA's R, I, S, B, U and J formats). Immediates
are two's complement and are taken modulo their field width; a branch or jump offset is in bytes.
The words are little-endian bytes in `toBytes`.
-/

namespace LIFTRVSail.Asm

/-- `v` modulo `2^w`, as a natural number (two's complement for a negative `v`). -/
def bits (v : Int) (w : Nat) : Nat := (v % (2 ^ w : Nat)).toNat

/-- bits `hi..lo` of `v` (two's complement), shifted down to bit 0 -/
def field (v : Int) (hi lo : Nat) : Nat := (bits v (hi + 1)) >>> lo

def rType (f7 rs2 rs1 f3 rd op : Nat) : UInt32 :=
  .ofNat (f7 <<< 25 ||| rs2 <<< 20 ||| rs1 <<< 15 ||| f3 <<< 12 ||| rd <<< 7 ||| op)
def iType (imm : Int) (rs1 f3 rd op : Nat) : UInt32 :=
  .ofNat (bits imm 12 <<< 20 ||| rs1 <<< 15 ||| f3 <<< 12 ||| rd <<< 7 ||| op)
def sType (imm : Int) (rs2 rs1 f3 op : Nat) : UInt32 :=
  .ofNat (field imm 11 5 <<< 25 ||| rs2 <<< 20 ||| rs1 <<< 15 ||| f3 <<< 12 ||| field imm 4 0 <<< 7 ||| op)
def bType (off : Int) (rs2 rs1 f3 : Nat) : UInt32 :=
  .ofNat (field off 12 12 <<< 31 ||| field off 10 5 <<< 25 ||| rs2 <<< 20 ||| rs1 <<< 15 |||
    f3 <<< 12 ||| field off 4 1 <<< 8 ||| field off 11 11 <<< 7 ||| 0x63)
def uType (imm20 : Nat) (rd op : Nat) : UInt32 := .ofNat ((imm20 % 2 ^ 20) <<< 12 ||| rd <<< 7 ||| op)
def jType (off : Int) (rd : Nat) : UInt32 :=
  .ofNat (field off 20 20 <<< 31 ||| field off 10 1 <<< 21 ||| field off 11 11 <<< 20 |||
    field off 19 12 <<< 12 ||| rd <<< 7 ||| 0x6f)

def addi (rd rs1 : Nat) (imm : Int) : UInt32 := iType imm rs1 0 rd 0x13
def add (rd rs1 rs2 : Nat) : UInt32 := rType 0 rs2 rs1 0 rd 0x33
def sub (rd rs1 rs2 : Nat) : UInt32 := rType 0x20 rs2 rs1 0 rd 0x33
def lw (rd rs1 : Nat) (imm : Int) : UInt32 := iType imm rs1 2 rd 0x03
def sw (rs2 rs1 : Nat) (imm : Int) : UInt32 := sType imm rs2 rs1 2 0x23
def beq (rs1 rs2 : Nat) (off : Int) : UInt32 := bType off rs2 rs1 0
def bne (rs1 rs2 : Nat) (off : Int) : UInt32 := bType off rs2 rs1 1
def lui (rd imm20 : Nat) : UInt32 := uType imm20 rd 0x37
def jal (rd : Nat) (off : Int) : UInt32 := jType off rd

/-- The words as little-endian bytes. -/
def toBytes (ws : List UInt32) : ByteArray :=
  ⟨(ws.flatMap fun (w : UInt32) => [w.toUInt8, (w >>> 8).toUInt8, (w >>> 16).toUInt8, (w >>> 24).toUInt8]).toArray⟩

-- register numbers of the ABI names used by the test programs
def t0 : Nat := 5
def t1 : Nat := 6
def a0 : Nat := 10
def a1 : Nat := 11
def a2 : Nat := 12
def a3 : Nat := 13

end LIFTRVSail.Asm
