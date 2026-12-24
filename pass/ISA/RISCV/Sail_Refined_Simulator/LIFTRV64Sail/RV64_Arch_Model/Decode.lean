/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# LIFT route 1 on RV64 (G5c), `RV64_Arch_Model`: the decoder

Route 1's RV32 decoder (`LIFTRV32Sail/RV32_Arch_Model/Decode.lean`) at RV64: the RV64 patterns of Sail's `encdec` and
`encdec_compressed` decode (6-bit shift amounts, `ADDIW`, the `*W` operations, `LD`, `LWU`, `SD`, `C.LD`, `C.SD`,
`C.ADDIW`, `C.SUBW`, `C.ADDW`, `C.LDSP`, `C.SDSP`; `C.JAL` is RV32 only, its encoding is `C.ADDIW`), and A's: the AMOs
(word and doubleword; `AMOCAS` needs Zacas and the byte and half-word forms Zabha, both off) and LR/SC, each when
`misa.A` is set (Sail's `currentlyEnabled Ext_Zaamo`, `Ext_Zalrsc`). Proved equal to Sail's decoder for every word
(`Sail_Bridge/Decode.lean`, `ext_decode_eq`, `ext_decode_compressed_eq`); `lift_decode64` (`Sail_Oracle/Decode.lean`,
`tests/rv64_decode_test.sh`) also compares the two on 3.6 million decodes.

Facts of this configuration the decoder uses: every 5-bit register field is a register (the E base is off);
`MUL*` need M or Zmmul, `DIV*` and `REM*` need M (both follow `misa.M`); CSR instructions need Zicsr and `FENCE.I`
Zifencei (both on); `SFENCE.VMA` decodes when virtual memory is supported (Sv39, which follows misa.S: Sail's
`virtual_memory_supported() | not(sfence_vma_illegal_if_svbare_only)`, the second false here); `LPAD` needs
Zicfilp (off), so its words are `ILLEGAL`. The compressed
decoder is Sail's with Zca on; `run_hart_active` executes its result only when Zca is on (`misa.C`), as Sail does.
-/
import LIFTRV64Sail.RV64_Arch_Model.Csr

namespace LIFTRV64Sail.RV64_Arch_Model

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
  -- ITYPE and the immediate shifts (6-bit shift amounts in RV64)
  | 0b0010011#7 =>
    match funct3 with
    | 0b000#3 => .ITYPE immI rs1 rd .ADDI
    | 0b010#3 => .ITYPE immI rs1 rd .SLTI
    | 0b011#3 => .ITYPE immI rs1 rd .SLTIU
    | 0b111#3 => .ITYPE immI rs1 rd .ANDI
    | 0b110#3 => .ITYPE immI rs1 rd .ORI
    | 0b100#3 => .ITYPE immI rs1 rd .XORI
    | 0b001#3 =>
      if w.extractLsb 31 26 == 0b000000#6 then .SHIFTIOP shamt rs1 rd .SLLI
      else .ILLEGAL w
    | _ =>
      if w.extractLsb 31 26 == 0b000000#6 then .SHIFTIOP shamt rs1 rd .SRLI
      else if w.extractLsb 31 26 == 0b010000#6 then .SHIFTIOP shamt rs1 rd .SRAI
      else .ILLEGAL w
  -- OP-IMM-32: ADDIW and the word shifts (5-bit shift amounts)
  | 0b0011011#7 =>
    match funct3 with
    | 0b000#3 => .ADDIW immI rs1 rd
    | 0b001#3 => if funct7 == 0b0000000#7 then .SHIFTIWOP (w.extractLsb 24 20) rs1 rd .SLLIW else .ILLEGAL w
    | 0b101#3 =>
      if funct7 == 0b0000000#7 then .SHIFTIWOP (w.extractLsb 24 20) rs1 rd .SRLIW
      else if funct7 == 0b0100000#7 then .SHIFTIWOP (w.extractLsb 24 20) rs1 rd .SRAIW
      else .ILLEGAL w
    | _ => .ILLEGAL w
  -- OP-32: the word operations, and M's word forms (funct7 = 0000001)
  | 0b0111011#7 =>
    if funct7 == 0b0000000#7 then
      match funct3 with
      | 0b000#3 => .RTYPEW rs2 rs1 rd .ADDW
      | 0b001#3 => .RTYPEW rs2 rs1 rd .SLLW
      | 0b101#3 => .RTYPEW rs2 rs1 rd .SRLW
      | _ => .ILLEGAL w
    else if funct7 == 0b0100000#7 then
      if funct3 == 0b000#3 then .RTYPEW rs2 rs1 rd .SUBW
      else if funct3 == 0b101#3 then .RTYPEW rs2 rs1 rd .SRAW
      else .ILLEGAL w
    else if funct7 == 0b0000001#7 then
      match funct3 with
      | 0b000#3 => if mEnabled || currentlyEnabled m .Ext_Zmmul then .MULW rs2 rs1 rd else .ILLEGAL w
      | 0b100#3 => if mEnabled then .DIVW rs2 rs1 rd false else .ILLEGAL w
      | 0b101#3 => if mEnabled then .DIVW rs2 rs1 rd true else .ILLEGAL w
      | 0b110#3 => if mEnabled then .REMW rs2 rs1 rd false else .ILLEGAL w
      | 0b111#3 => if mEnabled then .REMW rs2 rs1 rd true else .ILLEGAL w
      | _ => .ILLEGAL w
    else .ILLEGAL w
  -- AMO: the AMOs, LR and SC (word and doubleword), when A is on
  | 0b0101111#7 =>
    let funct5 : BitVec 5 := w.extractLsb 31 27
    let aq := w.extractLsb 26 26 == 1#1
    let rl := w.extractLsb 25 25 == 1#1
    let width : Nat := if funct3 == 0b010#3 then 4 else if funct3 == 0b011#3 then 8 else 0
    if width == 0 then .ILLEGAL w
    else if funct5 == 0b00010#5 then
      if rs2 == 0#5 && currentlyEnabled m .Ext_Zalrsc then .LOADRES aq rl rs1 width rd else .ILLEGAL w
    else if funct5 == 0b00011#5 then
      if currentlyEnabled m .Ext_Zalrsc then .STORECON aq rl rs2 rs1 width rd else .ILLEGAL w
    else if !currentlyEnabled m .Ext_Zaamo then .ILLEGAL w
    else
      match funct5 with
      | 0b00001#5 => .AMO .AMOSWAP aq rl rs2 rs1 width rd
      | 0b00000#5 => .AMO .AMOADD aq rl rs2 rs1 width rd
      | 0b00100#5 => .AMO .AMOXOR aq rl rs2 rs1 width rd
      | 0b01100#5 => .AMO .AMOAND aq rl rs2 rs1 width rd
      | 0b01000#5 => .AMO .AMOOR aq rl rs2 rs1 width rd
      | 0b10000#5 => .AMO .AMOMIN aq rl rs2 rs1 width rd
      | 0b10100#5 => .AMO .AMOMAX aq rl rs2 rs1 width rd
      | 0b11000#5 => .AMO .AMOMINU aq rl rs2 rs1 width rd
      | 0b11100#5 => .AMO .AMOMAXU aq rl rs2 rs1 width rd
      | _ => .ILLEGAL w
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
  -- LOAD: funct3 = [unsigned][width]; no unsigned 8-byte load
  | 0b0000011#7 =>
    match funct3 with
    | 0b000#3 => .LOAD immI rs1 rd false 1
    | 0b001#3 => .LOAD immI rs1 rd false 2
    | 0b010#3 => .LOAD immI rs1 rd false 4
    | 0b011#3 => .LOAD immI rs1 rd false 8
    | 0b100#3 => .LOAD immI rs1 rd true 1
    | 0b101#3 => .LOAD immI rs1 rd true 2
    | 0b110#3 => .LOAD immI rs1 rd true 4
    | _ => .ILLEGAL w
  -- STORE: imm[11:5] rs2 rs1 funct3 imm[4:0]
  | 0b0100011#7 =>
    let imm : BitVec 12 := w.extractLsb 31 25 ++ w.extractLsb 11 7
    match funct3 with
    | 0b000#3 => .STORE imm rs2 rs1 1
    | 0b001#3 => .STORE imm rs2 rs1 2
    | 0b010#3 => .STORE imm rs2 rs1 4
    | 0b011#3 => .STORE imm rs2 rs1 8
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
    else if funct7 == 0b0001001#7 && funct3 == 0b000#3 && rd == 0#5 then
      (if virtual_memory_supported m then .SFENCE_VMA rs1 rs2 else .ILLEGAL w)
    else if funct3.extractLsb 1 0 == 0b00#2 then .ILLEGAL w
    else if !currentlyEnabled m .Ext_Zicsr then .ILLEGAL w
    else if funct3.extractLsb 2 2 == 0#1 then
      .CSRReg immI rs1 rd (encdec_csrop_backwards (funct3.extractLsb 1 0))
    else .CSRImm immI rs1 rd (encdec_csrop_backwards (funct3.extractLsb 1 0))
  | _ => .ILLEGAL w

/-- Sail's `isRVC`: a half-word whose low two bits are not 0b11 starts a compressed instruction. -/
def isRVC (h : BitVec 16) : Bool := !(h.extractLsb 1 0 == 0b11#2)

/-- Sail's `ext_decode_compressed` (`encdec_compressed_backwards`) with Zca on: the RV64 C
instructions of this configuration, `C_ILLEGAL h` for every other parcel. `rd`/`rs1` is bits 11..7,
`rs2` bits 6..2; the compressed registers (`cregidx`) are bits 9..7 and 4..2. -/
def ext_decode_compressed (h : BitVec 16) : Instr :=
  let op : BitVec 2 := h.extractLsb 1 0
  let funct3 : BitVec 3 := h.extractLsb 15 13
  let rd : regidx := h.extractLsb 11 7
  let rs2 : regidx := h.extractLsb 6 2
  let rc1 : cregidx := h.extractLsb 9 7
  let rc2 : cregidx := h.extractLsb 4 2
  let b12 : BitVec 1 := h.extractLsb 12 12
  -- the 6-bit immediate of C.NOP, C.ADDI, C.LI, C.LUI, C.ANDI and the shift amounts: imm[5] imm[4:0]
  let imm6 : BitVec 6 := b12 ++ h.extractLsb 6 2
  -- C.JAL and C.J: imm[11|4|9:8|10|6|7|3:1|5] as Sail assembles it
  let jimm : BitVec 11 := h.extractLsb 12 12 ++ (h.extractLsb 8 8 ++ (h.extractLsb 10 9 ++
    (h.extractLsb 6 6 ++ (h.extractLsb 7 7 ++ (h.extractLsb 2 2 ++ (h.extractLsb 11 11 ++ h.extractLsb 5 3))))))
  -- C.BEQZ and C.BNEZ: imm[8|4:3] … imm[7:6|2:1|5]
  let bimm : BitVec 8 := h.extractLsb 12 12 ++ (h.extractLsb 6 5 ++ (h.extractLsb 2 2 ++
    (h.extractLsb 11 10 ++ h.extractLsb 4 3)))
  -- C.LW and C.SW: uimm[5:3] … uimm[2|6]
  let wimm : BitVec 5 := h.extractLsb 5 5 ++ (h.extractLsb 12 10 ++ h.extractLsb 6 6)
  match op with
  | 0b00#2 =>
    match funct3 with
    | 0b000#3 =>
      let nz : BitVec 8 := h.extractLsb 10 7 ++ (h.extractLsb 12 11 ++ (h.extractLsb 5 5 ++ h.extractLsb 6 6))
      if nz != 0b00000000#8 then .C_ADDI4SPN rc2 nz else .C_ILLEGAL h
    | 0b010#3 => .C_LW wimm rc1 rc2
    | 0b011#3 => .C_LD (h.extractLsb 6 5 ++ h.extractLsb 12 10) rc1 rc2
    | 0b110#3 => .C_SW wimm rc1 rc2
    | 0b111#3 => .C_SD (h.extractLsb 6 5 ++ h.extractLsb 12 10) rc1 rc2
    | _ => .C_ILLEGAL h
  | 0b01#2 =>
    match funct3 with
    | 0b000#3 => if rd == 0b00000#5 then .C_NOP imm6 else .C_ADDI imm6 rd
    | 0b001#3 => if rd != 0b00000#5 then .C_ADDIW imm6 rd else .C_ILLEGAL h
    | 0b010#3 => .C_LI imm6 rd
    | 0b011#3 =>
      let nzi : BitVec 6 := h.extractLsb 12 12 ++ (h.extractLsb 4 3 ++ (h.extractLsb 5 5 ++
        (h.extractLsb 2 2 ++ h.extractLsb 6 6)))
      if rd == 0b00010#5 then (if nzi != 0b000000#6 then .C_ADDI16SP nzi else .C_ILLEGAL h)
      else if imm6 != 0b000000#6 then .C_LUI imm6 rd
      else .C_ILLEGAL h
    | 0b100#3 =>
      match h.extractLsb 11 10 with
      | 0b00#2 => .C_SRLI imm6 rc1
      | 0b01#2 => .C_SRAI imm6 rc1
      | 0b10#2 => .C_ANDI imm6 rc1
      | _ =>
        if b12 == 0#1 then
          match h.extractLsb 6 5 with
          | 0b00#2 => .C_SUB rc1 rc2
          | 0b01#2 => .C_XOR rc1 rc2
          | 0b10#2 => .C_OR rc1 rc2
          | _ => .C_AND rc1 rc2
        else
          match h.extractLsb 6 5 with
          | 0b00#2 => .C_SUBW rc1 rc2
          | 0b01#2 => .C_ADDW rc1 rc2
          | _ => .C_ILLEGAL h
    | 0b101#3 => .C_J jimm
    | 0b110#3 => .C_BEQZ bimm rc1
    | _ => .C_BNEZ bimm rc1
  | 0b10#2 =>
    match funct3 with
    | 0b000#3 => .C_SLLI imm6 rd
    | 0b010#3 =>
      if rd != 0b00000#5 then .C_LWSP (h.extractLsb 3 2 ++ (h.extractLsb 12 12 ++ h.extractLsb 6 4)) rd
      else .C_ILLEGAL h
    | 0b011#3 =>
      if rd != 0b00000#5 then .C_LDSP (h.extractLsb 4 2 ++ (h.extractLsb 12 12 ++ h.extractLsb 6 5)) rd
      else .C_ILLEGAL h
    | 0b100#3 =>
      if b12 == 0#1 then
        if rs2 == 0b00000#5 then (if rd != 0b00000#5 then .C_JR rd else .C_ILLEGAL h)
        else .C_MV rd rs2
      else
        if rs2 == 0b00000#5 then (if rd == 0b00000#5 then .C_EBREAK else .C_JALR rd)
        else .C_ADD rd rs2
    | 0b110#3 => .C_SWSP (h.extractLsb 8 7 ++ h.extractLsb 12 9) rs2
    | 0b111#3 => .C_SDSP (h.extractLsb 9 7 ++ h.extractLsb 12 10) rs2
    | _ => .C_ILLEGAL h
  | _ => .C_ILLEGAL h

end LIFTRV64Sail.RV64_Arch_Model
