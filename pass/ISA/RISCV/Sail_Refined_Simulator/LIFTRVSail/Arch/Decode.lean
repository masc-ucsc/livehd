/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# LIFT route 1, `Arch`: the decoder

`ext_decode` is Sail's `ext_decode` (its `encdec_backwards`) for this configuration, written as one
`match` on the opcode and then on the funct fields. Sail's decoder tries 68 patterns in a row
(`InstsEnd.lean`); its order matters only where patterns overlap, and in this configuration they
overlap only in the FENCE group (FENCE, FENCE.TSO, then FENCE_RESERVED). The decoder lemma of
milestone M2.4 (`decode32_sail`) states that the two agree on all 2^32 words; `lift_lockstep
decode` compares them on a sweep of words.

Facts of this configuration the decoder uses:
- every 5-bit register field is a register (the E base is off);
- RV64-only patterns (`ADDIW`, `*W`, the 64-bit loads and stores, 6-bit shift amounts) are not
  decoded, so they fall through to `ILLEGAL`;
- `MUL*` need M or Zmmul, `DIV*` and `REM*` need M (both follow `misa.M`); CSR instructions need
  Zicsr and `FENCE.I` Zifencei (both on);
- `SFENCE.VMA` needs virtual memory and `LPAD` Zicfilp (both off), so those words are `ILLEGAL`.

`ext_decode_compressed` decodes only the all-zero half-word (`C_ILLEGAL`); every other compressed
instruction is `C_UNSUPPORTED` until the C extension is modelled (milestone M4).
-/
import LIFTRVSail.Arch.Csr

namespace LIFTRVSail.Arch

/-- Sail's `encdec_mul_op_backwards`. -/
def encdec_mul_op_backwards (f : BitVec 3) : mul_op :=
  match f with
  | 0b000#3 => { high := false, signed_rs1 := true, signed_rs2 := true }
  | 0b001#3 => { high := true, signed_rs1 := true, signed_rs2 := true }
  | 0b010#3 => { high := true, signed_rs1 := true, signed_rs2 := false }
  | _ => { high := true, signed_rs1 := false, signed_rs2 := false }

/-- Sail's `encdec_csrop_backwards` (0b00 is not a CSR operation; the decoder never asks). -/
def encdec_csrop_backwards (f : BitVec 2) : csrop :=
  match f with
  | 0b01#2 => .CSRRW
  | 0b10#2 => .CSRRS
  | _ => .CSRRC

/-- Sail's `ext_decode` (`encdec_backwards`) in this configuration. -/
def ext_decode (m : Machine) (w : BitVec 32) : Instr :=
  let opcode : BitVec 7 := w.extractLsb 6 0
  let rd : regidx := w.extractLsb 11 7
  let funct3 : BitVec 3 := w.extractLsb 14 12
  let rs1 : regidx := w.extractLsb 19 15
  let rs2 : regidx := w.extractLsb 24 20
  let funct7 : BitVec 7 := w.extractLsb 31 25
  let immI : BitVec 12 := w.extractLsb 31 20
  let shamt : BitVec 6 := w.extractLsb 25 20
  let mEnabled := currentlyEnabled m .Ext_M
  match opcode with
  -- UTYPE
  | 0b0110111#7 => .UTYPE (w.extractLsb 31 12) rd .LUI
  | 0b0010111#7 => .UTYPE (w.extractLsb 31 12) rd .AUIPC
  -- JAL: imm[20|10:1|11|19:12]
  | 0b1101111#7 =>
    .JAL (w.extractLsb 31 31 ++ w.extractLsb 19 12 ++ w.extractLsb 20 20 ++ w.extractLsb 30 25 ++
      w.extractLsb 24 21 ++ 0#1) rd
  -- JALR
  | 0b1100111#7 => if funct3 == 0b000#3 then .JALR immI rs1 rd else .ILLEGAL w
  -- BTYPE: imm[12|10:5] rs2 rs1 funct3 imm[4:1|11]
  | 0b1100011#7 =>
    let imm : BitVec 13 := w.extractLsb 31 31 ++ w.extractLsb 7 7 ++ w.extractLsb 30 25 ++
      w.extractLsb 11 8 ++ 0#1
    match funct3 with
    | 0b000#3 => .BTYPE imm rs2 rs1 .BEQ
    | 0b001#3 => .BTYPE imm rs2 rs1 .BNE
    | 0b100#3 => .BTYPE imm rs2 rs1 .BLT
    | 0b101#3 => .BTYPE imm rs2 rs1 .BGE
    | 0b110#3 => .BTYPE imm rs2 rs1 .BLTU
    | 0b111#3 => .BTYPE imm rs2 rs1 .BGEU
    | _ => .ILLEGAL w
  -- ITYPE and the immediate shifts (shamt[5] must be 0 in RV32)
  | 0b0010011#7 =>
    match funct3 with
    | 0b000#3 => .ITYPE immI rs1 rd .ADDI
    | 0b010#3 => .ITYPE immI rs1 rd .SLTI
    | 0b011#3 => .ITYPE immI rs1 rd .SLTIU
    | 0b111#3 => .ITYPE immI rs1 rd .ANDI
    | 0b110#3 => .ITYPE immI rs1 rd .ORI
    | 0b100#3 => .ITYPE immI rs1 rd .XORI
    | 0b001#3 =>
      if w.extractLsb 31 26 == 0b000000#6 && access shamt 5 == 0#1 then .SHIFTIOP shamt rs1 rd .SLLI
      else .ILLEGAL w
    | _ =>
      if w.extractLsb 31 26 == 0b000000#6 && access shamt 5 == 0#1 then .SHIFTIOP shamt rs1 rd .SRLI
      else if w.extractLsb 31 26 == 0b010000#6 && access shamt 5 == 0#1 then .SHIFTIOP shamt rs1 rd .SRAI
      else .ILLEGAL w
  -- RTYPE, and M (funct7 = 0000001)
  | 0b0110011#7 =>
    if funct7 == 0b0000000#7 then
      match funct3 with
      | 0b000#3 => .RTYPE rs2 rs1 rd .ADD
      | 0b001#3 => .RTYPE rs2 rs1 rd .SLL
      | 0b010#3 => .RTYPE rs2 rs1 rd .SLT
      | 0b011#3 => .RTYPE rs2 rs1 rd .SLTU
      | 0b100#3 => .RTYPE rs2 rs1 rd .XOR
      | 0b101#3 => .RTYPE rs2 rs1 rd .SRL
      | 0b110#3 => .RTYPE rs2 rs1 rd .OR
      | _ => .RTYPE rs2 rs1 rd .AND
    else if funct7 == 0b0100000#7 then
      if funct3 == 0b000#3 then .RTYPE rs2 rs1 rd .SUB
      else if funct3 == 0b101#3 then .RTYPE rs2 rs1 rd .SRA
      else .ILLEGAL w
    else if funct7 == 0b0000001#7 then
      if funct3.extractLsb 2 2 == 0#1 then
        -- MUL, MULH, MULHSU, MULHU: Sail asks `currentlyEnabled M || currentlyEnabled Zmmul`
        if mEnabled || currentlyEnabled m .Ext_Zmmul then .MUL rs2 rs1 rd (encdec_mul_op_backwards funct3)
        else .ILLEGAL w
      else if funct3.extractLsb 1 1 == 0#1 then
        if mEnabled then .DIV rs2 rs1 rd (funct3.extractLsb 0 0 == 1#1) else .ILLEGAL w
      else
        if mEnabled then .REM rs2 rs1 rd (funct3.extractLsb 0 0 == 1#1) else .ILLEGAL w
    else .ILLEGAL w
  -- LOAD: funct3 = [unsigned][width]; LWU and the 8-byte loads are RV64
  | 0b0000011#7 =>
    match funct3 with
    | 0b000#3 => .LOAD immI rs1 rd false 1
    | 0b001#3 => .LOAD immI rs1 rd false 2
    | 0b010#3 => .LOAD immI rs1 rd false 4
    | 0b100#3 => .LOAD immI rs1 rd true 1
    | 0b101#3 => .LOAD immI rs1 rd true 2
    | _ => .ILLEGAL w
  -- STORE: imm[11:5] rs2 rs1 funct3 imm[4:0]; SD is RV64
  | 0b0100011#7 =>
    let imm : BitVec 12 := w.extractLsb 31 25 ++ w.extractLsb 11 7
    match funct3 with
    | 0b000#3 => .STORE imm rs2 rs1 1
    | 0b001#3 => .STORE imm rs2 rs1 2
    | 0b010#3 => .STORE imm rs2 rs1 4
    | _ => .ILLEGAL w
  -- MISC-MEM: FENCE, FENCE.TSO, FENCE_RESERVED (funct3 0); FENCEI_RESERVED, FENCE.I (funct3 1)
  | 0b0001111#7 =>
    let fm : BitVec 4 := w.extractLsb 31 28
    if funct3 == 0b000#3 then
      if fm == 0x0#4 && w.extractLsb 19 0 == 0x0000F#20 then .FENCE (w.extractLsb 27 24) (w.extractLsb 23 20)
      else if w == 0x8330000F#32 then .FENCE_TSO
      else if (fm != 0b0000#4 && fm != 0b1000#4) || (rs1 != 0#5 || rd != 0#5) then
        .FENCE_RESERVED fm (w.extractLsb 27 24) (w.extractLsb 23 20) rs1 rd
      else .ILLEGAL w
    else if funct3 == 0b001#3 then
      if immI != 0#12 || (rs1 != 0#5 || rd != 0#5) then .FENCEI_RESERVED immI rs1 rd
      else if currentlyEnabled m .Ext_Zifencei then .FENCEI
      else .ILLEGAL w
    else .ILLEGAL w
  -- SYSTEM: the fixed words, then the CSR instructions
  | 0b1110011#7 =>
    if w == 0x00000073#32 then .ECALL
    else if w == 0x30200073#32 then .MRET
    else if w == 0x10200073#32 then .SRET
    else if w == 0x00100073#32 then .EBREAK
    else if w == 0x10500073#32 then .WFI
    else if funct3.extractLsb 1 0 == 0b00#2 then .ILLEGAL w
    else if !currentlyEnabled m .Ext_Zicsr then .ILLEGAL w
    else if funct3.extractLsb 2 2 == 0#1 then
      .CSRReg immI rs1 rd (encdec_csrop_backwards (funct3.extractLsb 1 0))
    else .CSRImm immI rs1 rd (encdec_csrop_backwards (funct3.extractLsb 1 0))
  | _ => .ILLEGAL w

/-- Sail's `isRVC`: a half-word whose low two bits are not 0b11 starts a compressed instruction. -/
def isRVC (h : BitVec 16) : Bool := !(h.extractLsb 1 0 == 0b11#2)

/-- Sail's `ext_decode_compressed`, for the all-zero half-word only (Sail decodes it to
`C_ILLEGAL`); every other compressed half-word is `C_UNSUPPORTED`. -/
def ext_decode_compressed (h : BitVec 16) : Instr :=
  if h == 0x0000#16 then .C_ILLEGAL h else .C_UNSUPPORTED h

end LIFTRVSail.Arch
