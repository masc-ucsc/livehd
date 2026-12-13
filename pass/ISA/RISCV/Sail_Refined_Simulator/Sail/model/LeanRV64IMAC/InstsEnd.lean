import LeanRV64IMAC.Flow
import LeanRV64IMAC.Prelude
import LeanRV64IMAC.Errors
import LeanRV64IMAC.Xlen
import LeanRV64IMAC.Types
import LeanRV64IMAC.VmemTypes
import LeanRV64IMAC.Regs
import LeanRV64IMAC.PcAccess
import LeanRV64IMAC.SysRegs
import LeanRV64IMAC.AddrChecks
import LeanRV64IMAC.SysExceptions
import LeanRV64IMAC.ZicfilpRegs
import LeanRV64IMAC.SysReservation
import LeanRV64IMAC.SysControl
import LeanRV64IMAC.Mem
import LeanRV64IMAC.InstRetire
import LeanRV64IMAC.VmemTlb
import LeanRV64IMAC.Vmem
import LeanRV64IMAC.VmemUtils
import LeanRV64IMAC.ZicfilpInsts
import LeanRV64IMAC.BaseInsts
import LeanRV64IMAC.ZaamoInsts
import LeanRV64IMAC.ZalrscInsts
import LeanRV64IMAC.MextInsts
import LeanRV64IMAC.ZicsrInsts

set_option maxHeartbeats 1_000_000_000
set_option maxRecDepth 1_000_000
set_option linter.unusedVariables false
set_option match.ignoreUnusedAlts true

open Sail
open ConcurrencyInterfaceV1

namespace LeanRV64IMAC.Functions

open xRET_type
open wxfunct6
open wvxfunct6
open wvvfunct6
open wvfunct6
open write_kind
open wmvxfunct6
open wmvvfunct6
open vxsgfunct6
open vxmsfunct6
open vxmfunct6
open vxmcfunct6
open vxfunct6
open vxcmpfunct6
open vvmsfunct6
open vvmfunct6
open vvmcfunct6
open vvfunct6
open vvcmpfunct6
open vregno
open vregidx
open vmlsop
open vlewidth
open visgfunct6
open virtaddr
open vimsfunct6
open vimfunct6
open vimcfunct6
open vifunct6
open vicmpfunct6
open vfwunary0
open vfunary1
open vfunary0
open vfnunary0
open vextfunct6
open uop
open sopw
open sop
open rounding_mode
open ropw
open rop
open rmvvfunct6
open rivvfunct6
open rfvvfunct6
open regno
open regidx
open read_kind
open pmpAddrMatch
open physaddr
open option
open nxsfunct6
open nxfunct6
open nvsfunct6
open nvfunct6
open nisfunct6
open nifunct6
open mvxmafunct6
open mvxfunct6
open mvvmafunct6
open mvvfunct6
open mmfunct6
open maskfunct3
open landing_pad_expectation
open iop
open instruction
open fwvvmafunct6
open fwvvfunct6
open fwvfunct6
open fwvfmafunct6
open fwvffunct6
open fwffunct6
open fvvmfunct6
open fvvmafunct6
open fvvfunct6
open fvfmfunct6
open fvfmafunct6
open fvffunct6
open fregno
open fregidx
open f_un_x_op_H
open f_un_x_op_D
open f_un_rm_xf_op_S
open f_un_rm_xf_op_H
open f_un_rm_xf_op_D
open f_un_rm_fx_op_S
open f_un_rm_fx_op_H
open f_un_rm_fx_op_D
open f_un_rm_ff_op_S
open f_un_rm_ff_op_H
open f_un_rm_ff_op_D
open f_un_op_x_S
open f_un_op_f_S
open f_un_f_op_H
open f_un_f_op_D
open f_madd_op_S
open f_madd_op_H
open f_madd_op_D
open f_bin_x_op_H
open f_bin_x_op_D
open f_bin_rm_op_S
open f_bin_rm_op_H
open f_bin_rm_op_D
open f_bin_op_x_S
open f_bin_op_f_S
open f_bin_f_op_H
open f_bin_f_op_D
open extension
open exception
open ctl_result
open csrop
open cregidx
open cfregidx
open bop
open barrier_kind
open amoop
open agtype
open WaitReason
open TrapVectorMode
open Step
open Software_Check_Code
open SWCheckCodes
open SATPMode
open Register
open Privilege
open PmpAddrMatchType
open PTW_Error
open PTE_Check
open InterruptType
open ISA_Format
open HartState
open FetchResult
open Ext_DataAddr_Check
open ExtStatus
open ExecutionResult
open ExceptionType
open Architecture
open AccessType

def encdec_forwards (arg_ : instruction) : SailM (BitVec 32) := do
  match arg_ with
  | .LPAD lpl =>
    (do
      if ((← (currentlyEnabled Ext_Zicfilp)) : Bool)
      then (pure ((lpl : (BitVec 20)) +++ (0b00000#5 +++ 0b0010111#7)))
      else
        (do
          (PreSail.assert false "Pattern match failure at unknown location" : SailM Unit)
          throw Error.Exit))
  | .UTYPE (imm, rd, op) =>
    (pure ((imm : (BitVec 20)) +++ ((encdec_reg_forwards rd) +++ (encdec_uop_forwards op))))
  | .JAL (v__10, rd) =>
    (do
      if (((Sail.BitVec.extractLsb v__10 0 0) == (0#1 : (BitVec 1))) : Bool)
      then
        (let imm_19 : (BitVec 1) := (Sail.BitVec.extractLsb v__10 20 20)
        let imm_8 : (BitVec 1) := (Sail.BitVec.extractLsb v__10 11 11)
        let imm_7_0 : (BitVec 8) := (Sail.BitVec.extractLsb v__10 19 12)
        let imm_19 : (BitVec 1) := (Sail.BitVec.extractLsb v__10 20 20)
        let imm_18_13 : (BitVec 6) := (Sail.BitVec.extractLsb v__10 10 5)
        let imm_12_9 : (BitVec 4) := (Sail.BitVec.extractLsb v__10 4 1)
        (pure ((imm_19 : (BitVec 1)) +++ ((imm_18_13 : (BitVec 6)) +++ ((imm_12_9 : (BitVec 4)) +++ ((imm_8 : (BitVec 1)) +++ ((imm_7_0 : (BitVec 8)) +++ ((encdec_reg_forwards
                        rd) +++ 0b1101111#7))))))))
      else
        (do
          (PreSail.assert false "Pattern match failure at unknown location" : SailM Unit)
          throw Error.Exit))
  | .JALR (imm, rs1, rd) =>
    (pure ((imm : (BitVec 12)) +++ ((encdec_reg_forwards rs1) +++ (0b000#3 +++ ((encdec_reg_forwards
                rd) +++ 0b1100111#7)))))
  | .BTYPE (v__12, rs2, rs1, op) =>
    (do
      if (((Sail.BitVec.extractLsb v__12 0 0) == (0#1 : (BitVec 1))) : Bool)
      then
        (let imm7_6 : (BitVec 1) := (Sail.BitVec.extractLsb v__12 12 12)
        let imm7_6 : (BitVec 1) := (Sail.BitVec.extractLsb v__12 12 12)
        let imm7_5_0 : (BitVec 6) := (Sail.BitVec.extractLsb v__12 10 5)
        let imm5_4_1 : (BitVec 4) := (Sail.BitVec.extractLsb v__12 4 1)
        let imm5_0 : (BitVec 1) := (Sail.BitVec.extractLsb v__12 11 11)
        (pure ((imm7_6 : (BitVec 1)) +++ ((imm7_5_0 : (BitVec 6)) +++ ((encdec_reg_forwards rs2) +++ ((encdec_reg_forwards
                    rs1) +++ ((encdec_bop_forwards op) +++ ((imm5_4_1 : (BitVec 4)) +++ ((imm5_0 : (BitVec 1)) +++ 0b1100011#7)))))))))
      else
        (do
          (PreSail.assert false "Pattern match failure at unknown location" : SailM Unit)
          throw Error.Exit))
  | .ITYPE (imm, rs1, rd, op) =>
    (pure ((imm : (BitVec 12)) +++ ((encdec_reg_forwards rs1) +++ ((encdec_iop_forwards op) +++ ((encdec_reg_forwards
                rd) +++ 0b0010011#7)))))
  | .SHIFTIOP (shamt, rs1, rd, .SLLI) =>
    (pure (0b000000#6 +++ ((shamt : (BitVec 6)) +++ ((encdec_reg_forwards rs1) +++ (0b001#3 +++ ((encdec_reg_forwards
                  rd) +++ 0b0010011#7))))))
  | .SHIFTIOP (shamt, rs1, rd, .SRLI) =>
    (pure (0b000000#6 +++ ((shamt : (BitVec 6)) +++ ((encdec_reg_forwards rs1) +++ (0b101#3 +++ ((encdec_reg_forwards
                  rd) +++ 0b0010011#7))))))
  | .SHIFTIOP (shamt, rs1, rd, .SRAI) =>
    (pure (0b010000#6 +++ ((shamt : (BitVec 6)) +++ ((encdec_reg_forwards rs1) +++ (0b101#3 +++ ((encdec_reg_forwards
                  rd) +++ 0b0010011#7))))))
  | .RTYPE (rs2, rs1, rd, .ADD) =>
    (pure (0b0000000#7 +++ ((encdec_reg_forwards rs2) +++ ((encdec_reg_forwards rs1) +++ (0b000#3 +++ ((encdec_reg_forwards
                  rd) +++ 0b0110011#7))))))
  | .RTYPE (rs2, rs1, rd, .SLT) =>
    (pure (0b0000000#7 +++ ((encdec_reg_forwards rs2) +++ ((encdec_reg_forwards rs1) +++ (0b010#3 +++ ((encdec_reg_forwards
                  rd) +++ 0b0110011#7))))))
  | .RTYPE (rs2, rs1, rd, .SLTU) =>
    (pure (0b0000000#7 +++ ((encdec_reg_forwards rs2) +++ ((encdec_reg_forwards rs1) +++ (0b011#3 +++ ((encdec_reg_forwards
                  rd) +++ 0b0110011#7))))))
  | .RTYPE (rs2, rs1, rd, .AND) =>
    (pure (0b0000000#7 +++ ((encdec_reg_forwards rs2) +++ ((encdec_reg_forwards rs1) +++ (0b111#3 +++ ((encdec_reg_forwards
                  rd) +++ 0b0110011#7))))))
  | .RTYPE (rs2, rs1, rd, .OR) =>
    (pure (0b0000000#7 +++ ((encdec_reg_forwards rs2) +++ ((encdec_reg_forwards rs1) +++ (0b110#3 +++ ((encdec_reg_forwards
                  rd) +++ 0b0110011#7))))))
  | .RTYPE (rs2, rs1, rd, .XOR) =>
    (pure (0b0000000#7 +++ ((encdec_reg_forwards rs2) +++ ((encdec_reg_forwards rs1) +++ (0b100#3 +++ ((encdec_reg_forwards
                  rd) +++ 0b0110011#7))))))
  | .RTYPE (rs2, rs1, rd, .SLL) =>
    (pure (0b0000000#7 +++ ((encdec_reg_forwards rs2) +++ ((encdec_reg_forwards rs1) +++ (0b001#3 +++ ((encdec_reg_forwards
                  rd) +++ 0b0110011#7))))))
  | .RTYPE (rs2, rs1, rd, .SRL) =>
    (pure (0b0000000#7 +++ ((encdec_reg_forwards rs2) +++ ((encdec_reg_forwards rs1) +++ (0b101#3 +++ ((encdec_reg_forwards
                  rd) +++ 0b0110011#7))))))
  | .RTYPE (rs2, rs1, rd, .SUB) =>
    (pure (0b0100000#7 +++ ((encdec_reg_forwards rs2) +++ ((encdec_reg_forwards rs1) +++ (0b000#3 +++ ((encdec_reg_forwards
                  rd) +++ 0b0110011#7))))))
  | .RTYPE (rs2, rs1, rd, .SRA) =>
    (pure (0b0100000#7 +++ ((encdec_reg_forwards rs2) +++ ((encdec_reg_forwards rs1) +++ (0b101#3 +++ ((encdec_reg_forwards
                  rd) +++ 0b0110011#7))))))
  | .LOAD (imm, rs1, rd, is_unsigned, width) =>
    (do
      if ((valid_load_encdec width is_unsigned) : Bool)
      then
        (pure ((imm : (BitVec 12)) +++ ((encdec_reg_forwards rs1) +++ ((bool_bits_forwards
                  is_unsigned) +++ ((width_enc_forwards width) +++ ((encdec_reg_forwards rd) +++ 0b0000011#7))))))
      else
        (do
          (PreSail.assert false "Pattern match failure at unknown location" : SailM Unit)
          throw Error.Exit))
  | .STORE (v__14, rs2, rs1, width) =>
    (let imm7 : (BitVec 7) := (Sail.BitVec.extractLsb v__14 11 5)
    let imm7 : (BitVec 7) := (Sail.BitVec.extractLsb v__14 11 5)
    let imm5 : (BitVec 5) := (Sail.BitVec.extractLsb v__14 4 0)
    (pure ((imm7 : (BitVec 7)) +++ ((encdec_reg_forwards rs2) +++ ((encdec_reg_forwards rs1) +++ (0#1 +++ ((width_enc_forwards
                  width) +++ ((imm5 : (BitVec 5)) +++ 0b0100011#7))))))))
  | .ADDIW (imm, rs1, rd) =>
    (pure ((imm : (BitVec 12)) +++ ((encdec_reg_forwards rs1) +++ (0b000#3 +++ ((encdec_reg_forwards
                rd) +++ 0b0011011#7)))))
  | .RTYPEW (rs2, rs1, rd, .ADDW) =>
    (pure (0b0000000#7 +++ ((encdec_reg_forwards rs2) +++ ((encdec_reg_forwards rs1) +++ (0b000#3 +++ ((encdec_reg_forwards
                  rd) +++ 0b0111011#7))))))
  | .RTYPEW (rs2, rs1, rd, .SUBW) =>
    (pure (0b0100000#7 +++ ((encdec_reg_forwards rs2) +++ ((encdec_reg_forwards rs1) +++ (0b000#3 +++ ((encdec_reg_forwards
                  rd) +++ 0b0111011#7))))))
  | .RTYPEW (rs2, rs1, rd, .SLLW) =>
    (pure (0b0000000#7 +++ ((encdec_reg_forwards rs2) +++ ((encdec_reg_forwards rs1) +++ (0b001#3 +++ ((encdec_reg_forwards
                  rd) +++ 0b0111011#7))))))
  | .RTYPEW (rs2, rs1, rd, .SRLW) =>
    (pure (0b0000000#7 +++ ((encdec_reg_forwards rs2) +++ ((encdec_reg_forwards rs1) +++ (0b101#3 +++ ((encdec_reg_forwards
                  rd) +++ 0b0111011#7))))))
  | .RTYPEW (rs2, rs1, rd, .SRAW) =>
    (pure (0b0100000#7 +++ ((encdec_reg_forwards rs2) +++ ((encdec_reg_forwards rs1) +++ (0b101#3 +++ ((encdec_reg_forwards
                  rd) +++ 0b0111011#7))))))
  | .SHIFTIWOP (shamt, rs1, rd, .SLLIW) =>
    (pure (0b0000000#7 +++ ((shamt : (BitVec 5)) +++ ((encdec_reg_forwards rs1) +++ (0b001#3 +++ ((encdec_reg_forwards
                  rd) +++ 0b0011011#7))))))
  | .SHIFTIWOP (shamt, rs1, rd, .SRLIW) =>
    (pure (0b0000000#7 +++ ((shamt : (BitVec 5)) +++ ((encdec_reg_forwards rs1) +++ (0b101#3 +++ ((encdec_reg_forwards
                  rd) +++ 0b0011011#7))))))
  | .SHIFTIWOP (shamt, rs1, rd, .SRAIW) =>
    (pure (0b0100000#7 +++ ((shamt : (BitVec 5)) +++ ((encdec_reg_forwards rs1) +++ (0b101#3 +++ ((encdec_reg_forwards
                  rd) +++ 0b0011011#7))))))
  | .FENCE (pred, succ) =>
    (pure (0b0000#4 +++ ((pred : (BitVec 4)) +++ ((succ : (BitVec 4)) +++ (0b00000#5 +++ (0b000#3 +++ (0b00000#5 +++ 0b0001111#7)))))))
  | .FENCE_TSO () =>
    (pure (0b1000#4 +++ (0b0011#4 +++ (0b0011#4 +++ (0b00000#5 +++ (0b000#3 +++ (0b00000#5 +++ 0b0001111#7)))))))
  | .ECALL () =>
    (pure (0b000000000000#12 +++ (0b00000#5 +++ (0b000#3 +++ (0b00000#5 +++ 0b1110011#7)))))
  | .MRET () =>
    (pure (0b0011000#7 +++ (0b00010#5 +++ (0b00000#5 +++ (0b000#3 +++ (0b00000#5 +++ 0b1110011#7))))))
  | .SRET () =>
    (pure (0b0001000#7 +++ (0b00010#5 +++ (0b00000#5 +++ (0b000#3 +++ (0b00000#5 +++ 0b1110011#7))))))
  | .EBREAK () =>
    (pure (0b000000000001#12 +++ (0b00000#5 +++ (0b000#3 +++ (0b00000#5 +++ 0b1110011#7)))))
  | .WFI () =>
    (pure (0b000100000101#12 +++ (0b00000#5 +++ (0b000#3 +++ (0b00000#5 +++ 0b1110011#7)))))
  | .SFENCE_VMA (rs1, rs2) =>
    (do
      if (((← (virtual_memory_supported ())) || (not (true : Bool))) : Bool)
      then
        (pure (0b0001001#7 +++ ((encdec_reg_forwards rs2) +++ ((encdec_reg_forwards rs1) +++ (0b000#3 +++ (0b00000#5 +++ 0b1110011#7))))))
      else
        (do
          (PreSail.assert false "Pattern match failure at unknown location" : SailM Unit)
          throw Error.Exit))
  | .FENCE_RESERVED (fm, pred, succ, rs, rd) =>
    (do
      if ((((fm != 0b0000#4) && (fm != 0b1000#4)) || ((bne rs zreg) || (bne rd zreg))) : Bool)
      then
        (pure ((fm : (BitVec 4)) +++ ((pred : (BitVec 4)) +++ ((succ : (BitVec 4)) +++ ((encdec_reg_forwards
                    rs) +++ (0b000#3 +++ ((encdec_reg_forwards rd) +++ 0b0001111#7)))))))
      else
        (do
          (PreSail.assert false "Pattern match failure at unknown location" : SailM Unit)
          throw Error.Exit))
  | .FENCEI_RESERVED (imm, rs, rd) =>
    (do
      if (((imm != 0b000000000000#12) || ((bne rs zreg) || (bne rd zreg))) : Bool)
      then
        (pure ((imm : (BitVec 12)) +++ ((encdec_reg_forwards rs) +++ (0b001#3 +++ ((encdec_reg_forwards
                    rd) +++ 0b0001111#7)))))
      else
        (do
          (PreSail.assert false "Pattern match failure at unknown location" : SailM Unit)
          throw Error.Exit))
  | .AMO (op, aq, rl, rs2, rs1, size, rd) =>
    (do
      if ((← (amo_encoding_valid size op rs2 rd)) : Bool)
      then
        (pure ((encdec_amoop_forwards op) +++ ((bool_bits_forwards aq) +++ ((bool_bits_forwards rl) +++ ((encdec_reg_forwards
                    rs2) +++ ((encdec_reg_forwards rs1) +++ ((width_enc_wide_forwards size) +++ ((encdec_reg_forwards
                          rd) +++ 0b0101111#7))))))))
      else
        (do
          (PreSail.assert false "Pattern match failure at unknown location" : SailM Unit)
          throw Error.Exit))
  | .LOADRES (aq, rl, rs1, width, rd) =>
    (do
      if (((← (currentlyEnabled Ext_Zalrsc)) && (lrsc_width_valid width)) : Bool)
      then
        (pure (0b00010#5 +++ ((bool_bits_forwards aq) +++ ((bool_bits_forwards rl) +++ (0b00000#5 +++ ((encdec_reg_forwards
                      rs1) +++ (0#1 +++ ((width_enc_forwards width) +++ ((encdec_reg_forwards rd) +++ 0b0101111#7)))))))))
      else
        (do
          (PreSail.assert false "Pattern match failure at unknown location" : SailM Unit)
          throw Error.Exit))
  | .STORECON (aq, rl, rs2, rs1, width, rd) =>
    (do
      if (((← (currentlyEnabled Ext_Zalrsc)) && (lrsc_width_valid width)) : Bool)
      then
        (pure (0b00011#5 +++ ((bool_bits_forwards aq) +++ ((bool_bits_forwards rl) +++ ((encdec_reg_forwards
                    rs2) +++ ((encdec_reg_forwards rs1) +++ (0#1 +++ ((width_enc_forwards width) +++ ((encdec_reg_forwards
                            rd) +++ 0b0101111#7)))))))))
      else
        (do
          (PreSail.assert false "Pattern match failure at unknown location" : SailM Unit)
          throw Error.Exit))
  | .MUL (rs2, rs1, rd, mul_op) =>
    (do
      if (((← (currentlyEnabled Ext_M)) || (← (currentlyEnabled Ext_Zmmul))) : Bool)
      then
        (pure (0b0000001#7 +++ ((encdec_reg_forwards rs2) +++ ((encdec_reg_forwards rs1) +++ ((← (encdec_mul_op_forwards
                      mul_op)) +++ ((encdec_reg_forwards rd) +++ 0b0110011#7))))))
      else
        (do
          (PreSail.assert false "Pattern match failure at unknown location" : SailM Unit)
          throw Error.Exit))
  | .DIV (rs2, rs1, rd, is_unsigned) =>
    (do
      if ((← (currentlyEnabled Ext_M)) : Bool)
      then
        (pure (0b0000001#7 +++ ((encdec_reg_forwards rs2) +++ ((encdec_reg_forwards rs1) +++ (0b10#2 +++ ((bool_bits_forwards
                      is_unsigned) +++ ((encdec_reg_forwards rd) +++ 0b0110011#7)))))))
      else
        (do
          (PreSail.assert false "Pattern match failure at unknown location" : SailM Unit)
          throw Error.Exit))
  | .REM (rs2, rs1, rd, is_unsigned) =>
    (do
      if ((← (currentlyEnabled Ext_M)) : Bool)
      then
        (pure (0b0000001#7 +++ ((encdec_reg_forwards rs2) +++ ((encdec_reg_forwards rs1) +++ (0b11#2 +++ ((bool_bits_forwards
                      is_unsigned) +++ ((encdec_reg_forwards rd) +++ 0b0110011#7)))))))
      else
        (do
          (PreSail.assert false "Pattern match failure at unknown location" : SailM Unit)
          throw Error.Exit))
  | .MULW (rs2, rs1, rd) =>
    (do
      if (((xlen == 64) && ((← (currentlyEnabled Ext_M)) || (← (currentlyEnabled Ext_Zmmul)))) : Bool)
      then
        (pure (0b0000001#7 +++ ((encdec_reg_forwards rs2) +++ ((encdec_reg_forwards rs1) +++ (0b000#3 +++ ((encdec_reg_forwards
                      rd) +++ 0b0111011#7))))))
      else
        (do
          (PreSail.assert false "Pattern match failure at unknown location" : SailM Unit)
          throw Error.Exit))
  | .DIVW (rs2, rs1, rd, is_unsigned) =>
    (do
      if (((xlen == 64) && (← (currentlyEnabled Ext_M))) : Bool)
      then
        (pure (0b0000001#7 +++ ((encdec_reg_forwards rs2) +++ ((encdec_reg_forwards rs1) +++ (0b10#2 +++ ((bool_bits_forwards
                      is_unsigned) +++ ((encdec_reg_forwards rd) +++ 0b0111011#7)))))))
      else
        (do
          (PreSail.assert false "Pattern match failure at unknown location" : SailM Unit)
          throw Error.Exit))
  | .REMW (rs2, rs1, rd, is_unsigned) =>
    (do
      if (((xlen == 64) && (← (currentlyEnabled Ext_M))) : Bool)
      then
        (pure (0b0000001#7 +++ ((encdec_reg_forwards rs2) +++ ((encdec_reg_forwards rs1) +++ (0b11#2 +++ ((bool_bits_forwards
                      is_unsigned) +++ ((encdec_reg_forwards rd) +++ 0b0111011#7)))))))
      else
        (do
          (PreSail.assert false "Pattern match failure at unknown location" : SailM Unit)
          throw Error.Exit))
  | .CSRReg (csr, rs1, rd, op) =>
    (do
      if ((← (currentlyEnabled Ext_Zicsr)) : Bool)
      then
        (pure ((csr : (BitVec 12)) +++ ((encdec_reg_forwards rs1) +++ (0#1 +++ ((encdec_csrop_forwards
                    op) +++ ((encdec_reg_forwards rd) +++ 0b1110011#7))))))
      else
        (do
          (PreSail.assert false "Pattern match failure at unknown location" : SailM Unit)
          throw Error.Exit))
  | .CSRImm (csr, imm, rd, op) =>
    (do
      if ((← (currentlyEnabled Ext_Zicsr)) : Bool)
      then
        (pure ((csr : (BitVec 12)) +++ ((imm : (BitVec 5)) +++ (1#1 +++ ((encdec_csrop_forwards op) +++ ((encdec_reg_forwards
                      rd) +++ 0b1110011#7))))))
      else
        (do
          (PreSail.assert false "Pattern match failure at unknown location" : SailM Unit)
          throw Error.Exit))
  | .FENCEI () =>
    (do
      if ((← (currentlyEnabled Ext_Zifencei)) : Bool)
      then (pure (0b000000000000#12 +++ (0b00000#5 +++ (0b001#3 +++ (0b00000#5 +++ 0b0001111#7)))))
      else
        (do
          (PreSail.assert false "Pattern match failure at unknown location" : SailM Unit)
          throw Error.Exit))
  | .ILLEGAL s => (pure s)
  | _ =>
    (do
      (PreSail.assert false "Pattern match failure at unknown location" : SailM Unit)
      throw Error.Exit)

def encdec_backwards (arg_ : (BitVec 32)) : SailM instruction := do
  let head_exp_ := arg_
  match (← do
    let v__219 := head_exp_
    if (((← (currentlyEnabled Ext_Zicfilp)) && ((Sail.BitVec.extractLsb v__219 11 0) == (0x017#12 : (BitVec 12)))) : Bool)
    then
      (let lpl : (BitVec 20) := (Sail.BitVec.extractLsb v__219 31 12)
      let lpl : (BitVec 20) := (Sail.BitVec.extractLsb v__219 31 12)
      (pure (some (LPAD lpl))))
    else
      (do
        if ((let mapping1_ : (BitVec 7) := (Sail.BitVec.extractLsb v__219 6 0)
           let mapping0_ : (BitVec 5) := (Sail.BitVec.extractLsb v__219 11 7)
           ((encdec_reg_backwards_matches mapping0_) && (encdec_uop_backwards_matches mapping1_))) : Bool)
        then
          (do
            let imm : (BitVec 20) := (Sail.BitVec.extractLsb v__219 31 12)
            let mapping1_ : (BitVec 7) := (Sail.BitVec.extractLsb v__219 6 0)
            let mapping0_ : (BitVec 5) := (Sail.BitVec.extractLsb v__219 11 7)
            let imm : (BitVec 20) := (Sail.BitVec.extractLsb v__219 31 12)
            match ((← (encdec_reg_backwards mapping0_)), (← (encdec_uop_backwards mapping1_))) with
            | (rd, op) => (pure (some (UTYPE (imm, rd, op)))))
        else (pure none))) with
  | .some result => (pure result)
  | none =>
    (do
      match (← do
        let v__217 := head_exp_
        if (((let mapping2_ : (BitVec 5) := (Sail.BitVec.extractLsb v__217 11 7)
             (encdec_reg_backwards_matches mapping2_)) && ((Sail.BitVec.extractLsb v__217 6 0) == (0b1101111#7 : (BitVec 7)))) : Bool)
        then
          (do
            let imm_19 : (BitVec 1) := (Sail.BitVec.extractLsb v__217 31 31)
            let mapping2_ : (BitVec 5) := (Sail.BitVec.extractLsb v__217 11 7)
            let imm_8 : (BitVec 1) := (Sail.BitVec.extractLsb v__217 20 20)
            let imm_7_0 : (BitVec 8) := (Sail.BitVec.extractLsb v__217 19 12)
            let imm_19 : (BitVec 1) := (Sail.BitVec.extractLsb v__217 31 31)
            let imm_18_13 : (BitVec 6) := (Sail.BitVec.extractLsb v__217 30 25)
            let imm_12_9 : (BitVec 4) := (Sail.BitVec.extractLsb v__217 24 21)
            match (← (encdec_reg_backwards mapping2_)) with
            | rd =>
              (pure (some
                  (JAL
                    (((imm_19 : (BitVec 1)) +++ ((imm_7_0 : (BitVec 8)) +++ ((imm_8 : (BitVec 1)) +++ ((imm_18_13 : (BitVec 6)) +++ ((imm_12_9 : (BitVec 4)) +++ 0#1))))), rd)))))
        else (pure none)) with
      | .some result => (pure result)
      | none =>
        (do
          match (← do
            let v__214 := head_exp_
            if (((let mapping4_ : (BitVec 5) := (Sail.BitVec.extractLsb v__214 11 7)
                 let mapping3_ : (BitVec 5) := (Sail.BitVec.extractLsb v__214 19 15)
                 ((encdec_reg_backwards_matches mapping3_) && (encdec_reg_backwards_matches
                     mapping4_))) && (((Sail.BitVec.extractLsb v__214 14 12) == (0b000#3 : (BitVec 3))) && ((Sail.BitVec.extractLsb
                       v__214 6 0) == (0b1100111#7 : (BitVec 7))))) : Bool)
            then
              (do
                let imm : (BitVec 12) := (Sail.BitVec.extractLsb v__214 31 20)
                let mapping4_ : (BitVec 5) := (Sail.BitVec.extractLsb v__214 11 7)
                let mapping3_ : (BitVec 5) := (Sail.BitVec.extractLsb v__214 19 15)
                let imm : (BitVec 12) := (Sail.BitVec.extractLsb v__214 31 20)
                match ((← (encdec_reg_backwards mapping3_)), (← (encdec_reg_backwards mapping4_))) with
                | (rs1, rd) => (pure (some (JALR (imm, rs1, rd)))))
            else (pure none)) with
          | .some result => (pure result)
          | none =>
            (do
              match (← do
                let v__212 := head_exp_
                if (((let mapping7_ : (BitVec 3) := (Sail.BitVec.extractLsb v__212 14 12)
                     let mapping6_ : (BitVec 5) := (Sail.BitVec.extractLsb v__212 19 15)
                     let mapping5_ : (BitVec 5) := (Sail.BitVec.extractLsb v__212 24 20)
                     ((encdec_reg_backwards_matches mapping5_) && ((encdec_reg_backwards_matches
                           mapping6_) && (encdec_bop_backwards_matches mapping7_)))) && ((Sail.BitVec.extractLsb
                         v__212 6 0) == (0b1100011#7 : (BitVec 7)))) : Bool)
                then
                  (do
                    let imm7_6 : (BitVec 1) := (Sail.BitVec.extractLsb v__212 31 31)
                    let mapping7_ : (BitVec 3) := (Sail.BitVec.extractLsb v__212 14 12)
                    let mapping6_ : (BitVec 5) := (Sail.BitVec.extractLsb v__212 19 15)
                    let mapping5_ : (BitVec 5) := (Sail.BitVec.extractLsb v__212 24 20)
                    let imm7_6 : (BitVec 1) := (Sail.BitVec.extractLsb v__212 31 31)
                    let imm7_5_0 : (BitVec 6) := (Sail.BitVec.extractLsb v__212 30 25)
                    let imm5_4_1 : (BitVec 4) := (Sail.BitVec.extractLsb v__212 11 8)
                    let imm5_0 : (BitVec 1) := (Sail.BitVec.extractLsb v__212 7 7)
                    match ((← (encdec_reg_backwards mapping5_)), (← (encdec_reg_backwards
                        mapping6_)), (← (encdec_bop_backwards mapping7_))) with
                    | (rs2, rs1, op) =>
                      (pure (some
                          (BTYPE
                            (((imm7_6 : (BitVec 1)) +++ ((imm5_0 : (BitVec 1)) +++ ((imm7_5_0 : (BitVec 6)) +++ ((imm5_4_1 : (BitVec 4)) +++ 0#1)))), rs2, rs1, op)))))
                else (pure none)) with
              | .some result => (pure result)
              | none =>
                (do
                  match (← do
                    let v__210 := head_exp_
                    if (((let mapping9_ : (BitVec 3) := (Sail.BitVec.extractLsb v__210 14 12)
                         let mapping8_ : (BitVec 5) := (Sail.BitVec.extractLsb v__210 19 15)
                         let mapping10_ : (BitVec 5) := (Sail.BitVec.extractLsb v__210 11 7)
                         ((encdec_reg_backwards_matches mapping8_) && ((encdec_iop_backwards_matches
                               mapping9_) && (encdec_reg_backwards_matches mapping10_)))) && ((Sail.BitVec.extractLsb
                             v__210 6 0) == (0b0010011#7 : (BitVec 7)))) : Bool)
                    then
                      (do
                        let imm : (BitVec 12) := (Sail.BitVec.extractLsb v__210 31 20)
                        let mapping9_ : (BitVec 3) := (Sail.BitVec.extractLsb v__210 14 12)
                        let mapping8_ : (BitVec 5) := (Sail.BitVec.extractLsb v__210 19 15)
                        let mapping10_ : (BitVec 5) := (Sail.BitVec.extractLsb v__210 11 7)
                        let imm : (BitVec 12) := (Sail.BitVec.extractLsb v__210 31 20)
                        match ((← (encdec_reg_backwards mapping8_)), (← (encdec_iop_backwards
                            mapping9_)), (← (encdec_reg_backwards mapping10_))) with
                        | (rs1, op, rd) => (pure (some (ITYPE (imm, rs1, rd, op)))))
                    else (pure none)) with
                  | .some result => (pure result)
                  | none =>
                    (do
                      match (← do
                        let v__206 := head_exp_
                        if (((let mapping12_ : (BitVec 5) := (Sail.BitVec.extractLsb v__206 11 7)
                             let mapping11_ : (BitVec 5) := (Sail.BitVec.extractLsb v__206 19 15)
                             ((encdec_reg_backwards_matches mapping11_) && (encdec_reg_backwards_matches
                                 mapping12_))) && (((Sail.BitVec.extractLsb v__206 31 26) == (0b000000#6 : (BitVec 6))) && (((Sail.BitVec.extractLsb
                                     v__206 14 12) == (0b001#3 : (BitVec 3))) && ((Sail.BitVec.extractLsb
                                     v__206 6 0) == (0b0010011#7 : (BitVec 7)))))) : Bool)
                        then
                          (do
                            let shamt : (BitVec 6) := (Sail.BitVec.extractLsb v__206 25 20)
                            let mapping12_ : (BitVec 5) := (Sail.BitVec.extractLsb v__206 11 7)
                            let mapping11_ : (BitVec 5) := (Sail.BitVec.extractLsb v__206 19 15)
                            match ((← (encdec_reg_backwards mapping11_)), (← (encdec_reg_backwards
                                mapping12_))) with
                            | (rs1, rd) =>
                              (if (((xlen == 64) || ((BitVec.access shamt 5) == 0#1)) : Bool)
                              then (pure (some (SHIFTIOP (shamt, rs1, rd, SLLI))))
                              else (pure none)))
                        else (pure none)) with
                      | .some result => (pure result)
                      | none =>
                        (do
                          match (← do
                            let v__202 := head_exp_
                            if (((let mapping14_ : (BitVec 5) :=
                                   (Sail.BitVec.extractLsb v__202 11 7)
                                 let mapping13_ : (BitVec 5) :=
                                   (Sail.BitVec.extractLsb v__202 19 15)
                                 ((encdec_reg_backwards_matches mapping13_) && (encdec_reg_backwards_matches
                                     mapping14_))) && (((Sail.BitVec.extractLsb v__202 31 26) == (0b000000#6 : (BitVec 6))) && (((Sail.BitVec.extractLsb
                                         v__202 14 12) == (0b101#3 : (BitVec 3))) && ((Sail.BitVec.extractLsb
                                         v__202 6 0) == (0b0010011#7 : (BitVec 7)))))) : Bool)
                            then
                              (do
                                let shamt : (BitVec 6) := (Sail.BitVec.extractLsb v__202 25 20)
                                let mapping14_ : (BitVec 5) := (Sail.BitVec.extractLsb v__202 11 7)
                                let mapping13_ : (BitVec 5) := (Sail.BitVec.extractLsb v__202 19 15)
                                match ((← (encdec_reg_backwards mapping13_)), (← (encdec_reg_backwards
                                    mapping14_))) with
                                | (rs1, rd) =>
                                  (if (((xlen == 64) || ((BitVec.access shamt 5) == 0#1)) : Bool)
                                  then (pure (some (SHIFTIOP (shamt, rs1, rd, SRLI))))
                                  else (pure none)))
                            else (pure none)) with
                          | .some result => (pure result)
                          | none =>
                            (do
                              match (← do
                                let v__198 := head_exp_
                                if (((let mapping16_ : (BitVec 5) :=
                                       (Sail.BitVec.extractLsb v__198 11 7)
                                     let mapping15_ : (BitVec 5) :=
                                       (Sail.BitVec.extractLsb v__198 19 15)
                                     ((encdec_reg_backwards_matches mapping15_) && (encdec_reg_backwards_matches
                                         mapping16_))) && (((Sail.BitVec.extractLsb v__198 31 26) == (0b010000#6 : (BitVec 6))) && (((Sail.BitVec.extractLsb
                                             v__198 14 12) == (0b101#3 : (BitVec 3))) && ((Sail.BitVec.extractLsb
                                             v__198 6 0) == (0b0010011#7 : (BitVec 7)))))) : Bool)
                                then
                                  (do
                                    let shamt : (BitVec 6) := (Sail.BitVec.extractLsb v__198 25 20)
                                    let mapping16_ : (BitVec 5) :=
                                      (Sail.BitVec.extractLsb v__198 11 7)
                                    let mapping15_ : (BitVec 5) :=
                                      (Sail.BitVec.extractLsb v__198 19 15)
                                    match ((← (encdec_reg_backwards mapping15_)), (← (encdec_reg_backwards
                                        mapping16_))) with
                                    | (rs1, rd) =>
                                      (if (((xlen == 64) || ((BitVec.access shamt 5) == 0#1)) : Bool)
                                      then (pure (some (SHIFTIOP (shamt, rs1, rd, SRAI))))
                                      else (pure none)))
                                else (pure none)) with
                              | .some result => (pure result)
                              | none =>
                                (do
                                  match (← do
                                    let v__194 := head_exp_
                                    if (((let mapping19_ : (BitVec 5) :=
                                           (Sail.BitVec.extractLsb v__194 11 7)
                                         let mapping18_ : (BitVec 5) :=
                                           (Sail.BitVec.extractLsb v__194 19 15)
                                         let mapping17_ : (BitVec 5) :=
                                           (Sail.BitVec.extractLsb v__194 24 20)
                                         ((encdec_reg_backwards_matches mapping17_) && ((encdec_reg_backwards_matches
                                               mapping18_) && (encdec_reg_backwards_matches
                                               mapping19_)))) && (((Sail.BitVec.extractLsb v__194 31
                                               25) == (0b0000000#7 : (BitVec 7))) && (((Sail.BitVec.extractLsb
                                                 v__194 14 12) == (0b000#3 : (BitVec 3))) && ((Sail.BitVec.extractLsb
                                                 v__194 6 0) == (0b0110011#7 : (BitVec 7)))))) : Bool)
                                    then
                                      (do
                                        let mapping19_ : (BitVec 5) :=
                                          (Sail.BitVec.extractLsb v__194 11 7)
                                        let mapping18_ : (BitVec 5) :=
                                          (Sail.BitVec.extractLsb v__194 19 15)
                                        let mapping17_ : (BitVec 5) :=
                                          (Sail.BitVec.extractLsb v__194 24 20)
                                        match ((← (encdec_reg_backwards mapping17_)), (← (encdec_reg_backwards
                                            mapping18_)), (← (encdec_reg_backwards mapping19_))) with
                                        | (rs2, rs1, rd) =>
                                          (pure (some (RTYPE (rs2, rs1, rd, ADD)))))
                                    else (pure none)) with
                                  | .some result => (pure result)
                                  | none =>
                                    (do
                                      match (← do
                                        let v__190 := head_exp_
                                        if (((let mapping22_ : (BitVec 5) :=
                                               (Sail.BitVec.extractLsb v__190 11 7)
                                             let mapping21_ : (BitVec 5) :=
                                               (Sail.BitVec.extractLsb v__190 19 15)
                                             let mapping20_ : (BitVec 5) :=
                                               (Sail.BitVec.extractLsb v__190 24 20)
                                             ((encdec_reg_backwards_matches mapping20_) && ((encdec_reg_backwards_matches
                                                   mapping21_) && (encdec_reg_backwards_matches
                                                   mapping22_)))) && (((Sail.BitVec.extractLsb
                                                   v__190 31 25) == (0b0000000#7 : (BitVec 7))) && (((Sail.BitVec.extractLsb
                                                     v__190 14 12) == (0b010#3 : (BitVec 3))) && ((Sail.BitVec.extractLsb
                                                     v__190 6 0) == (0b0110011#7 : (BitVec 7)))))) : Bool)
                                        then
                                          (do
                                            let mapping22_ : (BitVec 5) :=
                                              (Sail.BitVec.extractLsb v__190 11 7)
                                            let mapping21_ : (BitVec 5) :=
                                              (Sail.BitVec.extractLsb v__190 19 15)
                                            let mapping20_ : (BitVec 5) :=
                                              (Sail.BitVec.extractLsb v__190 24 20)
                                            match ((← (encdec_reg_backwards mapping20_)), (← (encdec_reg_backwards
                                                mapping21_)), (← (encdec_reg_backwards mapping22_))) with
                                            | (rs2, rs1, rd) =>
                                              (pure (some (RTYPE (rs2, rs1, rd, SLT)))))
                                        else (pure none)) with
                                      | .some result => (pure result)
                                      | none =>
                                        (do
                                          match (← do
                                            let v__186 := head_exp_
                                            if (((let mapping25_ : (BitVec 5) :=
                                                   (Sail.BitVec.extractLsb v__186 11 7)
                                                 let mapping24_ : (BitVec 5) :=
                                                   (Sail.BitVec.extractLsb v__186 19 15)
                                                 let mapping23_ : (BitVec 5) :=
                                                   (Sail.BitVec.extractLsb v__186 24 20)
                                                 ((encdec_reg_backwards_matches mapping23_) && ((encdec_reg_backwards_matches
                                                       mapping24_) && (encdec_reg_backwards_matches
                                                       mapping25_)))) && (((Sail.BitVec.extractLsb
                                                       v__186 31 25) == (0b0000000#7 : (BitVec 7))) && (((Sail.BitVec.extractLsb
                                                         v__186 14 12) == (0b011#3 : (BitVec 3))) && ((Sail.BitVec.extractLsb
                                                         v__186 6 0) == (0b0110011#7 : (BitVec 7)))))) : Bool)
                                            then
                                              (do
                                                let mapping25_ : (BitVec 5) :=
                                                  (Sail.BitVec.extractLsb v__186 11 7)
                                                let mapping24_ : (BitVec 5) :=
                                                  (Sail.BitVec.extractLsb v__186 19 15)
                                                let mapping23_ : (BitVec 5) :=
                                                  (Sail.BitVec.extractLsb v__186 24 20)
                                                match ((← (encdec_reg_backwards mapping23_)), (← (encdec_reg_backwards
                                                    mapping24_)), (← (encdec_reg_backwards
                                                    mapping25_))) with
                                                | (rs2, rs1, rd) =>
                                                  (pure (some (RTYPE (rs2, rs1, rd, SLTU)))))
                                            else (pure none)) with
                                          | .some result => (pure result)
                                          | none =>
                                            (do
                                              match (← do
                                                let v__182 := head_exp_
                                                if (((let mapping28_ : (BitVec 5) :=
                                                       (Sail.BitVec.extractLsb v__182 11 7)
                                                     let mapping27_ : (BitVec 5) :=
                                                       (Sail.BitVec.extractLsb v__182 19 15)
                                                     let mapping26_ : (BitVec 5) :=
                                                       (Sail.BitVec.extractLsb v__182 24 20)
                                                     ((encdec_reg_backwards_matches mapping26_) && ((encdec_reg_backwards_matches
                                                           mapping27_) && (encdec_reg_backwards_matches
                                                           mapping28_)))) && (((Sail.BitVec.extractLsb
                                                           v__182 31 25) == (0b0000000#7 : (BitVec 7))) && (((Sail.BitVec.extractLsb
                                                             v__182 14 12) == (0b111#3 : (BitVec 3))) && ((Sail.BitVec.extractLsb
                                                             v__182 6 0) == (0b0110011#7 : (BitVec 7)))))) : Bool)
                                                then
                                                  (do
                                                    let mapping28_ : (BitVec 5) :=
                                                      (Sail.BitVec.extractLsb v__182 11 7)
                                                    let mapping27_ : (BitVec 5) :=
                                                      (Sail.BitVec.extractLsb v__182 19 15)
                                                    let mapping26_ : (BitVec 5) :=
                                                      (Sail.BitVec.extractLsb v__182 24 20)
                                                    match ((← (encdec_reg_backwards mapping26_)), (← (encdec_reg_backwards
                                                        mapping27_)), (← (encdec_reg_backwards
                                                        mapping28_))) with
                                                    | (rs2, rs1, rd) =>
                                                      (pure (some (RTYPE (rs2, rs1, rd, AND)))))
                                                else (pure none)) with
                                              | .some result => (pure result)
                                              | none =>
                                                (do
                                                  match (← do
                                                    let v__178 := head_exp_
                                                    if (((let mapping31_ : (BitVec 5) :=
                                                           (Sail.BitVec.extractLsb v__178 11 7)
                                                         let mapping30_ : (BitVec 5) :=
                                                           (Sail.BitVec.extractLsb v__178 19 15)
                                                         let mapping29_ : (BitVec 5) :=
                                                           (Sail.BitVec.extractLsb v__178 24 20)
                                                         ((encdec_reg_backwards_matches mapping29_) && ((encdec_reg_backwards_matches
                                                               mapping30_) && (encdec_reg_backwards_matches
                                                               mapping31_)))) && (((Sail.BitVec.extractLsb
                                                               v__178 31 25) == (0b0000000#7 : (BitVec 7))) && (((Sail.BitVec.extractLsb
                                                                 v__178 14 12) == (0b110#3 : (BitVec 3))) && ((Sail.BitVec.extractLsb
                                                                 v__178 6 0) == (0b0110011#7 : (BitVec 7)))))) : Bool)
                                                    then
                                                      (do
                                                        let mapping31_ : (BitVec 5) :=
                                                          (Sail.BitVec.extractLsb v__178 11 7)
                                                        let mapping30_ : (BitVec 5) :=
                                                          (Sail.BitVec.extractLsb v__178 19 15)
                                                        let mapping29_ : (BitVec 5) :=
                                                          (Sail.BitVec.extractLsb v__178 24 20)
                                                        match ((← (encdec_reg_backwards mapping29_)), (← (encdec_reg_backwards
                                                            mapping30_)), (← (encdec_reg_backwards
                                                            mapping31_))) with
                                                        | (rs2, rs1, rd) =>
                                                          (pure (some (RTYPE (rs2, rs1, rd, OR)))))
                                                    else (pure none)) with
                                                  | .some result => (pure result)
                                                  | none =>
                                                    (do
                                                      match (← do
                                                        let v__174 := head_exp_
                                                        if (((let mapping34_ : (BitVec 5) :=
                                                               (Sail.BitVec.extractLsb v__174 11 7)
                                                             let mapping33_ : (BitVec 5) :=
                                                               (Sail.BitVec.extractLsb v__174 19 15)
                                                             let mapping32_ : (BitVec 5) :=
                                                               (Sail.BitVec.extractLsb v__174 24 20)
                                                             ((encdec_reg_backwards_matches
                                                                 mapping32_) && ((encdec_reg_backwards_matches
                                                                   mapping33_) && (encdec_reg_backwards_matches
                                                                   mapping34_)))) && (((Sail.BitVec.extractLsb
                                                                   v__174 31 25) == (0b0000000#7 : (BitVec 7))) && (((Sail.BitVec.extractLsb
                                                                     v__174 14 12) == (0b100#3 : (BitVec 3))) && ((Sail.BitVec.extractLsb
                                                                     v__174 6 0) == (0b0110011#7 : (BitVec 7)))))) : Bool)
                                                        then
                                                          (do
                                                            let mapping34_ : (BitVec 5) :=
                                                              (Sail.BitVec.extractLsb v__174 11 7)
                                                            let mapping33_ : (BitVec 5) :=
                                                              (Sail.BitVec.extractLsb v__174 19 15)
                                                            let mapping32_ : (BitVec 5) :=
                                                              (Sail.BitVec.extractLsb v__174 24 20)
                                                            match ((← (encdec_reg_backwards
                                                                mapping32_)), (← (encdec_reg_backwards
                                                                mapping33_)), (← (encdec_reg_backwards
                                                                mapping34_))) with
                                                            | (rs2, rs1, rd) =>
                                                              (pure (some
                                                                  (RTYPE (rs2, rs1, rd, XOR)))))
                                                        else (pure none)) with
                                                      | .some result => (pure result)
                                                      | none =>
                                                        (do
                                                          match (← do
                                                            let v__170 := head_exp_
                                                            if (((let mapping37_ : (BitVec 5) :=
                                                                   (Sail.BitVec.extractLsb v__170 11
                                                                     7)
                                                                 let mapping36_ : (BitVec 5) :=
                                                                   (Sail.BitVec.extractLsb v__170 19
                                                                     15)
                                                                 let mapping35_ : (BitVec 5) :=
                                                                   (Sail.BitVec.extractLsb v__170 24
                                                                     20)
                                                                 ((encdec_reg_backwards_matches
                                                                     mapping35_) && ((encdec_reg_backwards_matches
                                                                       mapping36_) && (encdec_reg_backwards_matches
                                                                       mapping37_)))) && (((Sail.BitVec.extractLsb
                                                                       v__170 31 25) == (0b0000000#7 : (BitVec 7))) && (((Sail.BitVec.extractLsb
                                                                         v__170 14 12) == (0b001#3 : (BitVec 3))) && ((Sail.BitVec.extractLsb
                                                                         v__170 6 0) == (0b0110011#7 : (BitVec 7)))))) : Bool)
                                                            then
                                                              (do
                                                                let mapping37_ : (BitVec 5) :=
                                                                  (Sail.BitVec.extractLsb v__170 11
                                                                    7)
                                                                let mapping36_ : (BitVec 5) :=
                                                                  (Sail.BitVec.extractLsb v__170 19
                                                                    15)
                                                                let mapping35_ : (BitVec 5) :=
                                                                  (Sail.BitVec.extractLsb v__170 24
                                                                    20)
                                                                match ((← (encdec_reg_backwards
                                                                    mapping35_)), (← (encdec_reg_backwards
                                                                    mapping36_)), (← (encdec_reg_backwards
                                                                    mapping37_))) with
                                                                | (rs2, rs1, rd) =>
                                                                  (pure (some
                                                                      (RTYPE (rs2, rs1, rd, SLL)))))
                                                            else (pure none)) with
                                                          | .some result => (pure result)
                                                          | none =>
                                                            (do
                                                              match (← do
                                                                let v__166 := head_exp_
                                                                if (((let mapping40_ : (BitVec 5) :=
                                                                       (Sail.BitVec.extractLsb
                                                                         v__166 11 7)
                                                                     let mapping39_ : (BitVec 5) :=
                                                                       (Sail.BitVec.extractLsb
                                                                         v__166 19 15)
                                                                     let mapping38_ : (BitVec 5) :=
                                                                       (Sail.BitVec.extractLsb
                                                                         v__166 24 20)
                                                                     ((encdec_reg_backwards_matches
                                                                         mapping38_) && ((encdec_reg_backwards_matches
                                                                           mapping39_) && (encdec_reg_backwards_matches
                                                                           mapping40_)))) && (((Sail.BitVec.extractLsb
                                                                           v__166 31 25) == (0b0000000#7 : (BitVec 7))) && (((Sail.BitVec.extractLsb
                                                                             v__166 14 12) == (0b101#3 : (BitVec 3))) && ((Sail.BitVec.extractLsb
                                                                             v__166 6 0) == (0b0110011#7 : (BitVec 7)))))) : Bool)
                                                                then
                                                                  (do
                                                                    let mapping40_ : (BitVec 5) :=
                                                                      (Sail.BitVec.extractLsb v__166
                                                                        11 7)
                                                                    let mapping39_ : (BitVec 5) :=
                                                                      (Sail.BitVec.extractLsb v__166
                                                                        19 15)
                                                                    let mapping38_ : (BitVec 5) :=
                                                                      (Sail.BitVec.extractLsb v__166
                                                                        24 20)
                                                                    match ((← (encdec_reg_backwards
                                                                        mapping38_)), (← (encdec_reg_backwards
                                                                        mapping39_)), (← (encdec_reg_backwards
                                                                        mapping40_))) with
                                                                    | (rs2, rs1, rd) =>
                                                                      (pure (some
                                                                          (RTYPE (rs2, rs1, rd, SRL)))))
                                                                else (pure none)) with
                                                              | .some result => (pure result)
                                                              | none =>
                                                                (do
                                                                  match (← do
                                                                    let v__162 := head_exp_
                                                                    if (((let mapping43_ : (BitVec 5) :=
                                                                           (Sail.BitVec.extractLsb
                                                                             v__162 11 7)
                                                                         let mapping42_ : (BitVec 5) :=
                                                                           (Sail.BitVec.extractLsb
                                                                             v__162 19 15)
                                                                         let mapping41_ : (BitVec 5) :=
                                                                           (Sail.BitVec.extractLsb
                                                                             v__162 24 20)
                                                                         ((encdec_reg_backwards_matches
                                                                             mapping41_) && ((encdec_reg_backwards_matches
                                                                               mapping42_) && (encdec_reg_backwards_matches
                                                                               mapping43_)))) && (((Sail.BitVec.extractLsb
                                                                               v__162 31 25) == (0b0100000#7 : (BitVec 7))) && (((Sail.BitVec.extractLsb
                                                                                 v__162 14 12) == (0b000#3 : (BitVec 3))) && ((Sail.BitVec.extractLsb
                                                                                 v__162 6 0) == (0b0110011#7 : (BitVec 7)))))) : Bool)
                                                                    then
                                                                      (do
                                                                        let mapping43_ : (BitVec 5) :=
                                                                          (Sail.BitVec.extractLsb
                                                                            v__162 11 7)
                                                                        let mapping42_ : (BitVec 5) :=
                                                                          (Sail.BitVec.extractLsb
                                                                            v__162 19 15)
                                                                        let mapping41_ : (BitVec 5) :=
                                                                          (Sail.BitVec.extractLsb
                                                                            v__162 24 20)
                                                                        match ((← (encdec_reg_backwards
                                                                            mapping41_)), (← (encdec_reg_backwards
                                                                            mapping42_)), (← (encdec_reg_backwards
                                                                            mapping43_))) with
                                                                        | (rs2, rs1, rd) =>
                                                                          (pure (some
                                                                              (RTYPE
                                                                                (rs2, rs1, rd, SUB)))))
                                                                    else (pure none)) with
                                                                  | .some result => (pure result)
                                                                  | none =>
                                                                    (do
                                                                      match (← do
                                                                        let v__158 := head_exp_
                                                                        if (((let mapping46_ : (BitVec 5) :=
                                                                               (Sail.BitVec.extractLsb
                                                                                 v__158 11 7)
                                                                             let mapping45_ : (BitVec 5) :=
                                                                               (Sail.BitVec.extractLsb
                                                                                 v__158 19 15)
                                                                             let mapping44_ : (BitVec 5) :=
                                                                               (Sail.BitVec.extractLsb
                                                                                 v__158 24 20)
                                                                             ((encdec_reg_backwards_matches
                                                                                 mapping44_) && ((encdec_reg_backwards_matches
                                                                                   mapping45_) && (encdec_reg_backwards_matches
                                                                                   mapping46_)))) && (((Sail.BitVec.extractLsb
                                                                                   v__158 31 25) == (0b0100000#7 : (BitVec 7))) && (((Sail.BitVec.extractLsb
                                                                                     v__158 14 12) == (0b101#3 : (BitVec 3))) && ((Sail.BitVec.extractLsb
                                                                                     v__158 6 0) == (0b0110011#7 : (BitVec 7)))))) : Bool)
                                                                        then
                                                                          (do
                                                                            let mapping46_ : (BitVec 5) :=
                                                                              (Sail.BitVec.extractLsb
                                                                                v__158 11 7)
                                                                            let mapping45_ : (BitVec 5) :=
                                                                              (Sail.BitVec.extractLsb
                                                                                v__158 19 15)
                                                                            let mapping44_ : (BitVec 5) :=
                                                                              (Sail.BitVec.extractLsb
                                                                                v__158 24 20)
                                                                            match ((← (encdec_reg_backwards
                                                                                mapping44_)), (← (encdec_reg_backwards
                                                                                mapping45_)), (← (encdec_reg_backwards
                                                                                mapping46_))) with
                                                                            | (rs2, rs1, rd) =>
                                                                              (pure (some
                                                                                  (RTYPE
                                                                                    (rs2, rs1, rd, SRA)))))
                                                                        else (pure none)) with
                                                                      | .some result =>
                                                                        (pure result)
                                                                      | none =>
                                                                        (do
                                                                          match (← do
                                                                            let v__156 := head_exp_
                                                                            if (((let mapping50_ : (BitVec 5) :=
                                                                                   (Sail.BitVec.extractLsb
                                                                                     v__156 11 7)
                                                                                 let mapping49_ : (BitVec 2) :=
                                                                                   (Sail.BitVec.extractLsb
                                                                                     v__156 13 12)
                                                                                 let mapping48_ : (BitVec 1) :=
                                                                                   (Sail.BitVec.extractLsb
                                                                                     v__156 14 14)
                                                                                 let mapping47_ : (BitVec 5) :=
                                                                                   (Sail.BitVec.extractLsb
                                                                                     v__156 19 15)
                                                                                 ((encdec_reg_backwards_matches
                                                                                     mapping47_) && ((bool_bits_backwards_matches
                                                                                       mapping48_) && ((width_enc_backwards_matches
                                                                                         mapping49_) && (encdec_reg_backwards_matches
                                                                                         mapping50_))))) && ((Sail.BitVec.extractLsb
                                                                                     v__156 6 0) == (0b0000011#7 : (BitVec 7)))) : Bool)
                                                                            then
                                                                              (do
                                                                                let imm : (BitVec 12) :=
                                                                                  (Sail.BitVec.extractLsb
                                                                                    v__156 31 20)
                                                                                let mapping50_ : (BitVec 5) :=
                                                                                  (Sail.BitVec.extractLsb
                                                                                    v__156 11 7)
                                                                                let mapping49_ : (BitVec 2) :=
                                                                                  (Sail.BitVec.extractLsb
                                                                                    v__156 13 12)
                                                                                let mapping48_ : (BitVec 1) :=
                                                                                  (Sail.BitVec.extractLsb
                                                                                    v__156 14 14)
                                                                                let mapping47_ : (BitVec 5) :=
                                                                                  (Sail.BitVec.extractLsb
                                                                                    v__156 19 15)
                                                                                let imm : (BitVec 12) :=
                                                                                  (Sail.BitVec.extractLsb
                                                                                    v__156 31 20)
                                                                                match ((← (encdec_reg_backwards
                                                                                    mapping47_)), (bool_bits_backwards
                                                                                  mapping48_), (width_enc_backwards
                                                                                  mapping49_), (← (encdec_reg_backwards
                                                                                    mapping50_))) with
                                                                                | (rs1, is_unsigned, width, rd) =>
                                                                                  (if ((valid_load_encdec
                                                                                       width
                                                                                       is_unsigned) : Bool)
                                                                                  then
                                                                                    (pure (some
                                                                                        (LOAD
                                                                                          (imm, rs1, rd, is_unsigned, width))))
                                                                                  else (pure none)))
                                                                            else (pure none)) with
                                                                          | .some result =>
                                                                            (pure result)
                                                                          | none =>
                                                                            (do
                                                                              match (← do
                                                                                let v__153 :=
                                                                                  head_exp_
                                                                                if (((let mapping53_ : (BitVec 2) :=
                                                                                       (Sail.BitVec.extractLsb
                                                                                         v__153 13
                                                                                         12)
                                                                                     let mapping52_ : (BitVec 5) :=
                                                                                       (Sail.BitVec.extractLsb
                                                                                         v__153 19
                                                                                         15)
                                                                                     let mapping51_ : (BitVec 5) :=
                                                                                       (Sail.BitVec.extractLsb
                                                                                         v__153 24
                                                                                         20)
                                                                                     ((encdec_reg_backwards_matches
                                                                                         mapping51_) && ((encdec_reg_backwards_matches
                                                                                           mapping52_) && (width_enc_backwards_matches
                                                                                           mapping53_)))) && (((Sail.BitVec.extractLsb
                                                                                           v__153 14
                                                                                           14) == (0#1 : (BitVec 1))) && ((Sail.BitVec.extractLsb
                                                                                           v__153 6
                                                                                           0) == (0b0100011#7 : (BitVec 7))))) : Bool)
                                                                                then
                                                                                  (do
                                                                                    let imm7 : (BitVec 7) :=
                                                                                      (Sail.BitVec.extractLsb
                                                                                        v__153 31 25)
                                                                                    let mapping53_ : (BitVec 2) :=
                                                                                      (Sail.BitVec.extractLsb
                                                                                        v__153 13 12)
                                                                                    let mapping52_ : (BitVec 5) :=
                                                                                      (Sail.BitVec.extractLsb
                                                                                        v__153 19 15)
                                                                                    let mapping51_ : (BitVec 5) :=
                                                                                      (Sail.BitVec.extractLsb
                                                                                        v__153 24 20)
                                                                                    let imm7 : (BitVec 7) :=
                                                                                      (Sail.BitVec.extractLsb
                                                                                        v__153 31 25)
                                                                                    let imm5 : (BitVec 5) :=
                                                                                      (Sail.BitVec.extractLsb
                                                                                        v__153 11 7)
                                                                                    match ((← (encdec_reg_backwards
                                                                                        mapping51_)), (← (encdec_reg_backwards
                                                                                        mapping52_)), (width_enc_backwards
                                                                                      mapping53_)) with
                                                                                    | (rs2, rs1, width) =>
                                                                                      (if ((width ≤b xlen_bytes) : Bool)
                                                                                      then
                                                                                        (pure (some
                                                                                            (STORE
                                                                                              (((imm7 : (BitVec 7)) +++ (imm5 : (BitVec 5))), rs2, rs1, width))))
                                                                                      else
                                                                                        (pure none)))
                                                                                else (pure none)) with
                                                                              | .some result =>
                                                                                (pure result)
                                                                              | none =>
                                                                                (do
                                                                                  match (← do
                                                                                    let v__150 :=
                                                                                      head_exp_
                                                                                    if (((let mapping55_ : (BitVec 5) :=
                                                                                           (Sail.BitVec.extractLsb
                                                                                             v__150
                                                                                             11 7)
                                                                                         let mapping54_ : (BitVec 5) :=
                                                                                           (Sail.BitVec.extractLsb
                                                                                             v__150
                                                                                             19 15)
                                                                                         ((encdec_reg_backwards_matches
                                                                                             mapping54_) && (encdec_reg_backwards_matches
                                                                                             mapping55_))) && (((Sail.BitVec.extractLsb
                                                                                               v__150
                                                                                               14 12) == (0b000#3 : (BitVec 3))) && ((Sail.BitVec.extractLsb
                                                                                               v__150
                                                                                               6 0) == (0b0011011#7 : (BitVec 7))))) : Bool)
                                                                                    then
                                                                                      (do
                                                                                        let imm : (BitVec 12) :=
                                                                                          (Sail.BitVec.extractLsb
                                                                                            v__150
                                                                                            31 20)
                                                                                        let mapping55_ : (BitVec 5) :=
                                                                                          (Sail.BitVec.extractLsb
                                                                                            v__150
                                                                                            11 7)
                                                                                        let mapping54_ : (BitVec 5) :=
                                                                                          (Sail.BitVec.extractLsb
                                                                                            v__150
                                                                                            19 15)
                                                                                        let imm : (BitVec 12) :=
                                                                                          (Sail.BitVec.extractLsb
                                                                                            v__150
                                                                                            31 20)
                                                                                        match ((← (encdec_reg_backwards
                                                                                            mapping54_)), (← (encdec_reg_backwards
                                                                                            mapping55_))) with
                                                                                        | (rs1, rd) =>
                                                                                          (if ((xlen == 64) : Bool)
                                                                                          then
                                                                                            (pure (some
                                                                                                (ADDIW
                                                                                                  (imm, rs1, rd))))
                                                                                          else
                                                                                            (pure none)))
                                                                                    else (pure none)) with
                                                                                  | .some result =>
                                                                                    (pure result)
                                                                                  | none =>
                                                                                    (do
                                                                                      match (← do
                                                                                        let v__146 :=
                                                                                          head_exp_
                                                                                        if (((let mapping58_ : (BitVec 5) :=
                                                                                               (Sail.BitVec.extractLsb
                                                                                                 v__146
                                                                                                 11
                                                                                                 7)
                                                                                             let mapping57_ : (BitVec 5) :=
                                                                                               (Sail.BitVec.extractLsb
                                                                                                 v__146
                                                                                                 19
                                                                                                 15)
                                                                                             let mapping56_ : (BitVec 5) :=
                                                                                               (Sail.BitVec.extractLsb
                                                                                                 v__146
                                                                                                 24
                                                                                                 20)
                                                                                             ((encdec_reg_backwards_matches
                                                                                                 mapping56_) && ((encdec_reg_backwards_matches
                                                                                                   mapping57_) && (encdec_reg_backwards_matches
                                                                                                   mapping58_)))) && (((Sail.BitVec.extractLsb
                                                                                                   v__146
                                                                                                   31
                                                                                                   25) == (0b0000000#7 : (BitVec 7))) && (((Sail.BitVec.extractLsb
                                                                                                     v__146
                                                                                                     14
                                                                                                     12) == (0b000#3 : (BitVec 3))) && ((Sail.BitVec.extractLsb
                                                                                                     v__146
                                                                                                     6
                                                                                                     0) == (0b0111011#7 : (BitVec 7)))))) : Bool)
                                                                                        then
                                                                                          (do
                                                                                            let mapping58_ : (BitVec 5) :=
                                                                                              (Sail.BitVec.extractLsb
                                                                                                v__146
                                                                                                11 7)
                                                                                            let mapping57_ : (BitVec 5) :=
                                                                                              (Sail.BitVec.extractLsb
                                                                                                v__146
                                                                                                19
                                                                                                15)
                                                                                            let mapping56_ : (BitVec 5) :=
                                                                                              (Sail.BitVec.extractLsb
                                                                                                v__146
                                                                                                24
                                                                                                20)
                                                                                            match ((← (encdec_reg_backwards
                                                                                                mapping56_)), (← (encdec_reg_backwards
                                                                                                mapping57_)), (← (encdec_reg_backwards
                                                                                                mapping58_))) with
                                                                                            | (rs2, rs1, rd) =>
                                                                                              (if ((xlen == 64) : Bool)
                                                                                              then
                                                                                                (pure (some
                                                                                                    (RTYPEW
                                                                                                      (rs2, rs1, rd, ADDW))))
                                                                                              else
                                                                                                (pure none)))
                                                                                        else
                                                                                          (pure none)) with
                                                                                      | .some result =>
                                                                                        (pure result)
                                                                                      | none =>
                                                                                        (do
                                                                                          match (← do
                                                                                            let v__142 :=
                                                                                              head_exp_
                                                                                            if (((let mapping61_ : (BitVec 5) :=
                                                                                                   (Sail.BitVec.extractLsb
                                                                                                     v__142
                                                                                                     11
                                                                                                     7)
                                                                                                 let mapping60_ : (BitVec 5) :=
                                                                                                   (Sail.BitVec.extractLsb
                                                                                                     v__142
                                                                                                     19
                                                                                                     15)
                                                                                                 let mapping59_ : (BitVec 5) :=
                                                                                                   (Sail.BitVec.extractLsb
                                                                                                     v__142
                                                                                                     24
                                                                                                     20)
                                                                                                 ((encdec_reg_backwards_matches
                                                                                                     mapping59_) && ((encdec_reg_backwards_matches
                                                                                                       mapping60_) && (encdec_reg_backwards_matches
                                                                                                       mapping61_)))) && (((Sail.BitVec.extractLsb
                                                                                                       v__142
                                                                                                       31
                                                                                                       25) == (0b0100000#7 : (BitVec 7))) && (((Sail.BitVec.extractLsb
                                                                                                         v__142
                                                                                                         14
                                                                                                         12) == (0b000#3 : (BitVec 3))) && ((Sail.BitVec.extractLsb
                                                                                                         v__142
                                                                                                         6
                                                                                                         0) == (0b0111011#7 : (BitVec 7)))))) : Bool)
                                                                                            then
                                                                                              (do
                                                                                                let mapping61_ : (BitVec 5) :=
                                                                                                  (Sail.BitVec.extractLsb
                                                                                                    v__142
                                                                                                    11
                                                                                                    7)
                                                                                                let mapping60_ : (BitVec 5) :=
                                                                                                  (Sail.BitVec.extractLsb
                                                                                                    v__142
                                                                                                    19
                                                                                                    15)
                                                                                                let mapping59_ : (BitVec 5) :=
                                                                                                  (Sail.BitVec.extractLsb
                                                                                                    v__142
                                                                                                    24
                                                                                                    20)
                                                                                                match ((← (encdec_reg_backwards
                                                                                                    mapping59_)), (← (encdec_reg_backwards
                                                                                                    mapping60_)), (← (encdec_reg_backwards
                                                                                                    mapping61_))) with
                                                                                                | (rs2, rs1, rd) =>
                                                                                                  (if ((xlen == 64) : Bool)
                                                                                                  then
                                                                                                    (pure (some
                                                                                                        (RTYPEW
                                                                                                          (rs2, rs1, rd, SUBW))))
                                                                                                  else
                                                                                                    (pure none)))
                                                                                            else
                                                                                              (pure none)) with
                                                                                          | .some result =>
                                                                                            (pure result)
                                                                                          | none =>
                                                                                            (do
                                                                                              match (← do
                                                                                                let v__138 :=
                                                                                                  head_exp_
                                                                                                if (((let mapping64_ : (BitVec 5) :=
                                                                                                       (Sail.BitVec.extractLsb
                                                                                                         v__138
                                                                                                         11
                                                                                                         7)
                                                                                                     let mapping63_ : (BitVec 5) :=
                                                                                                       (Sail.BitVec.extractLsb
                                                                                                         v__138
                                                                                                         19
                                                                                                         15)
                                                                                                     let mapping62_ : (BitVec 5) :=
                                                                                                       (Sail.BitVec.extractLsb
                                                                                                         v__138
                                                                                                         24
                                                                                                         20)
                                                                                                     ((encdec_reg_backwards_matches
                                                                                                         mapping62_) && ((encdec_reg_backwards_matches
                                                                                                           mapping63_) && (encdec_reg_backwards_matches
                                                                                                           mapping64_)))) && (((Sail.BitVec.extractLsb
                                                                                                           v__138
                                                                                                           31
                                                                                                           25) == (0b0000000#7 : (BitVec 7))) && (((Sail.BitVec.extractLsb
                                                                                                             v__138
                                                                                                             14
                                                                                                             12) == (0b001#3 : (BitVec 3))) && ((Sail.BitVec.extractLsb
                                                                                                             v__138
                                                                                                             6
                                                                                                             0) == (0b0111011#7 : (BitVec 7)))))) : Bool)
                                                                                                then
                                                                                                  (do
                                                                                                    let mapping64_ : (BitVec 5) :=
                                                                                                      (Sail.BitVec.extractLsb
                                                                                                        v__138
                                                                                                        11
                                                                                                        7)
                                                                                                    let mapping63_ : (BitVec 5) :=
                                                                                                      (Sail.BitVec.extractLsb
                                                                                                        v__138
                                                                                                        19
                                                                                                        15)
                                                                                                    let mapping62_ : (BitVec 5) :=
                                                                                                      (Sail.BitVec.extractLsb
                                                                                                        v__138
                                                                                                        24
                                                                                                        20)
                                                                                                    match ((← (encdec_reg_backwards
                                                                                                        mapping62_)), (← (encdec_reg_backwards
                                                                                                        mapping63_)), (← (encdec_reg_backwards
                                                                                                        mapping64_))) with
                                                                                                    | (rs2, rs1, rd) =>
                                                                                                      (if ((xlen == 64) : Bool)
                                                                                                      then
                                                                                                        (pure (some
                                                                                                            (RTYPEW
                                                                                                              (rs2, rs1, rd, SLLW))))
                                                                                                      else
                                                                                                        (pure none)))
                                                                                                else
                                                                                                  (pure none)) with
                                                                                              | .some result =>
                                                                                                (pure result)
                                                                                              | none =>
                                                                                                (do
                                                                                                  match (← do
                                                                                                    let v__134 :=
                                                                                                      head_exp_
                                                                                                    if (((let mapping67_ : (BitVec 5) :=
                                                                                                           (Sail.BitVec.extractLsb
                                                                                                             v__134
                                                                                                             11
                                                                                                             7)
                                                                                                         let mapping66_ : (BitVec 5) :=
                                                                                                           (Sail.BitVec.extractLsb
                                                                                                             v__134
                                                                                                             19
                                                                                                             15)
                                                                                                         let mapping65_ : (BitVec 5) :=
                                                                                                           (Sail.BitVec.extractLsb
                                                                                                             v__134
                                                                                                             24
                                                                                                             20)
                                                                                                         ((encdec_reg_backwards_matches
                                                                                                             mapping65_) && ((encdec_reg_backwards_matches
                                                                                                               mapping66_) && (encdec_reg_backwards_matches
                                                                                                               mapping67_)))) && (((Sail.BitVec.extractLsb
                                                                                                               v__134
                                                                                                               31
                                                                                                               25) == (0b0000000#7 : (BitVec 7))) && (((Sail.BitVec.extractLsb
                                                                                                                 v__134
                                                                                                                 14
                                                                                                                 12) == (0b101#3 : (BitVec 3))) && ((Sail.BitVec.extractLsb
                                                                                                                 v__134
                                                                                                                 6
                                                                                                                 0) == (0b0111011#7 : (BitVec 7)))))) : Bool)
                                                                                                    then
                                                                                                      (do
                                                                                                        let mapping67_ : (BitVec 5) :=
                                                                                                          (Sail.BitVec.extractLsb
                                                                                                            v__134
                                                                                                            11
                                                                                                            7)
                                                                                                        let mapping66_ : (BitVec 5) :=
                                                                                                          (Sail.BitVec.extractLsb
                                                                                                            v__134
                                                                                                            19
                                                                                                            15)
                                                                                                        let mapping65_ : (BitVec 5) :=
                                                                                                          (Sail.BitVec.extractLsb
                                                                                                            v__134
                                                                                                            24
                                                                                                            20)
                                                                                                        match ((← (encdec_reg_backwards
                                                                                                            mapping65_)), (← (encdec_reg_backwards
                                                                                                            mapping66_)), (← (encdec_reg_backwards
                                                                                                            mapping67_))) with
                                                                                                        | (rs2, rs1, rd) =>
                                                                                                          (if ((xlen == 64) : Bool)
                                                                                                          then
                                                                                                            (pure (some
                                                                                                                (RTYPEW
                                                                                                                  (rs2, rs1, rd, SRLW))))
                                                                                                          else
                                                                                                            (pure none)))
                                                                                                    else
                                                                                                      (pure none)) with
                                                                                                  | .some result =>
                                                                                                    (pure result)
                                                                                                  | none =>
                                                                                                    (do
                                                                                                      match (← do
                                                                                                        let v__130 :=
                                                                                                          head_exp_
                                                                                                        if (((let mapping70_ : (BitVec 5) :=
                                                                                                               (Sail.BitVec.extractLsb
                                                                                                                 v__130
                                                                                                                 11
                                                                                                                 7)
                                                                                                             let mapping69_ : (BitVec 5) :=
                                                                                                               (Sail.BitVec.extractLsb
                                                                                                                 v__130
                                                                                                                 19
                                                                                                                 15)
                                                                                                             let mapping68_ : (BitVec 5) :=
                                                                                                               (Sail.BitVec.extractLsb
                                                                                                                 v__130
                                                                                                                 24
                                                                                                                 20)
                                                                                                             ((encdec_reg_backwards_matches
                                                                                                                 mapping68_) && ((encdec_reg_backwards_matches
                                                                                                                   mapping69_) && (encdec_reg_backwards_matches
                                                                                                                   mapping70_)))) && (((Sail.BitVec.extractLsb
                                                                                                                   v__130
                                                                                                                   31
                                                                                                                   25) == (0b0100000#7 : (BitVec 7))) && (((Sail.BitVec.extractLsb
                                                                                                                     v__130
                                                                                                                     14
                                                                                                                     12) == (0b101#3 : (BitVec 3))) && ((Sail.BitVec.extractLsb
                                                                                                                     v__130
                                                                                                                     6
                                                                                                                     0) == (0b0111011#7 : (BitVec 7)))))) : Bool)
                                                                                                        then
                                                                                                          (do
                                                                                                            let mapping70_ : (BitVec 5) :=
                                                                                                              (Sail.BitVec.extractLsb
                                                                                                                v__130
                                                                                                                11
                                                                                                                7)
                                                                                                            let mapping69_ : (BitVec 5) :=
                                                                                                              (Sail.BitVec.extractLsb
                                                                                                                v__130
                                                                                                                19
                                                                                                                15)
                                                                                                            let mapping68_ : (BitVec 5) :=
                                                                                                              (Sail.BitVec.extractLsb
                                                                                                                v__130
                                                                                                                24
                                                                                                                20)
                                                                                                            match ((← (encdec_reg_backwards
                                                                                                                mapping68_)), (← (encdec_reg_backwards
                                                                                                                mapping69_)), (← (encdec_reg_backwards
                                                                                                                mapping70_))) with
                                                                                                            | (rs2, rs1, rd) =>
                                                                                                              (if ((xlen == 64) : Bool)
                                                                                                              then
                                                                                                                (pure (some
                                                                                                                    (RTYPEW
                                                                                                                      (rs2, rs1, rd, SRAW))))
                                                                                                              else
                                                                                                                (pure none)))
                                                                                                        else
                                                                                                          (pure none)) with
                                                                                                      | .some result =>
                                                                                                        (pure result)
                                                                                                      | none =>
                                                                                                        (do
                                                                                                          match (← do
                                                                                                            let v__126 :=
                                                                                                              head_exp_
                                                                                                            if (((let mapping72_ : (BitVec 5) :=
                                                                                                                   (Sail.BitVec.extractLsb
                                                                                                                     v__126
                                                                                                                     11
                                                                                                                     7)
                                                                                                                 let mapping71_ : (BitVec 5) :=
                                                                                                                   (Sail.BitVec.extractLsb
                                                                                                                     v__126
                                                                                                                     19
                                                                                                                     15)
                                                                                                                 ((encdec_reg_backwards_matches
                                                                                                                     mapping71_) && (encdec_reg_backwards_matches
                                                                                                                     mapping72_))) && (((Sail.BitVec.extractLsb
                                                                                                                       v__126
                                                                                                                       31
                                                                                                                       25) == (0b0000000#7 : (BitVec 7))) && (((Sail.BitVec.extractLsb
                                                                                                                         v__126
                                                                                                                         14
                                                                                                                         12) == (0b001#3 : (BitVec 3))) && ((Sail.BitVec.extractLsb
                                                                                                                         v__126
                                                                                                                         6
                                                                                                                         0) == (0b0011011#7 : (BitVec 7)))))) : Bool)
                                                                                                            then
                                                                                                              (do
                                                                                                                let shamt : (BitVec 5) :=
                                                                                                                  (Sail.BitVec.extractLsb
                                                                                                                    v__126
                                                                                                                    24
                                                                                                                    20)
                                                                                                                let mapping72_ : (BitVec 5) :=
                                                                                                                  (Sail.BitVec.extractLsb
                                                                                                                    v__126
                                                                                                                    11
                                                                                                                    7)
                                                                                                                let mapping71_ : (BitVec 5) :=
                                                                                                                  (Sail.BitVec.extractLsb
                                                                                                                    v__126
                                                                                                                    19
                                                                                                                    15)
                                                                                                                match ((← (encdec_reg_backwards
                                                                                                                    mapping71_)), (← (encdec_reg_backwards
                                                                                                                    mapping72_))) with
                                                                                                                | (rs1, rd) =>
                                                                                                                  (if ((xlen == 64) : Bool)
                                                                                                                  then
                                                                                                                    (pure (some
                                                                                                                        (SHIFTIWOP
                                                                                                                          (shamt, rs1, rd, SLLIW))))
                                                                                                                  else
                                                                                                                    (pure none)))
                                                                                                            else
                                                                                                              (pure none)) with
                                                                                                          | .some result =>
                                                                                                            (pure result)
                                                                                                          | none =>
                                                                                                            (do
                                                                                                              match (← do
                                                                                                                let v__122 :=
                                                                                                                  head_exp_
                                                                                                                if (((let mapping74_ : (BitVec 5) :=
                                                                                                                       (Sail.BitVec.extractLsb
                                                                                                                         v__122
                                                                                                                         11
                                                                                                                         7)
                                                                                                                     let mapping73_ : (BitVec 5) :=
                                                                                                                       (Sail.BitVec.extractLsb
                                                                                                                         v__122
                                                                                                                         19
                                                                                                                         15)
                                                                                                                     ((encdec_reg_backwards_matches
                                                                                                                         mapping73_) && (encdec_reg_backwards_matches
                                                                                                                         mapping74_))) && (((Sail.BitVec.extractLsb
                                                                                                                           v__122
                                                                                                                           31
                                                                                                                           25) == (0b0000000#7 : (BitVec 7))) && (((Sail.BitVec.extractLsb
                                                                                                                             v__122
                                                                                                                             14
                                                                                                                             12) == (0b101#3 : (BitVec 3))) && ((Sail.BitVec.extractLsb
                                                                                                                             v__122
                                                                                                                             6
                                                                                                                             0) == (0b0011011#7 : (BitVec 7)))))) : Bool)
                                                                                                                then
                                                                                                                  (do
                                                                                                                    let shamt : (BitVec 5) :=
                                                                                                                      (Sail.BitVec.extractLsb
                                                                                                                        v__122
                                                                                                                        24
                                                                                                                        20)
                                                                                                                    let mapping74_ : (BitVec 5) :=
                                                                                                                      (Sail.BitVec.extractLsb
                                                                                                                        v__122
                                                                                                                        11
                                                                                                                        7)
                                                                                                                    let mapping73_ : (BitVec 5) :=
                                                                                                                      (Sail.BitVec.extractLsb
                                                                                                                        v__122
                                                                                                                        19
                                                                                                                        15)
                                                                                                                    match ((← (encdec_reg_backwards
                                                                                                                        mapping73_)), (← (encdec_reg_backwards
                                                                                                                        mapping74_))) with
                                                                                                                    | (rs1, rd) =>
                                                                                                                      (if ((xlen == 64) : Bool)
                                                                                                                      then
                                                                                                                        (pure (some
                                                                                                                            (SHIFTIWOP
                                                                                                                              (shamt, rs1, rd, SRLIW))))
                                                                                                                      else
                                                                                                                        (pure none)))
                                                                                                                else
                                                                                                                  (pure none)) with
                                                                                                              | .some result =>
                                                                                                                (pure result)
                                                                                                              | none =>
                                                                                                                (do
                                                                                                                  match (← do
                                                                                                                    let v__118 :=
                                                                                                                      head_exp_
                                                                                                                    if (((let mapping76_ : (BitVec 5) :=
                                                                                                                           (Sail.BitVec.extractLsb
                                                                                                                             v__118
                                                                                                                             11
                                                                                                                             7)
                                                                                                                         let mapping75_ : (BitVec 5) :=
                                                                                                                           (Sail.BitVec.extractLsb
                                                                                                                             v__118
                                                                                                                             19
                                                                                                                             15)
                                                                                                                         ((encdec_reg_backwards_matches
                                                                                                                             mapping75_) && (encdec_reg_backwards_matches
                                                                                                                             mapping76_))) && (((Sail.BitVec.extractLsb
                                                                                                                               v__118
                                                                                                                               31
                                                                                                                               25) == (0b0100000#7 : (BitVec 7))) && (((Sail.BitVec.extractLsb
                                                                                                                                 v__118
                                                                                                                                 14
                                                                                                                                 12) == (0b101#3 : (BitVec 3))) && ((Sail.BitVec.extractLsb
                                                                                                                                 v__118
                                                                                                                                 6
                                                                                                                                 0) == (0b0011011#7 : (BitVec 7)))))) : Bool)
                                                                                                                    then
                                                                                                                      (do
                                                                                                                        let shamt : (BitVec 5) :=
                                                                                                                          (Sail.BitVec.extractLsb
                                                                                                                            v__118
                                                                                                                            24
                                                                                                                            20)
                                                                                                                        let mapping76_ : (BitVec 5) :=
                                                                                                                          (Sail.BitVec.extractLsb
                                                                                                                            v__118
                                                                                                                            11
                                                                                                                            7)
                                                                                                                        let mapping75_ : (BitVec 5) :=
                                                                                                                          (Sail.BitVec.extractLsb
                                                                                                                            v__118
                                                                                                                            19
                                                                                                                            15)
                                                                                                                        match ((← (encdec_reg_backwards
                                                                                                                            mapping75_)), (← (encdec_reg_backwards
                                                                                                                            mapping76_))) with
                                                                                                                        | (rs1, rd) =>
                                                                                                                          (if ((xlen == 64) : Bool)
                                                                                                                          then
                                                                                                                            (pure (some
                                                                                                                                (SHIFTIWOP
                                                                                                                                  (shamt, rs1, rd, SRAIW))))
                                                                                                                          else
                                                                                                                            (pure none)))
                                                                                                                    else
                                                                                                                      (pure none)) with
                                                                                                                  | .some result =>
                                                                                                                    (pure result)
                                                                                                                  | none =>
                                                                                                                    (do
                                                                                                                      match (← do
                                                                                                                        let v__67 :=
                                                                                                                          head_exp_
                                                                                                                        if ((((Sail.BitVec.extractLsb
                                                                                                                                 v__67
                                                                                                                                 31
                                                                                                                                 28) == (0x0#4 : (BitVec 4))) && ((Sail.BitVec.extractLsb
                                                                                                                                 v__67
                                                                                                                                 19
                                                                                                                                 0) == (0x0000F#20 : (BitVec 20)))) : Bool)
                                                                                                                        then
                                                                                                                          (let succ : (BitVec 4) :=
                                                                                                                            (Sail.BitVec.extractLsb
                                                                                                                              v__67
                                                                                                                              23
                                                                                                                              20)
                                                                                                                          let pred : (BitVec 4) :=
                                                                                                                            (Sail.BitVec.extractLsb
                                                                                                                              v__67
                                                                                                                              27
                                                                                                                              24)
                                                                                                                          (pure (some
                                                                                                                              (FENCE
                                                                                                                                (pred, succ)))))
                                                                                                                        else
                                                                                                                          (do
                                                                                                                            if ((v__67 == (0x8330000F#32 : (BitVec 32))) : Bool)
                                                                                                                            then
                                                                                                                              (pure (some
                                                                                                                                  (FENCE_TSO
                                                                                                                                    ())))
                                                                                                                            else
                                                                                                                              (do
                                                                                                                                if ((v__67 == (0x00000073#32 : (BitVec 32))) : Bool)
                                                                                                                                then
                                                                                                                                  (pure (some
                                                                                                                                      (ECALL
                                                                                                                                        ())))
                                                                                                                                else
                                                                                                                                  (do
                                                                                                                                    if ((v__67 == (0x30200073#32 : (BitVec 32))) : Bool)
                                                                                                                                    then
                                                                                                                                      (pure (some
                                                                                                                                          (MRET
                                                                                                                                            ())))
                                                                                                                                    else
                                                                                                                                      (do
                                                                                                                                        if ((v__67 == (0x10200073#32 : (BitVec 32))) : Bool)
                                                                                                                                        then
                                                                                                                                          (pure (some
                                                                                                                                              (SRET
                                                                                                                                                ())))
                                                                                                                                        else
                                                                                                                                          (do
                                                                                                                                            if ((v__67 == (0x00100073#32 : (BitVec 32))) : Bool)
                                                                                                                                            then
                                                                                                                                              (pure (some
                                                                                                                                                  (EBREAK
                                                                                                                                                    ())))
                                                                                                                                            else
                                                                                                                                              (do
                                                                                                                                                if ((v__67 == (0x10500073#32 : (BitVec 32))) : Bool)
                                                                                                                                                then
                                                                                                                                                  (pure (some
                                                                                                                                                      (WFI
                                                                                                                                                        ())))
                                                                                                                                                else
                                                                                                                                                  (do
                                                                                                                                                    if (((let mapping78_ : (BitVec 5) :=
                                                                                                                                                           (Sail.BitVec.extractLsb
                                                                                                                                                             v__67
                                                                                                                                                             19
                                                                                                                                                             15)
                                                                                                                                                         let mapping77_ : (BitVec 5) :=
                                                                                                                                                           (Sail.BitVec.extractLsb
                                                                                                                                                             v__67
                                                                                                                                                             24
                                                                                                                                                             20)
                                                                                                                                                         ((encdec_reg_backwards_matches
                                                                                                                                                             mapping77_) && (encdec_reg_backwards_matches
                                                                                                                                                             mapping78_))) && (((Sail.BitVec.extractLsb
                                                                                                                                                               v__67
                                                                                                                                                               31
                                                                                                                                                               25) == (0b0001001#7 : (BitVec 7))) && ((Sail.BitVec.extractLsb
                                                                                                                                                               v__67
                                                                                                                                                               14
                                                                                                                                                               0) == (0b000000001110011#15 : (BitVec 15))))) : Bool)
                                                                                                                                                    then
                                                                                                                                                      (do
                                                                                                                                                        let mapping78_ : (BitVec 5) :=
                                                                                                                                                          (Sail.BitVec.extractLsb
                                                                                                                                                            v__67
                                                                                                                                                            19
                                                                                                                                                            15)
                                                                                                                                                        let mapping77_ : (BitVec 5) :=
                                                                                                                                                          (Sail.BitVec.extractLsb
                                                                                                                                                            v__67
                                                                                                                                                            24
                                                                                                                                                            20)
                                                                                                                                                        match ((← (encdec_reg_backwards
                                                                                                                                                            mapping77_)), (← (encdec_reg_backwards
                                                                                                                                                            mapping78_))) with
                                                                                                                                                        | (rs2, rs1) =>
                                                                                                                                                          (do
                                                                                                                                                            if (((← (virtual_memory_supported
                                                                                                                                                                     ())) || (not
                                                                                                                                                                   (true : Bool))) : Bool)
                                                                                                                                                            then
                                                                                                                                                              (pure (some
                                                                                                                                                                  (SFENCE_VMA
                                                                                                                                                                    (rs1, rs2))))
                                                                                                                                                            else
                                                                                                                                                              (pure none)))
                                                                                                                                                    else
                                                                                                                                                      (pure none))))))))) with
                                                                                                                      | .some result =>
                                                                                                                        (pure result)
                                                                                                                      | none =>
                                                                                                                        (do
                                                                                                                          match (← do
                                                                                                                            let v__64 :=
                                                                                                                              head_exp_
                                                                                                                            if (((let mapping80_ : (BitVec 5) :=
                                                                                                                                   (Sail.BitVec.extractLsb
                                                                                                                                     v__64
                                                                                                                                     11
                                                                                                                                     7)
                                                                                                                                 let mapping79_ : (BitVec 5) :=
                                                                                                                                   (Sail.BitVec.extractLsb
                                                                                                                                     v__64
                                                                                                                                     19
                                                                                                                                     15)
                                                                                                                                 ((encdec_reg_backwards_matches
                                                                                                                                     mapping79_) && (encdec_reg_backwards_matches
                                                                                                                                     mapping80_))) && (((Sail.BitVec.extractLsb
                                                                                                                                       v__64
                                                                                                                                       14
                                                                                                                                       12) == (0b000#3 : (BitVec 3))) && ((Sail.BitVec.extractLsb
                                                                                                                                       v__64
                                                                                                                                       6
                                                                                                                                       0) == (0b0001111#7 : (BitVec 7))))) : Bool)
                                                                                                                            then
                                                                                                                              (do
                                                                                                                                let fm : (BitVec 4) :=
                                                                                                                                  (Sail.BitVec.extractLsb
                                                                                                                                    v__64
                                                                                                                                    31
                                                                                                                                    28)
                                                                                                                                let succ : (BitVec 4) :=
                                                                                                                                  (Sail.BitVec.extractLsb
                                                                                                                                    v__64
                                                                                                                                    23
                                                                                                                                    20)
                                                                                                                                let pred : (BitVec 4) :=
                                                                                                                                  (Sail.BitVec.extractLsb
                                                                                                                                    v__64
                                                                                                                                    27
                                                                                                                                    24)
                                                                                                                                let mapping80_ : (BitVec 5) :=
                                                                                                                                  (Sail.BitVec.extractLsb
                                                                                                                                    v__64
                                                                                                                                    11
                                                                                                                                    7)
                                                                                                                                let mapping79_ : (BitVec 5) :=
                                                                                                                                  (Sail.BitVec.extractLsb
                                                                                                                                    v__64
                                                                                                                                    19
                                                                                                                                    15)
                                                                                                                                let fm : (BitVec 4) :=
                                                                                                                                  (Sail.BitVec.extractLsb
                                                                                                                                    v__64
                                                                                                                                    31
                                                                                                                                    28)
                                                                                                                                match ((← (encdec_reg_backwards
                                                                                                                                    mapping79_)), (← (encdec_reg_backwards
                                                                                                                                    mapping80_))) with
                                                                                                                                | (rs, rd) =>
                                                                                                                                  (if ((((fm != 0b0000#4) && (fm != 0b1000#4)) || ((bne
                                                                                                                                           rs
                                                                                                                                           zreg) || (bne
                                                                                                                                           rd
                                                                                                                                           zreg))) : Bool)
                                                                                                                                  then
                                                                                                                                    (pure (some
                                                                                                                                        (FENCE_RESERVED
                                                                                                                                          (fm, pred, succ, rs, rd))))
                                                                                                                                  else
                                                                                                                                    (pure none)))
                                                                                                                            else
                                                                                                                              (pure none)) with
                                                                                                                          | .some result =>
                                                                                                                            (pure result)
                                                                                                                          | none =>
                                                                                                                            (do
                                                                                                                              match (← do
                                                                                                                                let v__61 :=
                                                                                                                                  head_exp_
                                                                                                                                if (((let mapping82_ : (BitVec 5) :=
                                                                                                                                       (Sail.BitVec.extractLsb
                                                                                                                                         v__61
                                                                                                                                         11
                                                                                                                                         7)
                                                                                                                                     let mapping81_ : (BitVec 5) :=
                                                                                                                                       (Sail.BitVec.extractLsb
                                                                                                                                         v__61
                                                                                                                                         19
                                                                                                                                         15)
                                                                                                                                     ((encdec_reg_backwards_matches
                                                                                                                                         mapping81_) && (encdec_reg_backwards_matches
                                                                                                                                         mapping82_))) && (((Sail.BitVec.extractLsb
                                                                                                                                           v__61
                                                                                                                                           14
                                                                                                                                           12) == (0b001#3 : (BitVec 3))) && ((Sail.BitVec.extractLsb
                                                                                                                                           v__61
                                                                                                                                           6
                                                                                                                                           0) == (0b0001111#7 : (BitVec 7))))) : Bool)
                                                                                                                                then
                                                                                                                                  (do
                                                                                                                                    let imm : (BitVec 12) :=
                                                                                                                                      (Sail.BitVec.extractLsb
                                                                                                                                        v__61
                                                                                                                                        31
                                                                                                                                        20)
                                                                                                                                    let mapping82_ : (BitVec 5) :=
                                                                                                                                      (Sail.BitVec.extractLsb
                                                                                                                                        v__61
                                                                                                                                        11
                                                                                                                                        7)
                                                                                                                                    let mapping81_ : (BitVec 5) :=
                                                                                                                                      (Sail.BitVec.extractLsb
                                                                                                                                        v__61
                                                                                                                                        19
                                                                                                                                        15)
                                                                                                                                    let imm : (BitVec 12) :=
                                                                                                                                      (Sail.BitVec.extractLsb
                                                                                                                                        v__61
                                                                                                                                        31
                                                                                                                                        20)
                                                                                                                                    match ((← (encdec_reg_backwards
                                                                                                                                        mapping81_)), (← (encdec_reg_backwards
                                                                                                                                        mapping82_))) with
                                                                                                                                    | (rs, rd) =>
                                                                                                                                      (if (((imm != 0b000000000000#12) || ((bne
                                                                                                                                               rs
                                                                                                                                               zreg) || (bne
                                                                                                                                               rd
                                                                                                                                               zreg))) : Bool)
                                                                                                                                      then
                                                                                                                                        (pure (some
                                                                                                                                            (FENCEI_RESERVED
                                                                                                                                              (imm, rs, rd))))
                                                                                                                                      else
                                                                                                                                        (pure none)))
                                                                                                                                else
                                                                                                                                  (pure none)) with
                                                                                                                              | .some result =>
                                                                                                                                (pure result)
                                                                                                                              | none =>
                                                                                                                                (do
                                                                                                                                  match (← do
                                                                                                                                    let v__59 :=
                                                                                                                                      head_exp_
                                                                                                                                    if (((let mapping83_ : (BitVec 5) :=
                                                                                                                                           (Sail.BitVec.extractLsb
                                                                                                                                             v__59
                                                                                                                                             31
                                                                                                                                             27)
                                                                                                                                         let mapping89_ : (BitVec 5) :=
                                                                                                                                           (Sail.BitVec.extractLsb
                                                                                                                                             v__59
                                                                                                                                             11
                                                                                                                                             7)
                                                                                                                                         let mapping88_ : (BitVec 3) :=
                                                                                                                                           (Sail.BitVec.extractLsb
                                                                                                                                             v__59
                                                                                                                                             14
                                                                                                                                             12)
                                                                                                                                         let mapping87_ : (BitVec 5) :=
                                                                                                                                           (Sail.BitVec.extractLsb
                                                                                                                                             v__59
                                                                                                                                             19
                                                                                                                                             15)
                                                                                                                                         let mapping86_ : (BitVec 5) :=
                                                                                                                                           (Sail.BitVec.extractLsb
                                                                                                                                             v__59
                                                                                                                                             24
                                                                                                                                             20)
                                                                                                                                         let mapping85_ : (BitVec 1) :=
                                                                                                                                           (Sail.BitVec.extractLsb
                                                                                                                                             v__59
                                                                                                                                             25
                                                                                                                                             25)
                                                                                                                                         let mapping84_ : (BitVec 1) :=
                                                                                                                                           (Sail.BitVec.extractLsb
                                                                                                                                             v__59
                                                                                                                                             26
                                                                                                                                             26)
                                                                                                                                         let mapping83_ : (BitVec 5) :=
                                                                                                                                           (Sail.BitVec.extractLsb
                                                                                                                                             v__59
                                                                                                                                             31
                                                                                                                                             27)
                                                                                                                                         ((encdec_amoop_backwards_matches
                                                                                                                                             mapping83_) && ((bool_bits_backwards_matches
                                                                                                                                               mapping84_) && ((bool_bits_backwards_matches
                                                                                                                                                 mapping85_) && ((encdec_reg_backwards_matches
                                                                                                                                                   mapping86_) && ((encdec_reg_backwards_matches
                                                                                                                                                     mapping87_) && ((width_enc_wide_backwards_matches
                                                                                                                                                       mapping88_) && (encdec_reg_backwards_matches
                                                                                                                                                       mapping89_)))))))) && ((Sail.BitVec.extractLsb
                                                                                                                                             v__59
                                                                                                                                             6
                                                                                                                                             0) == (0b0101111#7 : (BitVec 7)))) : Bool)
                                                                                                                                    then
                                                                                                                                      (do
                                                                                                                                        let mapping83_ : (BitVec 5) :=
                                                                                                                                          (Sail.BitVec.extractLsb
                                                                                                                                            v__59
                                                                                                                                            31
                                                                                                                                            27)
                                                                                                                                        let mapping89_ : (BitVec 5) :=
                                                                                                                                          (Sail.BitVec.extractLsb
                                                                                                                                            v__59
                                                                                                                                            11
                                                                                                                                            7)
                                                                                                                                        let mapping88_ : (BitVec 3) :=
                                                                                                                                          (Sail.BitVec.extractLsb
                                                                                                                                            v__59
                                                                                                                                            14
                                                                                                                                            12)
                                                                                                                                        let mapping87_ : (BitVec 5) :=
                                                                                                                                          (Sail.BitVec.extractLsb
                                                                                                                                            v__59
                                                                                                                                            19
                                                                                                                                            15)
                                                                                                                                        let mapping86_ : (BitVec 5) :=
                                                                                                                                          (Sail.BitVec.extractLsb
                                                                                                                                            v__59
                                                                                                                                            24
                                                                                                                                            20)
                                                                                                                                        let mapping85_ : (BitVec 1) :=
                                                                                                                                          (Sail.BitVec.extractLsb
                                                                                                                                            v__59
                                                                                                                                            25
                                                                                                                                            25)
                                                                                                                                        let mapping84_ : (BitVec 1) :=
                                                                                                                                          (Sail.BitVec.extractLsb
                                                                                                                                            v__59
                                                                                                                                            26
                                                                                                                                            26)
                                                                                                                                        let mapping83_ : (BitVec 5) :=
                                                                                                                                          (Sail.BitVec.extractLsb
                                                                                                                                            v__59
                                                                                                                                            31
                                                                                                                                            27)
                                                                                                                                        match ((← (encdec_amoop_backwards
                                                                                                                                            mapping83_)), (bool_bits_backwards
                                                                                                                                          mapping84_), (bool_bits_backwards
                                                                                                                                          mapping85_), (← (encdec_reg_backwards
                                                                                                                                            mapping86_)), (← (encdec_reg_backwards
                                                                                                                                            mapping87_)), (← (width_enc_wide_backwards
                                                                                                                                            mapping88_)), (← (encdec_reg_backwards
                                                                                                                                            mapping89_))) with
                                                                                                                                        | (op, aq, rl, rs2, rs1, size, rd) =>
                                                                                                                                          (do
                                                                                                                                            if ((← (amo_encoding_valid
                                                                                                                                                   size
                                                                                                                                                   op
                                                                                                                                                   rs2
                                                                                                                                                   rd)) : Bool)
                                                                                                                                            then
                                                                                                                                              (pure (some
                                                                                                                                                  (AMO
                                                                                                                                                    (op, aq, rl, rs2, rs1, size, rd))))
                                                                                                                                            else
                                                                                                                                              (pure none)))
                                                                                                                                    else
                                                                                                                                      (pure none)) with
                                                                                                                                  | .some result =>
                                                                                                                                    (pure result)
                                                                                                                                  | none =>
                                                                                                                                    (do
                                                                                                                                      match (← do
                                                                                                                                        let v__54 :=
                                                                                                                                          head_exp_
                                                                                                                                        if (((let mapping94_ : (BitVec 5) :=
                                                                                                                                               (Sail.BitVec.extractLsb
                                                                                                                                                 v__54
                                                                                                                                                 11
                                                                                                                                                 7)
                                                                                                                                             let mapping93_ : (BitVec 2) :=
                                                                                                                                               (Sail.BitVec.extractLsb
                                                                                                                                                 v__54
                                                                                                                                                 13
                                                                                                                                                 12)
                                                                                                                                             let mapping92_ : (BitVec 5) :=
                                                                                                                                               (Sail.BitVec.extractLsb
                                                                                                                                                 v__54
                                                                                                                                                 19
                                                                                                                                                 15)
                                                                                                                                             let mapping91_ : (BitVec 1) :=
                                                                                                                                               (Sail.BitVec.extractLsb
                                                                                                                                                 v__54
                                                                                                                                                 25
                                                                                                                                                 25)
                                                                                                                                             let mapping90_ : (BitVec 1) :=
                                                                                                                                               (Sail.BitVec.extractLsb
                                                                                                                                                 v__54
                                                                                                                                                 26
                                                                                                                                                 26)
                                                                                                                                             ((bool_bits_backwards_matches
                                                                                                                                                 mapping90_) && ((bool_bits_backwards_matches
                                                                                                                                                   mapping91_) && ((encdec_reg_backwards_matches
                                                                                                                                                     mapping92_) && ((width_enc_backwards_matches
                                                                                                                                                       mapping93_) && (encdec_reg_backwards_matches
                                                                                                                                                       mapping94_)))))) && (((Sail.BitVec.extractLsb
                                                                                                                                                   v__54
                                                                                                                                                   31
                                                                                                                                                   27) == (0b00010#5 : (BitVec 5))) && (((Sail.BitVec.extractLsb
                                                                                                                                                     v__54
                                                                                                                                                     24
                                                                                                                                                     20) == (0b00000#5 : (BitVec 5))) && (((Sail.BitVec.extractLsb
                                                                                                                                                       v__54
                                                                                                                                                       14
                                                                                                                                                       14) == (0#1 : (BitVec 1))) && ((Sail.BitVec.extractLsb
                                                                                                                                                       v__54
                                                                                                                                                       6
                                                                                                                                                       0) == (0b0101111#7 : (BitVec 7))))))) : Bool)
                                                                                                                                        then
                                                                                                                                          (do
                                                                                                                                            let mapping94_ : (BitVec 5) :=
                                                                                                                                              (Sail.BitVec.extractLsb
                                                                                                                                                v__54
                                                                                                                                                11
                                                                                                                                                7)
                                                                                                                                            let mapping93_ : (BitVec 2) :=
                                                                                                                                              (Sail.BitVec.extractLsb
                                                                                                                                                v__54
                                                                                                                                                13
                                                                                                                                                12)
                                                                                                                                            let mapping92_ : (BitVec 5) :=
                                                                                                                                              (Sail.BitVec.extractLsb
                                                                                                                                                v__54
                                                                                                                                                19
                                                                                                                                                15)
                                                                                                                                            let mapping91_ : (BitVec 1) :=
                                                                                                                                              (Sail.BitVec.extractLsb
                                                                                                                                                v__54
                                                                                                                                                25
                                                                                                                                                25)
                                                                                                                                            let mapping90_ : (BitVec 1) :=
                                                                                                                                              (Sail.BitVec.extractLsb
                                                                                                                                                v__54
                                                                                                                                                26
                                                                                                                                                26)
                                                                                                                                            match ((bool_bits_backwards
                                                                                                                                              mapping90_), (bool_bits_backwards
                                                                                                                                              mapping91_), (← (encdec_reg_backwards
                                                                                                                                                mapping92_)), (width_enc_backwards
                                                                                                                                              mapping93_), (← (encdec_reg_backwards
                                                                                                                                                mapping94_))) with
                                                                                                                                            | (aq, rl, rs1, width, rd) =>
                                                                                                                                              (do
                                                                                                                                                if (((← (currentlyEnabled
                                                                                                                                                         Ext_Zalrsc)) && (lrsc_width_valid
                                                                                                                                                       width)) : Bool)
                                                                                                                                                then
                                                                                                                                                  (pure (some
                                                                                                                                                      (LOADRES
                                                                                                                                                        (aq, rl, rs1, width, rd))))
                                                                                                                                                else
                                                                                                                                                  (pure none)))
                                                                                                                                        else
                                                                                                                                          (pure none)) with
                                                                                                                                      | .some result =>
                                                                                                                                        (pure result)
                                                                                                                                      | none =>
                                                                                                                                        (do
                                                                                                                                          match (← do
                                                                                                                                            let v__50 :=
                                                                                                                                              head_exp_
                                                                                                                                            if (((let mapping99_ : (BitVec 2) :=
                                                                                                                                                   (Sail.BitVec.extractLsb
                                                                                                                                                     v__50
                                                                                                                                                     13
                                                                                                                                                     12)
                                                                                                                                                 let mapping98_ : (BitVec 5) :=
                                                                                                                                                   (Sail.BitVec.extractLsb
                                                                                                                                                     v__50
                                                                                                                                                     19
                                                                                                                                                     15)
                                                                                                                                                 let mapping97_ : (BitVec 5) :=
                                                                                                                                                   (Sail.BitVec.extractLsb
                                                                                                                                                     v__50
                                                                                                                                                     24
                                                                                                                                                     20)
                                                                                                                                                 let mapping96_ : (BitVec 1) :=
                                                                                                                                                   (Sail.BitVec.extractLsb
                                                                                                                                                     v__50
                                                                                                                                                     25
                                                                                                                                                     25)
                                                                                                                                                 let mapping95_ : (BitVec 1) :=
                                                                                                                                                   (Sail.BitVec.extractLsb
                                                                                                                                                     v__50
                                                                                                                                                     26
                                                                                                                                                     26)
                                                                                                                                                 let mapping100_ : (BitVec 5) :=
                                                                                                                                                   (Sail.BitVec.extractLsb
                                                                                                                                                     v__50
                                                                                                                                                     11
                                                                                                                                                     7)
                                                                                                                                                 ((bool_bits_backwards_matches
                                                                                                                                                     mapping95_) && ((bool_bits_backwards_matches
                                                                                                                                                       mapping96_) && ((encdec_reg_backwards_matches
                                                                                                                                                         mapping97_) && ((encdec_reg_backwards_matches
                                                                                                                                                           mapping98_) && ((width_enc_backwards_matches
                                                                                                                                                             mapping99_) && (encdec_reg_backwards_matches
                                                                                                                                                             mapping100_))))))) && (((Sail.BitVec.extractLsb
                                                                                                                                                       v__50
                                                                                                                                                       31
                                                                                                                                                       27) == (0b00011#5 : (BitVec 5))) && (((Sail.BitVec.extractLsb
                                                                                                                                                         v__50
                                                                                                                                                         14
                                                                                                                                                         14) == (0#1 : (BitVec 1))) && ((Sail.BitVec.extractLsb
                                                                                                                                                         v__50
                                                                                                                                                         6
                                                                                                                                                         0) == (0b0101111#7 : (BitVec 7)))))) : Bool)
                                                                                                                                            then
                                                                                                                                              (do
                                                                                                                                                let mapping99_ : (BitVec 2) :=
                                                                                                                                                  (Sail.BitVec.extractLsb
                                                                                                                                                    v__50
                                                                                                                                                    13
                                                                                                                                                    12)
                                                                                                                                                let mapping98_ : (BitVec 5) :=
                                                                                                                                                  (Sail.BitVec.extractLsb
                                                                                                                                                    v__50
                                                                                                                                                    19
                                                                                                                                                    15)
                                                                                                                                                let mapping97_ : (BitVec 5) :=
                                                                                                                                                  (Sail.BitVec.extractLsb
                                                                                                                                                    v__50
                                                                                                                                                    24
                                                                                                                                                    20)
                                                                                                                                                let mapping96_ : (BitVec 1) :=
                                                                                                                                                  (Sail.BitVec.extractLsb
                                                                                                                                                    v__50
                                                                                                                                                    25
                                                                                                                                                    25)
                                                                                                                                                let mapping95_ : (BitVec 1) :=
                                                                                                                                                  (Sail.BitVec.extractLsb
                                                                                                                                                    v__50
                                                                                                                                                    26
                                                                                                                                                    26)
                                                                                                                                                let mapping100_ : (BitVec 5) :=
                                                                                                                                                  (Sail.BitVec.extractLsb
                                                                                                                                                    v__50
                                                                                                                                                    11
                                                                                                                                                    7)
                                                                                                                                                match ((bool_bits_backwards
                                                                                                                                                  mapping95_), (bool_bits_backwards
                                                                                                                                                  mapping96_), (← (encdec_reg_backwards
                                                                                                                                                    mapping97_)), (← (encdec_reg_backwards
                                                                                                                                                    mapping98_)), (width_enc_backwards
                                                                                                                                                  mapping99_), (← (encdec_reg_backwards
                                                                                                                                                    mapping100_))) with
                                                                                                                                                | (aq, rl, rs2, rs1, width, rd) =>
                                                                                                                                                  (do
                                                                                                                                                    if (((← (currentlyEnabled
                                                                                                                                                             Ext_Zalrsc)) && (lrsc_width_valid
                                                                                                                                                           width)) : Bool)
                                                                                                                                                    then
                                                                                                                                                      (pure (some
                                                                                                                                                          (STORECON
                                                                                                                                                            (aq, rl, rs2, rs1, width, rd))))
                                                                                                                                                    else
                                                                                                                                                      (pure none)))
                                                                                                                                            else
                                                                                                                                              (pure none)) with
                                                                                                                                          | .some result =>
                                                                                                                                            (pure result)
                                                                                                                                          | none =>
                                                                                                                                            (do
                                                                                                                                              match (← do
                                                                                                                                                let v__47 :=
                                                                                                                                                  head_exp_
                                                                                                                                                if (((let mapping104_ : (BitVec 5) :=
                                                                                                                                                       (Sail.BitVec.extractLsb
                                                                                                                                                         v__47
                                                                                                                                                         11
                                                                                                                                                         7)
                                                                                                                                                     let mapping103_ : (BitVec 3) :=
                                                                                                                                                       (Sail.BitVec.extractLsb
                                                                                                                                                         v__47
                                                                                                                                                         14
                                                                                                                                                         12)
                                                                                                                                                     let mapping102_ : (BitVec 5) :=
                                                                                                                                                       (Sail.BitVec.extractLsb
                                                                                                                                                         v__47
                                                                                                                                                         19
                                                                                                                                                         15)
                                                                                                                                                     let mapping101_ : (BitVec 5) :=
                                                                                                                                                       (Sail.BitVec.extractLsb
                                                                                                                                                         v__47
                                                                                                                                                         24
                                                                                                                                                         20)
                                                                                                                                                     ((encdec_reg_backwards_matches
                                                                                                                                                         mapping101_) && ((encdec_reg_backwards_matches
                                                                                                                                                           mapping102_) && ((encdec_mul_op_backwards_matches
                                                                                                                                                             mapping103_) && (encdec_reg_backwards_matches
                                                                                                                                                             mapping104_))))) && (((Sail.BitVec.extractLsb
                                                                                                                                                           v__47
                                                                                                                                                           31
                                                                                                                                                           25) == (0b0000001#7 : (BitVec 7))) && ((Sail.BitVec.extractLsb
                                                                                                                                                           v__47
                                                                                                                                                           6
                                                                                                                                                           0) == (0b0110011#7 : (BitVec 7))))) : Bool)
                                                                                                                                                then
                                                                                                                                                  (do
                                                                                                                                                    let mapping104_ : (BitVec 5) :=
                                                                                                                                                      (Sail.BitVec.extractLsb
                                                                                                                                                        v__47
                                                                                                                                                        11
                                                                                                                                                        7)
                                                                                                                                                    let mapping103_ : (BitVec 3) :=
                                                                                                                                                      (Sail.BitVec.extractLsb
                                                                                                                                                        v__47
                                                                                                                                                        14
                                                                                                                                                        12)
                                                                                                                                                    let mapping102_ : (BitVec 5) :=
                                                                                                                                                      (Sail.BitVec.extractLsb
                                                                                                                                                        v__47
                                                                                                                                                        19
                                                                                                                                                        15)
                                                                                                                                                    let mapping101_ : (BitVec 5) :=
                                                                                                                                                      (Sail.BitVec.extractLsb
                                                                                                                                                        v__47
                                                                                                                                                        24
                                                                                                                                                        20)
                                                                                                                                                    match ((← (encdec_reg_backwards
                                                                                                                                                        mapping101_)), (← (encdec_reg_backwards
                                                                                                                                                        mapping102_)), (← (encdec_mul_op_backwards
                                                                                                                                                        mapping103_)), (← (encdec_reg_backwards
                                                                                                                                                        mapping104_))) with
                                                                                                                                                    | (rs2, rs1, mul_op, rd) =>
                                                                                                                                                      (do
                                                                                                                                                        if (((← (currentlyEnabled
                                                                                                                                                                 Ext_M)) || (← (currentlyEnabled
                                                                                                                                                                 Ext_Zmmul))) : Bool)
                                                                                                                                                        then
                                                                                                                                                          (pure (some
                                                                                                                                                              (MUL
                                                                                                                                                                (rs2, rs1, rd, mul_op))))
                                                                                                                                                        else
                                                                                                                                                          (pure none)))
                                                                                                                                                else
                                                                                                                                                  (pure none)) with
                                                                                                                                              | .some result =>
                                                                                                                                                (pure result)
                                                                                                                                              | none =>
                                                                                                                                                (do
                                                                                                                                                  match (← do
                                                                                                                                                    let v__43 :=
                                                                                                                                                      head_exp_
                                                                                                                                                    if (((let mapping108_ : (BitVec 5) :=
                                                                                                                                                           (Sail.BitVec.extractLsb
                                                                                                                                                             v__43
                                                                                                                                                             11
                                                                                                                                                             7)
                                                                                                                                                         let mapping107_ : (BitVec 1) :=
                                                                                                                                                           (Sail.BitVec.extractLsb
                                                                                                                                                             v__43
                                                                                                                                                             12
                                                                                                                                                             12)
                                                                                                                                                         let mapping106_ : (BitVec 5) :=
                                                                                                                                                           (Sail.BitVec.extractLsb
                                                                                                                                                             v__43
                                                                                                                                                             19
                                                                                                                                                             15)
                                                                                                                                                         let mapping105_ : (BitVec 5) :=
                                                                                                                                                           (Sail.BitVec.extractLsb
                                                                                                                                                             v__43
                                                                                                                                                             24
                                                                                                                                                             20)
                                                                                                                                                         ((encdec_reg_backwards_matches
                                                                                                                                                             mapping105_) && ((encdec_reg_backwards_matches
                                                                                                                                                               mapping106_) && ((bool_bits_backwards_matches
                                                                                                                                                                 mapping107_) && (encdec_reg_backwards_matches
                                                                                                                                                                 mapping108_))))) && (((Sail.BitVec.extractLsb
                                                                                                                                                               v__43
                                                                                                                                                               31
                                                                                                                                                               25) == (0b0000001#7 : (BitVec 7))) && (((Sail.BitVec.extractLsb
                                                                                                                                                                 v__43
                                                                                                                                                                 14
                                                                                                                                                                 13) == (0b10#2 : (BitVec 2))) && ((Sail.BitVec.extractLsb
                                                                                                                                                                 v__43
                                                                                                                                                                 6
                                                                                                                                                                 0) == (0b0110011#7 : (BitVec 7)))))) : Bool)
                                                                                                                                                    then
                                                                                                                                                      (do
                                                                                                                                                        let mapping108_ : (BitVec 5) :=
                                                                                                                                                          (Sail.BitVec.extractLsb
                                                                                                                                                            v__43
                                                                                                                                                            11
                                                                                                                                                            7)
                                                                                                                                                        let mapping107_ : (BitVec 1) :=
                                                                                                                                                          (Sail.BitVec.extractLsb
                                                                                                                                                            v__43
                                                                                                                                                            12
                                                                                                                                                            12)
                                                                                                                                                        let mapping106_ : (BitVec 5) :=
                                                                                                                                                          (Sail.BitVec.extractLsb
                                                                                                                                                            v__43
                                                                                                                                                            19
                                                                                                                                                            15)
                                                                                                                                                        let mapping105_ : (BitVec 5) :=
                                                                                                                                                          (Sail.BitVec.extractLsb
                                                                                                                                                            v__43
                                                                                                                                                            24
                                                                                                                                                            20)
                                                                                                                                                        match ((← (encdec_reg_backwards
                                                                                                                                                            mapping105_)), (← (encdec_reg_backwards
                                                                                                                                                            mapping106_)), (bool_bits_backwards
                                                                                                                                                          mapping107_), (← (encdec_reg_backwards
                                                                                                                                                            mapping108_))) with
                                                                                                                                                        | (rs2, rs1, is_unsigned, rd) =>
                                                                                                                                                          (do
                                                                                                                                                            if ((← (currentlyEnabled
                                                                                                                                                                   Ext_M)) : Bool)
                                                                                                                                                            then
                                                                                                                                                              (pure (some
                                                                                                                                                                  (DIV
                                                                                                                                                                    (rs2, rs1, rd, is_unsigned))))
                                                                                                                                                            else
                                                                                                                                                              (pure none)))
                                                                                                                                                    else
                                                                                                                                                      (pure none)) with
                                                                                                                                                  | .some result =>
                                                                                                                                                    (pure result)
                                                                                                                                                  | none =>
                                                                                                                                                    (do
                                                                                                                                                      match (← do
                                                                                                                                                        let v__39 :=
                                                                                                                                                          head_exp_
                                                                                                                                                        if (((let mapping112_ : (BitVec 5) :=
                                                                                                                                                               (Sail.BitVec.extractLsb
                                                                                                                                                                 v__39
                                                                                                                                                                 11
                                                                                                                                                                 7)
                                                                                                                                                             let mapping111_ : (BitVec 1) :=
                                                                                                                                                               (Sail.BitVec.extractLsb
                                                                                                                                                                 v__39
                                                                                                                                                                 12
                                                                                                                                                                 12)
                                                                                                                                                             let mapping110_ : (BitVec 5) :=
                                                                                                                                                               (Sail.BitVec.extractLsb
                                                                                                                                                                 v__39
                                                                                                                                                                 19
                                                                                                                                                                 15)
                                                                                                                                                             let mapping109_ : (BitVec 5) :=
                                                                                                                                                               (Sail.BitVec.extractLsb
                                                                                                                                                                 v__39
                                                                                                                                                                 24
                                                                                                                                                                 20)
                                                                                                                                                             ((encdec_reg_backwards_matches
                                                                                                                                                                 mapping109_) && ((encdec_reg_backwards_matches
                                                                                                                                                                   mapping110_) && ((bool_bits_backwards_matches
                                                                                                                                                                     mapping111_) && (encdec_reg_backwards_matches
                                                                                                                                                                     mapping112_))))) && (((Sail.BitVec.extractLsb
                                                                                                                                                                   v__39
                                                                                                                                                                   31
                                                                                                                                                                   25) == (0b0000001#7 : (BitVec 7))) && (((Sail.BitVec.extractLsb
                                                                                                                                                                     v__39
                                                                                                                                                                     14
                                                                                                                                                                     13) == (0b11#2 : (BitVec 2))) && ((Sail.BitVec.extractLsb
                                                                                                                                                                     v__39
                                                                                                                                                                     6
                                                                                                                                                                     0) == (0b0110011#7 : (BitVec 7)))))) : Bool)
                                                                                                                                                        then
                                                                                                                                                          (do
                                                                                                                                                            let mapping112_ : (BitVec 5) :=
                                                                                                                                                              (Sail.BitVec.extractLsb
                                                                                                                                                                v__39
                                                                                                                                                                11
                                                                                                                                                                7)
                                                                                                                                                            let mapping111_ : (BitVec 1) :=
                                                                                                                                                              (Sail.BitVec.extractLsb
                                                                                                                                                                v__39
                                                                                                                                                                12
                                                                                                                                                                12)
                                                                                                                                                            let mapping110_ : (BitVec 5) :=
                                                                                                                                                              (Sail.BitVec.extractLsb
                                                                                                                                                                v__39
                                                                                                                                                                19
                                                                                                                                                                15)
                                                                                                                                                            let mapping109_ : (BitVec 5) :=
                                                                                                                                                              (Sail.BitVec.extractLsb
                                                                                                                                                                v__39
                                                                                                                                                                24
                                                                                                                                                                20)
                                                                                                                                                            match ((← (encdec_reg_backwards
                                                                                                                                                                mapping109_)), (← (encdec_reg_backwards
                                                                                                                                                                mapping110_)), (bool_bits_backwards
                                                                                                                                                              mapping111_), (← (encdec_reg_backwards
                                                                                                                                                                mapping112_))) with
                                                                                                                                                            | (rs2, rs1, is_unsigned, rd) =>
                                                                                                                                                              (do
                                                                                                                                                                if ((← (currentlyEnabled
                                                                                                                                                                       Ext_M)) : Bool)
                                                                                                                                                                then
                                                                                                                                                                  (pure (some
                                                                                                                                                                      (REM
                                                                                                                                                                        (rs2, rs1, rd, is_unsigned))))
                                                                                                                                                                else
                                                                                                                                                                  (pure none)))
                                                                                                                                                        else
                                                                                                                                                          (pure none)) with
                                                                                                                                                      | .some result =>
                                                                                                                                                        (pure result)
                                                                                                                                                      | none =>
                                                                                                                                                        (do
                                                                                                                                                          match (← do
                                                                                                                                                            let v__35 :=
                                                                                                                                                              head_exp_
                                                                                                                                                            if (((let mapping115_ : (BitVec 5) :=
                                                                                                                                                                   (Sail.BitVec.extractLsb
                                                                                                                                                                     v__35
                                                                                                                                                                     11
                                                                                                                                                                     7)
                                                                                                                                                                 let mapping114_ : (BitVec 5) :=
                                                                                                                                                                   (Sail.BitVec.extractLsb
                                                                                                                                                                     v__35
                                                                                                                                                                     19
                                                                                                                                                                     15)
                                                                                                                                                                 let mapping113_ : (BitVec 5) :=
                                                                                                                                                                   (Sail.BitVec.extractLsb
                                                                                                                                                                     v__35
                                                                                                                                                                     24
                                                                                                                                                                     20)
                                                                                                                                                                 ((encdec_reg_backwards_matches
                                                                                                                                                                     mapping113_) && ((encdec_reg_backwards_matches
                                                                                                                                                                       mapping114_) && (encdec_reg_backwards_matches
                                                                                                                                                                       mapping115_)))) && (((Sail.BitVec.extractLsb
                                                                                                                                                                       v__35
                                                                                                                                                                       31
                                                                                                                                                                       25) == (0b0000001#7 : (BitVec 7))) && (((Sail.BitVec.extractLsb
                                                                                                                                                                         v__35
                                                                                                                                                                         14
                                                                                                                                                                         12) == (0b000#3 : (BitVec 3))) && ((Sail.BitVec.extractLsb
                                                                                                                                                                         v__35
                                                                                                                                                                         6
                                                                                                                                                                         0) == (0b0111011#7 : (BitVec 7)))))) : Bool)
                                                                                                                                                            then
                                                                                                                                                              (do
                                                                                                                                                                let mapping115_ : (BitVec 5) :=
                                                                                                                                                                  (Sail.BitVec.extractLsb
                                                                                                                                                                    v__35
                                                                                                                                                                    11
                                                                                                                                                                    7)
                                                                                                                                                                let mapping114_ : (BitVec 5) :=
                                                                                                                                                                  (Sail.BitVec.extractLsb
                                                                                                                                                                    v__35
                                                                                                                                                                    19
                                                                                                                                                                    15)
                                                                                                                                                                let mapping113_ : (BitVec 5) :=
                                                                                                                                                                  (Sail.BitVec.extractLsb
                                                                                                                                                                    v__35
                                                                                                                                                                    24
                                                                                                                                                                    20)
                                                                                                                                                                match ((← (encdec_reg_backwards
                                                                                                                                                                    mapping113_)), (← (encdec_reg_backwards
                                                                                                                                                                    mapping114_)), (← (encdec_reg_backwards
                                                                                                                                                                    mapping115_))) with
                                                                                                                                                                | (rs2, rs1, rd) =>
                                                                                                                                                                  (do
                                                                                                                                                                    if (((xlen == 64) && ((← (currentlyEnabled
                                                                                                                                                                               Ext_M)) || (← (currentlyEnabled
                                                                                                                                                                               Ext_Zmmul)))) : Bool)
                                                                                                                                                                    then
                                                                                                                                                                      (pure (some
                                                                                                                                                                          (MULW
                                                                                                                                                                            (rs2, rs1, rd))))
                                                                                                                                                                    else
                                                                                                                                                                      (pure none)))
                                                                                                                                                            else
                                                                                                                                                              (pure none)) with
                                                                                                                                                          | .some result =>
                                                                                                                                                            (pure result)
                                                                                                                                                          | none =>
                                                                                                                                                            (do
                                                                                                                                                              match (← do
                                                                                                                                                                let v__31 :=
                                                                                                                                                                  head_exp_
                                                                                                                                                                if (((let mapping119_ : (BitVec 5) :=
                                                                                                                                                                       (Sail.BitVec.extractLsb
                                                                                                                                                                         v__31
                                                                                                                                                                         11
                                                                                                                                                                         7)
                                                                                                                                                                     let mapping118_ : (BitVec 1) :=
                                                                                                                                                                       (Sail.BitVec.extractLsb
                                                                                                                                                                         v__31
                                                                                                                                                                         12
                                                                                                                                                                         12)
                                                                                                                                                                     let mapping117_ : (BitVec 5) :=
                                                                                                                                                                       (Sail.BitVec.extractLsb
                                                                                                                                                                         v__31
                                                                                                                                                                         19
                                                                                                                                                                         15)
                                                                                                                                                                     let mapping116_ : (BitVec 5) :=
                                                                                                                                                                       (Sail.BitVec.extractLsb
                                                                                                                                                                         v__31
                                                                                                                                                                         24
                                                                                                                                                                         20)
                                                                                                                                                                     ((encdec_reg_backwards_matches
                                                                                                                                                                         mapping116_) && ((encdec_reg_backwards_matches
                                                                                                                                                                           mapping117_) && ((bool_bits_backwards_matches
                                                                                                                                                                             mapping118_) && (encdec_reg_backwards_matches
                                                                                                                                                                             mapping119_))))) && (((Sail.BitVec.extractLsb
                                                                                                                                                                           v__31
                                                                                                                                                                           31
                                                                                                                                                                           25) == (0b0000001#7 : (BitVec 7))) && (((Sail.BitVec.extractLsb
                                                                                                                                                                             v__31
                                                                                                                                                                             14
                                                                                                                                                                             13) == (0b10#2 : (BitVec 2))) && ((Sail.BitVec.extractLsb
                                                                                                                                                                             v__31
                                                                                                                                                                             6
                                                                                                                                                                             0) == (0b0111011#7 : (BitVec 7)))))) : Bool)
                                                                                                                                                                then
                                                                                                                                                                  (do
                                                                                                                                                                    let mapping119_ : (BitVec 5) :=
                                                                                                                                                                      (Sail.BitVec.extractLsb
                                                                                                                                                                        v__31
                                                                                                                                                                        11
                                                                                                                                                                        7)
                                                                                                                                                                    let mapping118_ : (BitVec 1) :=
                                                                                                                                                                      (Sail.BitVec.extractLsb
                                                                                                                                                                        v__31
                                                                                                                                                                        12
                                                                                                                                                                        12)
                                                                                                                                                                    let mapping117_ : (BitVec 5) :=
                                                                                                                                                                      (Sail.BitVec.extractLsb
                                                                                                                                                                        v__31
                                                                                                                                                                        19
                                                                                                                                                                        15)
                                                                                                                                                                    let mapping116_ : (BitVec 5) :=
                                                                                                                                                                      (Sail.BitVec.extractLsb
                                                                                                                                                                        v__31
                                                                                                                                                                        24
                                                                                                                                                                        20)
                                                                                                                                                                    match ((← (encdec_reg_backwards
                                                                                                                                                                        mapping116_)), (← (encdec_reg_backwards
                                                                                                                                                                        mapping117_)), (bool_bits_backwards
                                                                                                                                                                      mapping118_), (← (encdec_reg_backwards
                                                                                                                                                                        mapping119_))) with
                                                                                                                                                                    | (rs2, rs1, is_unsigned, rd) =>
                                                                                                                                                                      (do
                                                                                                                                                                        if (((xlen == 64) && (← (currentlyEnabled
                                                                                                                                                                                 Ext_M))) : Bool)
                                                                                                                                                                        then
                                                                                                                                                                          (pure (some
                                                                                                                                                                              (DIVW
                                                                                                                                                                                (rs2, rs1, rd, is_unsigned))))
                                                                                                                                                                        else
                                                                                                                                                                          (pure none)))
                                                                                                                                                                else
                                                                                                                                                                  (pure none)) with
                                                                                                                                                              | .some result =>
                                                                                                                                                                (pure result)
                                                                                                                                                              | none =>
                                                                                                                                                                (do
                                                                                                                                                                  match (← do
                                                                                                                                                                    let v__27 :=
                                                                                                                                                                      head_exp_
                                                                                                                                                                    if (((let mapping123_ : (BitVec 5) :=
                                                                                                                                                                           (Sail.BitVec.extractLsb
                                                                                                                                                                             v__27
                                                                                                                                                                             11
                                                                                                                                                                             7)
                                                                                                                                                                         let mapping122_ : (BitVec 1) :=
                                                                                                                                                                           (Sail.BitVec.extractLsb
                                                                                                                                                                             v__27
                                                                                                                                                                             12
                                                                                                                                                                             12)
                                                                                                                                                                         let mapping121_ : (BitVec 5) :=
                                                                                                                                                                           (Sail.BitVec.extractLsb
                                                                                                                                                                             v__27
                                                                                                                                                                             19
                                                                                                                                                                             15)
                                                                                                                                                                         let mapping120_ : (BitVec 5) :=
                                                                                                                                                                           (Sail.BitVec.extractLsb
                                                                                                                                                                             v__27
                                                                                                                                                                             24
                                                                                                                                                                             20)
                                                                                                                                                                         ((encdec_reg_backwards_matches
                                                                                                                                                                             mapping120_) && ((encdec_reg_backwards_matches
                                                                                                                                                                               mapping121_) && ((bool_bits_backwards_matches
                                                                                                                                                                                 mapping122_) && (encdec_reg_backwards_matches
                                                                                                                                                                                 mapping123_))))) && (((Sail.BitVec.extractLsb
                                                                                                                                                                               v__27
                                                                                                                                                                               31
                                                                                                                                                                               25) == (0b0000001#7 : (BitVec 7))) && (((Sail.BitVec.extractLsb
                                                                                                                                                                                 v__27
                                                                                                                                                                                 14
                                                                                                                                                                                 13) == (0b11#2 : (BitVec 2))) && ((Sail.BitVec.extractLsb
                                                                                                                                                                                 v__27
                                                                                                                                                                                 6
                                                                                                                                                                                 0) == (0b0111011#7 : (BitVec 7)))))) : Bool)
                                                                                                                                                                    then
                                                                                                                                                                      (do
                                                                                                                                                                        let mapping123_ : (BitVec 5) :=
                                                                                                                                                                          (Sail.BitVec.extractLsb
                                                                                                                                                                            v__27
                                                                                                                                                                            11
                                                                                                                                                                            7)
                                                                                                                                                                        let mapping122_ : (BitVec 1) :=
                                                                                                                                                                          (Sail.BitVec.extractLsb
                                                                                                                                                                            v__27
                                                                                                                                                                            12
                                                                                                                                                                            12)
                                                                                                                                                                        let mapping121_ : (BitVec 5) :=
                                                                                                                                                                          (Sail.BitVec.extractLsb
                                                                                                                                                                            v__27
                                                                                                                                                                            19
                                                                                                                                                                            15)
                                                                                                                                                                        let mapping120_ : (BitVec 5) :=
                                                                                                                                                                          (Sail.BitVec.extractLsb
                                                                                                                                                                            v__27
                                                                                                                                                                            24
                                                                                                                                                                            20)
                                                                                                                                                                        match ((← (encdec_reg_backwards
                                                                                                                                                                            mapping120_)), (← (encdec_reg_backwards
                                                                                                                                                                            mapping121_)), (bool_bits_backwards
                                                                                                                                                                          mapping122_), (← (encdec_reg_backwards
                                                                                                                                                                            mapping123_))) with
                                                                                                                                                                        | (rs2, rs1, is_unsigned, rd) =>
                                                                                                                                                                          (do
                                                                                                                                                                            if (((xlen == 64) && (← (currentlyEnabled
                                                                                                                                                                                     Ext_M))) : Bool)
                                                                                                                                                                            then
                                                                                                                                                                              (pure (some
                                                                                                                                                                                  (REMW
                                                                                                                                                                                    (rs2, rs1, rd, is_unsigned))))
                                                                                                                                                                            else
                                                                                                                                                                              (pure none)))
                                                                                                                                                                    else
                                                                                                                                                                      (pure none)) with
                                                                                                                                                                  | .some result =>
                                                                                                                                                                    (pure result)
                                                                                                                                                                  | none =>
                                                                                                                                                                    (do
                                                                                                                                                                      match (← do
                                                                                                                                                                        let v__24 :=
                                                                                                                                                                          head_exp_
                                                                                                                                                                        if (((let mapping126_ : (BitVec 5) :=
                                                                                                                                                                               (Sail.BitVec.extractLsb
                                                                                                                                                                                 v__24
                                                                                                                                                                                 11
                                                                                                                                                                                 7)
                                                                                                                                                                             let mapping125_ : (BitVec 2) :=
                                                                                                                                                                               (Sail.BitVec.extractLsb
                                                                                                                                                                                 v__24
                                                                                                                                                                                 13
                                                                                                                                                                                 12)
                                                                                                                                                                             let mapping124_ : (BitVec 5) :=
                                                                                                                                                                               (Sail.BitVec.extractLsb
                                                                                                                                                                                 v__24
                                                                                                                                                                                 19
                                                                                                                                                                                 15)
                                                                                                                                                                             ((encdec_reg_backwards_matches
                                                                                                                                                                                 mapping124_) && ((encdec_csrop_backwards_matches
                                                                                                                                                                                   mapping125_) && (encdec_reg_backwards_matches
                                                                                                                                                                                   mapping126_)))) && (((Sail.BitVec.extractLsb
                                                                                                                                                                                   v__24
                                                                                                                                                                                   14
                                                                                                                                                                                   14) == (0#1 : (BitVec 1))) && ((Sail.BitVec.extractLsb
                                                                                                                                                                                   v__24
                                                                                                                                                                                   6
                                                                                                                                                                                   0) == (0b1110011#7 : (BitVec 7))))) : Bool)
                                                                                                                                                                        then
                                                                                                                                                                          (do
                                                                                                                                                                            let csr : (BitVec 12) :=
                                                                                                                                                                              (Sail.BitVec.extractLsb
                                                                                                                                                                                v__24
                                                                                                                                                                                31
                                                                                                                                                                                20)
                                                                                                                                                                            let mapping126_ : (BitVec 5) :=
                                                                                                                                                                              (Sail.BitVec.extractLsb
                                                                                                                                                                                v__24
                                                                                                                                                                                11
                                                                                                                                                                                7)
                                                                                                                                                                            let mapping125_ : (BitVec 2) :=
                                                                                                                                                                              (Sail.BitVec.extractLsb
                                                                                                                                                                                v__24
                                                                                                                                                                                13
                                                                                                                                                                                12)
                                                                                                                                                                            let mapping124_ : (BitVec 5) :=
                                                                                                                                                                              (Sail.BitVec.extractLsb
                                                                                                                                                                                v__24
                                                                                                                                                                                19
                                                                                                                                                                                15)
                                                                                                                                                                            let csr : (BitVec 12) :=
                                                                                                                                                                              (Sail.BitVec.extractLsb
                                                                                                                                                                                v__24
                                                                                                                                                                                31
                                                                                                                                                                                20)
                                                                                                                                                                            match ((← (encdec_reg_backwards
                                                                                                                                                                                mapping124_)), (← (encdec_csrop_backwards
                                                                                                                                                                                mapping125_)), (← (encdec_reg_backwards
                                                                                                                                                                                mapping126_))) with
                                                                                                                                                                            | (rs1, op, rd) =>
                                                                                                                                                                              (do
                                                                                                                                                                                if ((← (currentlyEnabled
                                                                                                                                                                                       Ext_Zicsr)) : Bool)
                                                                                                                                                                                then
                                                                                                                                                                                  (pure (some
                                                                                                                                                                                      (CSRReg
                                                                                                                                                                                        (csr, rs1, rd, op))))
                                                                                                                                                                                else
                                                                                                                                                                                  (pure none)))
                                                                                                                                                                        else
                                                                                                                                                                          (pure none)) with
                                                                                                                                                                      | .some result =>
                                                                                                                                                                        (pure result)
                                                                                                                                                                      | none =>
                                                                                                                                                                        (do
                                                                                                                                                                          match (← do
                                                                                                                                                                            let v__21 :=
                                                                                                                                                                              head_exp_
                                                                                                                                                                            if (((let mapping128_ : (BitVec 5) :=
                                                                                                                                                                                   (Sail.BitVec.extractLsb
                                                                                                                                                                                     v__21
                                                                                                                                                                                     11
                                                                                                                                                                                     7)
                                                                                                                                                                                 let mapping127_ : (BitVec 2) :=
                                                                                                                                                                                   (Sail.BitVec.extractLsb
                                                                                                                                                                                     v__21
                                                                                                                                                                                     13
                                                                                                                                                                                     12)
                                                                                                                                                                                 ((encdec_csrop_backwards_matches
                                                                                                                                                                                     mapping127_) && (encdec_reg_backwards_matches
                                                                                                                                                                                     mapping128_))) && (((Sail.BitVec.extractLsb
                                                                                                                                                                                       v__21
                                                                                                                                                                                       14
                                                                                                                                                                                       14) == (1#1 : (BitVec 1))) && ((Sail.BitVec.extractLsb
                                                                                                                                                                                       v__21
                                                                                                                                                                                       6
                                                                                                                                                                                       0) == (0b1110011#7 : (BitVec 7))))) : Bool)
                                                                                                                                                                            then
                                                                                                                                                                              (do
                                                                                                                                                                                let csr : (BitVec 12) :=
                                                                                                                                                                                  (Sail.BitVec.extractLsb
                                                                                                                                                                                    v__21
                                                                                                                                                                                    31
                                                                                                                                                                                    20)
                                                                                                                                                                                let mapping128_ : (BitVec 5) :=
                                                                                                                                                                                  (Sail.BitVec.extractLsb
                                                                                                                                                                                    v__21
                                                                                                                                                                                    11
                                                                                                                                                                                    7)
                                                                                                                                                                                let mapping127_ : (BitVec 2) :=
                                                                                                                                                                                  (Sail.BitVec.extractLsb
                                                                                                                                                                                    v__21
                                                                                                                                                                                    13
                                                                                                                                                                                    12)
                                                                                                                                                                                let imm : (BitVec 5) :=
                                                                                                                                                                                  (Sail.BitVec.extractLsb
                                                                                                                                                                                    v__21
                                                                                                                                                                                    19
                                                                                                                                                                                    15)
                                                                                                                                                                                let csr : (BitVec 12) :=
                                                                                                                                                                                  (Sail.BitVec.extractLsb
                                                                                                                                                                                    v__21
                                                                                                                                                                                    31
                                                                                                                                                                                    20)
                                                                                                                                                                                match ((← (encdec_csrop_backwards
                                                                                                                                                                                    mapping127_)), (← (encdec_reg_backwards
                                                                                                                                                                                    mapping128_))) with
                                                                                                                                                                                | (op, rd) =>
                                                                                                                                                                                  (do
                                                                                                                                                                                    if ((← (currentlyEnabled
                                                                                                                                                                                           Ext_Zicsr)) : Bool)
                                                                                                                                                                                    then
                                                                                                                                                                                      (pure (some
                                                                                                                                                                                          (CSRImm
                                                                                                                                                                                            (csr, imm, rd, op))))
                                                                                                                                                                                    else
                                                                                                                                                                                      (pure none)))
                                                                                                                                                                            else
                                                                                                                                                                              (pure none)) with
                                                                                                                                                                          | .some result =>
                                                                                                                                                                            (pure result)
                                                                                                                                                                          | none =>
                                                                                                                                                                            (do
                                                                                                                                                                              let v__15 :=
                                                                                                                                                                                head_exp_
                                                                                                                                                                              if (((← (currentlyEnabled
                                                                                                                                                                                       Ext_Zifencei)) && (v__15 == (0x0000100F#32 : (BitVec 32)))) : Bool)
                                                                                                                                                                              then
                                                                                                                                                                                (pure (FENCEI
                                                                                                                                                                                    ()))
                                                                                                                                                                              else
                                                                                                                                                                                (pure (ILLEGAL
                                                                                                                                                                                    v__15)))))))))))))))))))))))))))))))))))))))))))))

def encdec_forwards_matches (arg_ : instruction) : SailM Bool := do
  match arg_ with
  | .LPAD lpl =>
    (do
      if ((← (currentlyEnabled Ext_Zicfilp)) : Bool)
      then (pure true)
      else (pure false))
  | .UTYPE (imm, rd, op) => (pure true)
  | .JAL (v__223, rd) =>
    (if (((Sail.BitVec.extractLsb v__223 0 0) == (0#1 : (BitVec 1))) : Bool)
    then (pure true)
    else (pure false))
  | .JALR (imm, rs1, rd) => (pure true)
  | .BTYPE (v__225, rs2, rs1, op) =>
    (if (((Sail.BitVec.extractLsb v__225 0 0) == (0#1 : (BitVec 1))) : Bool)
    then (pure true)
    else (pure false))
  | .ITYPE (imm, rs1, rd, op) => (pure true)
  | .SHIFTIOP (shamt, rs1, rd, .SLLI) => (pure true)
  | .SHIFTIOP (shamt, rs1, rd, .SRLI) => (pure true)
  | .SHIFTIOP (shamt, rs1, rd, .SRAI) => (pure true)
  | .RTYPE (rs2, rs1, rd, .ADD) => (pure true)
  | .RTYPE (rs2, rs1, rd, .SLT) => (pure true)
  | .RTYPE (rs2, rs1, rd, .SLTU) => (pure true)
  | .RTYPE (rs2, rs1, rd, .AND) => (pure true)
  | .RTYPE (rs2, rs1, rd, .OR) => (pure true)
  | .RTYPE (rs2, rs1, rd, .XOR) => (pure true)
  | .RTYPE (rs2, rs1, rd, .SLL) => (pure true)
  | .RTYPE (rs2, rs1, rd, .SRL) => (pure true)
  | .RTYPE (rs2, rs1, rd, .SUB) => (pure true)
  | .RTYPE (rs2, rs1, rd, .SRA) => (pure true)
  | .LOAD (imm, rs1, rd, is_unsigned, width) =>
    (if ((valid_load_encdec width is_unsigned) : Bool)
    then (pure true)
    else (pure false))
  | .STORE (v__227, rs2, rs1, width) => (pure true)
  | .ADDIW (imm, rs1, rd) => (pure true)
  | .RTYPEW (rs2, rs1, rd, .ADDW) => (pure true)
  | .RTYPEW (rs2, rs1, rd, .SUBW) => (pure true)
  | .RTYPEW (rs2, rs1, rd, .SLLW) => (pure true)
  | .RTYPEW (rs2, rs1, rd, .SRLW) => (pure true)
  | .RTYPEW (rs2, rs1, rd, .SRAW) => (pure true)
  | .SHIFTIWOP (shamt, rs1, rd, .SLLIW) => (pure true)
  | .SHIFTIWOP (shamt, rs1, rd, .SRLIW) => (pure true)
  | .SHIFTIWOP (shamt, rs1, rd, .SRAIW) => (pure true)
  | .FENCE (pred, succ) => (pure true)
  | .FENCE_TSO () => (pure true)
  | .ECALL () => (pure true)
  | .MRET () => (pure true)
  | .SRET () => (pure true)
  | .EBREAK () => (pure true)
  | .WFI () => (pure true)
  | .SFENCE_VMA (rs1, rs2) =>
    (do
      if (((← (virtual_memory_supported ())) || (not (true : Bool))) : Bool)
      then (pure true)
      else (pure false))
  | .FENCE_RESERVED (fm, pred, succ, rs, rd) =>
    (if ((((fm != 0b0000#4) && (fm != 0b1000#4)) || ((bne rs zreg) || (bne rd zreg))) : Bool)
    then (pure true)
    else (pure false))
  | .FENCEI_RESERVED (imm, rs, rd) =>
    (if (((imm != 0b000000000000#12) || ((bne rs zreg) || (bne rd zreg))) : Bool)
    then (pure true)
    else (pure false))
  | .AMO (op, aq, rl, rs2, rs1, size, rd) =>
    (do
      if ((← (amo_encoding_valid size op rs2 rd)) : Bool)
      then (pure true)
      else (pure false))
  | .LOADRES (aq, rl, rs1, width, rd) =>
    (do
      if (((← (currentlyEnabled Ext_Zalrsc)) && (lrsc_width_valid width)) : Bool)
      then (pure true)
      else (pure false))
  | .STORECON (aq, rl, rs2, rs1, width, rd) =>
    (do
      if (((← (currentlyEnabled Ext_Zalrsc)) && (lrsc_width_valid width)) : Bool)
      then (pure true)
      else (pure false))
  | .MUL (rs2, rs1, rd, mul_op) =>
    (do
      if (((← (currentlyEnabled Ext_M)) || (← (currentlyEnabled Ext_Zmmul))) : Bool)
      then (pure true)
      else (pure false))
  | .DIV (rs2, rs1, rd, is_unsigned) =>
    (do
      if ((← (currentlyEnabled Ext_M)) : Bool)
      then (pure true)
      else (pure false))
  | .REM (rs2, rs1, rd, is_unsigned) =>
    (do
      if ((← (currentlyEnabled Ext_M)) : Bool)
      then (pure true)
      else (pure false))
  | .MULW (rs2, rs1, rd) =>
    (do
      if (((xlen == 64) && ((← (currentlyEnabled Ext_M)) || (← (currentlyEnabled Ext_Zmmul)))) : Bool)
      then (pure true)
      else (pure false))
  | .DIVW (rs2, rs1, rd, is_unsigned) =>
    (do
      if (((xlen == 64) && (← (currentlyEnabled Ext_M))) : Bool)
      then (pure true)
      else (pure false))
  | .REMW (rs2, rs1, rd, is_unsigned) =>
    (do
      if (((xlen == 64) && (← (currentlyEnabled Ext_M))) : Bool)
      then (pure true)
      else (pure false))
  | .CSRReg (csr, rs1, rd, op) =>
    (do
      if ((← (currentlyEnabled Ext_Zicsr)) : Bool)
      then (pure true)
      else (pure false))
  | .CSRImm (csr, imm, rd, op) =>
    (do
      if ((← (currentlyEnabled Ext_Zicsr)) : Bool)
      then (pure true)
      else (pure false))
  | .FENCEI () =>
    (do
      if ((← (currentlyEnabled Ext_Zifencei)) : Bool)
      then (pure true)
      else (pure false))
  | .ILLEGAL s => (pure true)
  | _ => (pure false)

def encdec_backwards_matches (arg_ : (BitVec 32)) : SailM Bool := do
  let head_exp_ := arg_
  match (← do
    let v__432 := head_exp_
    if (((← (currentlyEnabled Ext_Zicfilp)) && ((Sail.BitVec.extractLsb v__432 11 0) == (0x017#12 : (BitVec 12)))) : Bool)
    then (pure (some true))
    else
      (do
        if ((let mapping1_ : (BitVec 7) := (Sail.BitVec.extractLsb v__432 6 0)
           let mapping0_ : (BitVec 5) := (Sail.BitVec.extractLsb v__432 11 7)
           ((encdec_reg_backwards_matches mapping0_) && (encdec_uop_backwards_matches mapping1_))) : Bool)
        then
          (do
            let mapping1_ : (BitVec 7) := (Sail.BitVec.extractLsb v__432 6 0)
            let mapping0_ : (BitVec 5) := (Sail.BitVec.extractLsb v__432 11 7)
            match ((← (encdec_reg_backwards mapping0_)), (← (encdec_uop_backwards mapping1_))) with
            | (rd, op) => (pure (some true)))
        else (pure none))) with
  | .some result => (pure result)
  | none =>
    (do
      match (← do
        let v__430 := head_exp_
        if (((let mapping2_ : (BitVec 5) := (Sail.BitVec.extractLsb v__430 11 7)
             (encdec_reg_backwards_matches mapping2_)) && ((Sail.BitVec.extractLsb v__430 6 0) == (0b1101111#7 : (BitVec 7)))) : Bool)
        then
          (do
            let mapping2_ : (BitVec 5) := (Sail.BitVec.extractLsb v__430 11 7)
            match (← (encdec_reg_backwards mapping2_)) with
            | rd => (pure (some true)))
        else (pure none)) with
      | .some result => (pure result)
      | none =>
        (do
          match (← do
            let v__427 := head_exp_
            if (((let mapping4_ : (BitVec 5) := (Sail.BitVec.extractLsb v__427 11 7)
                 let mapping3_ : (BitVec 5) := (Sail.BitVec.extractLsb v__427 19 15)
                 ((encdec_reg_backwards_matches mapping3_) && (encdec_reg_backwards_matches
                     mapping4_))) && (((Sail.BitVec.extractLsb v__427 14 12) == (0b000#3 : (BitVec 3))) && ((Sail.BitVec.extractLsb
                       v__427 6 0) == (0b1100111#7 : (BitVec 7))))) : Bool)
            then
              (do
                let mapping4_ : (BitVec 5) := (Sail.BitVec.extractLsb v__427 11 7)
                let mapping3_ : (BitVec 5) := (Sail.BitVec.extractLsb v__427 19 15)
                match ((← (encdec_reg_backwards mapping3_)), (← (encdec_reg_backwards mapping4_))) with
                | (rs1, rd) => (pure (some true)))
            else (pure none)) with
          | .some result => (pure result)
          | none =>
            (do
              match (← do
                let v__425 := head_exp_
                if (((let mapping7_ : (BitVec 3) := (Sail.BitVec.extractLsb v__425 14 12)
                     let mapping6_ : (BitVec 5) := (Sail.BitVec.extractLsb v__425 19 15)
                     let mapping5_ : (BitVec 5) := (Sail.BitVec.extractLsb v__425 24 20)
                     ((encdec_reg_backwards_matches mapping5_) && ((encdec_reg_backwards_matches
                           mapping6_) && (encdec_bop_backwards_matches mapping7_)))) && ((Sail.BitVec.extractLsb
                         v__425 6 0) == (0b1100011#7 : (BitVec 7)))) : Bool)
                then
                  (do
                    let mapping7_ : (BitVec 3) := (Sail.BitVec.extractLsb v__425 14 12)
                    let mapping6_ : (BitVec 5) := (Sail.BitVec.extractLsb v__425 19 15)
                    let mapping5_ : (BitVec 5) := (Sail.BitVec.extractLsb v__425 24 20)
                    match ((← (encdec_reg_backwards mapping5_)), (← (encdec_reg_backwards
                        mapping6_)), (← (encdec_bop_backwards mapping7_))) with
                    | (rs2, rs1, op) => (pure (some true)))
                else (pure none)) with
              | .some result => (pure result)
              | none =>
                (do
                  match (← do
                    let v__423 := head_exp_
                    if (((let mapping9_ : (BitVec 3) := (Sail.BitVec.extractLsb v__423 14 12)
                         let mapping8_ : (BitVec 5) := (Sail.BitVec.extractLsb v__423 19 15)
                         let mapping10_ : (BitVec 5) := (Sail.BitVec.extractLsb v__423 11 7)
                         ((encdec_reg_backwards_matches mapping8_) && ((encdec_iop_backwards_matches
                               mapping9_) && (encdec_reg_backwards_matches mapping10_)))) && ((Sail.BitVec.extractLsb
                             v__423 6 0) == (0b0010011#7 : (BitVec 7)))) : Bool)
                    then
                      (do
                        let mapping9_ : (BitVec 3) := (Sail.BitVec.extractLsb v__423 14 12)
                        let mapping8_ : (BitVec 5) := (Sail.BitVec.extractLsb v__423 19 15)
                        let mapping10_ : (BitVec 5) := (Sail.BitVec.extractLsb v__423 11 7)
                        match ((← (encdec_reg_backwards mapping8_)), (← (encdec_iop_backwards
                            mapping9_)), (← (encdec_reg_backwards mapping10_))) with
                        | (rs1, op, rd) => (pure (some true)))
                    else (pure none)) with
                  | .some result => (pure result)
                  | none =>
                    (do
                      match (← do
                        let v__419 := head_exp_
                        if (((let mapping12_ : (BitVec 5) := (Sail.BitVec.extractLsb v__419 11 7)
                             let mapping11_ : (BitVec 5) := (Sail.BitVec.extractLsb v__419 19 15)
                             ((encdec_reg_backwards_matches mapping11_) && (encdec_reg_backwards_matches
                                 mapping12_))) && (((Sail.BitVec.extractLsb v__419 31 26) == (0b000000#6 : (BitVec 6))) && (((Sail.BitVec.extractLsb
                                     v__419 14 12) == (0b001#3 : (BitVec 3))) && ((Sail.BitVec.extractLsb
                                     v__419 6 0) == (0b0010011#7 : (BitVec 7)))))) : Bool)
                        then
                          (do
                            let shamt : (BitVec 6) := (Sail.BitVec.extractLsb v__419 25 20)
                            let mapping12_ : (BitVec 5) := (Sail.BitVec.extractLsb v__419 11 7)
                            let mapping11_ : (BitVec 5) := (Sail.BitVec.extractLsb v__419 19 15)
                            match ((← (encdec_reg_backwards mapping11_)), (← (encdec_reg_backwards
                                mapping12_))) with
                            | (rs1, rd) =>
                              (if (((xlen == 64) || ((BitVec.access shamt 5) == 0#1)) : Bool)
                              then (pure (some true))
                              else (pure none)))
                        else (pure none)) with
                      | .some result => (pure result)
                      | none =>
                        (do
                          match (← do
                            let v__415 := head_exp_
                            if (((let mapping14_ : (BitVec 5) :=
                                   (Sail.BitVec.extractLsb v__415 11 7)
                                 let mapping13_ : (BitVec 5) :=
                                   (Sail.BitVec.extractLsb v__415 19 15)
                                 ((encdec_reg_backwards_matches mapping13_) && (encdec_reg_backwards_matches
                                     mapping14_))) && (((Sail.BitVec.extractLsb v__415 31 26) == (0b000000#6 : (BitVec 6))) && (((Sail.BitVec.extractLsb
                                         v__415 14 12) == (0b101#3 : (BitVec 3))) && ((Sail.BitVec.extractLsb
                                         v__415 6 0) == (0b0010011#7 : (BitVec 7)))))) : Bool)
                            then
                              (do
                                let shamt : (BitVec 6) := (Sail.BitVec.extractLsb v__415 25 20)
                                let mapping14_ : (BitVec 5) := (Sail.BitVec.extractLsb v__415 11 7)
                                let mapping13_ : (BitVec 5) := (Sail.BitVec.extractLsb v__415 19 15)
                                match ((← (encdec_reg_backwards mapping13_)), (← (encdec_reg_backwards
                                    mapping14_))) with
                                | (rs1, rd) =>
                                  (if (((xlen == 64) || ((BitVec.access shamt 5) == 0#1)) : Bool)
                                  then (pure (some true))
                                  else (pure none)))
                            else (pure none)) with
                          | .some result => (pure result)
                          | none =>
                            (do
                              match (← do
                                let v__411 := head_exp_
                                if (((let mapping16_ : (BitVec 5) :=
                                       (Sail.BitVec.extractLsb v__411 11 7)
                                     let mapping15_ : (BitVec 5) :=
                                       (Sail.BitVec.extractLsb v__411 19 15)
                                     ((encdec_reg_backwards_matches mapping15_) && (encdec_reg_backwards_matches
                                         mapping16_))) && (((Sail.BitVec.extractLsb v__411 31 26) == (0b010000#6 : (BitVec 6))) && (((Sail.BitVec.extractLsb
                                             v__411 14 12) == (0b101#3 : (BitVec 3))) && ((Sail.BitVec.extractLsb
                                             v__411 6 0) == (0b0010011#7 : (BitVec 7)))))) : Bool)
                                then
                                  (do
                                    let shamt : (BitVec 6) := (Sail.BitVec.extractLsb v__411 25 20)
                                    let mapping16_ : (BitVec 5) :=
                                      (Sail.BitVec.extractLsb v__411 11 7)
                                    let mapping15_ : (BitVec 5) :=
                                      (Sail.BitVec.extractLsb v__411 19 15)
                                    match ((← (encdec_reg_backwards mapping15_)), (← (encdec_reg_backwards
                                        mapping16_))) with
                                    | (rs1, rd) =>
                                      (if (((xlen == 64) || ((BitVec.access shamt 5) == 0#1)) : Bool)
                                      then (pure (some true))
                                      else (pure none)))
                                else (pure none)) with
                              | .some result => (pure result)
                              | none =>
                                (do
                                  match (← do
                                    let v__407 := head_exp_
                                    if (((let mapping19_ : (BitVec 5) :=
                                           (Sail.BitVec.extractLsb v__407 11 7)
                                         let mapping18_ : (BitVec 5) :=
                                           (Sail.BitVec.extractLsb v__407 19 15)
                                         let mapping17_ : (BitVec 5) :=
                                           (Sail.BitVec.extractLsb v__407 24 20)
                                         ((encdec_reg_backwards_matches mapping17_) && ((encdec_reg_backwards_matches
                                               mapping18_) && (encdec_reg_backwards_matches
                                               mapping19_)))) && (((Sail.BitVec.extractLsb v__407 31
                                               25) == (0b0000000#7 : (BitVec 7))) && (((Sail.BitVec.extractLsb
                                                 v__407 14 12) == (0b000#3 : (BitVec 3))) && ((Sail.BitVec.extractLsb
                                                 v__407 6 0) == (0b0110011#7 : (BitVec 7)))))) : Bool)
                                    then
                                      (do
                                        let mapping19_ : (BitVec 5) :=
                                          (Sail.BitVec.extractLsb v__407 11 7)
                                        let mapping18_ : (BitVec 5) :=
                                          (Sail.BitVec.extractLsb v__407 19 15)
                                        let mapping17_ : (BitVec 5) :=
                                          (Sail.BitVec.extractLsb v__407 24 20)
                                        match ((← (encdec_reg_backwards mapping17_)), (← (encdec_reg_backwards
                                            mapping18_)), (← (encdec_reg_backwards mapping19_))) with
                                        | (rs2, rs1, rd) => (pure (some true)))
                                    else (pure none)) with
                                  | .some result => (pure result)
                                  | none =>
                                    (do
                                      match (← do
                                        let v__403 := head_exp_
                                        if (((let mapping22_ : (BitVec 5) :=
                                               (Sail.BitVec.extractLsb v__403 11 7)
                                             let mapping21_ : (BitVec 5) :=
                                               (Sail.BitVec.extractLsb v__403 19 15)
                                             let mapping20_ : (BitVec 5) :=
                                               (Sail.BitVec.extractLsb v__403 24 20)
                                             ((encdec_reg_backwards_matches mapping20_) && ((encdec_reg_backwards_matches
                                                   mapping21_) && (encdec_reg_backwards_matches
                                                   mapping22_)))) && (((Sail.BitVec.extractLsb
                                                   v__403 31 25) == (0b0000000#7 : (BitVec 7))) && (((Sail.BitVec.extractLsb
                                                     v__403 14 12) == (0b010#3 : (BitVec 3))) && ((Sail.BitVec.extractLsb
                                                     v__403 6 0) == (0b0110011#7 : (BitVec 7)))))) : Bool)
                                        then
                                          (do
                                            let mapping22_ : (BitVec 5) :=
                                              (Sail.BitVec.extractLsb v__403 11 7)
                                            let mapping21_ : (BitVec 5) :=
                                              (Sail.BitVec.extractLsb v__403 19 15)
                                            let mapping20_ : (BitVec 5) :=
                                              (Sail.BitVec.extractLsb v__403 24 20)
                                            match ((← (encdec_reg_backwards mapping20_)), (← (encdec_reg_backwards
                                                mapping21_)), (← (encdec_reg_backwards mapping22_))) with
                                            | (rs2, rs1, rd) => (pure (some true)))
                                        else (pure none)) with
                                      | .some result => (pure result)
                                      | none =>
                                        (do
                                          match (← do
                                            let v__399 := head_exp_
                                            if (((let mapping25_ : (BitVec 5) :=
                                                   (Sail.BitVec.extractLsb v__399 11 7)
                                                 let mapping24_ : (BitVec 5) :=
                                                   (Sail.BitVec.extractLsb v__399 19 15)
                                                 let mapping23_ : (BitVec 5) :=
                                                   (Sail.BitVec.extractLsb v__399 24 20)
                                                 ((encdec_reg_backwards_matches mapping23_) && ((encdec_reg_backwards_matches
                                                       mapping24_) && (encdec_reg_backwards_matches
                                                       mapping25_)))) && (((Sail.BitVec.extractLsb
                                                       v__399 31 25) == (0b0000000#7 : (BitVec 7))) && (((Sail.BitVec.extractLsb
                                                         v__399 14 12) == (0b011#3 : (BitVec 3))) && ((Sail.BitVec.extractLsb
                                                         v__399 6 0) == (0b0110011#7 : (BitVec 7)))))) : Bool)
                                            then
                                              (do
                                                let mapping25_ : (BitVec 5) :=
                                                  (Sail.BitVec.extractLsb v__399 11 7)
                                                let mapping24_ : (BitVec 5) :=
                                                  (Sail.BitVec.extractLsb v__399 19 15)
                                                let mapping23_ : (BitVec 5) :=
                                                  (Sail.BitVec.extractLsb v__399 24 20)
                                                match ((← (encdec_reg_backwards mapping23_)), (← (encdec_reg_backwards
                                                    mapping24_)), (← (encdec_reg_backwards
                                                    mapping25_))) with
                                                | (rs2, rs1, rd) => (pure (some true)))
                                            else (pure none)) with
                                          | .some result => (pure result)
                                          | none =>
                                            (do
                                              match (← do
                                                let v__395 := head_exp_
                                                if (((let mapping28_ : (BitVec 5) :=
                                                       (Sail.BitVec.extractLsb v__395 11 7)
                                                     let mapping27_ : (BitVec 5) :=
                                                       (Sail.BitVec.extractLsb v__395 19 15)
                                                     let mapping26_ : (BitVec 5) :=
                                                       (Sail.BitVec.extractLsb v__395 24 20)
                                                     ((encdec_reg_backwards_matches mapping26_) && ((encdec_reg_backwards_matches
                                                           mapping27_) && (encdec_reg_backwards_matches
                                                           mapping28_)))) && (((Sail.BitVec.extractLsb
                                                           v__395 31 25) == (0b0000000#7 : (BitVec 7))) && (((Sail.BitVec.extractLsb
                                                             v__395 14 12) == (0b111#3 : (BitVec 3))) && ((Sail.BitVec.extractLsb
                                                             v__395 6 0) == (0b0110011#7 : (BitVec 7)))))) : Bool)
                                                then
                                                  (do
                                                    let mapping28_ : (BitVec 5) :=
                                                      (Sail.BitVec.extractLsb v__395 11 7)
                                                    let mapping27_ : (BitVec 5) :=
                                                      (Sail.BitVec.extractLsb v__395 19 15)
                                                    let mapping26_ : (BitVec 5) :=
                                                      (Sail.BitVec.extractLsb v__395 24 20)
                                                    match ((← (encdec_reg_backwards mapping26_)), (← (encdec_reg_backwards
                                                        mapping27_)), (← (encdec_reg_backwards
                                                        mapping28_))) with
                                                    | (rs2, rs1, rd) => (pure (some true)))
                                                else (pure none)) with
                                              | .some result => (pure result)
                                              | none =>
                                                (do
                                                  match (← do
                                                    let v__391 := head_exp_
                                                    if (((let mapping31_ : (BitVec 5) :=
                                                           (Sail.BitVec.extractLsb v__391 11 7)
                                                         let mapping30_ : (BitVec 5) :=
                                                           (Sail.BitVec.extractLsb v__391 19 15)
                                                         let mapping29_ : (BitVec 5) :=
                                                           (Sail.BitVec.extractLsb v__391 24 20)
                                                         ((encdec_reg_backwards_matches mapping29_) && ((encdec_reg_backwards_matches
                                                               mapping30_) && (encdec_reg_backwards_matches
                                                               mapping31_)))) && (((Sail.BitVec.extractLsb
                                                               v__391 31 25) == (0b0000000#7 : (BitVec 7))) && (((Sail.BitVec.extractLsb
                                                                 v__391 14 12) == (0b110#3 : (BitVec 3))) && ((Sail.BitVec.extractLsb
                                                                 v__391 6 0) == (0b0110011#7 : (BitVec 7)))))) : Bool)
                                                    then
                                                      (do
                                                        let mapping31_ : (BitVec 5) :=
                                                          (Sail.BitVec.extractLsb v__391 11 7)
                                                        let mapping30_ : (BitVec 5) :=
                                                          (Sail.BitVec.extractLsb v__391 19 15)
                                                        let mapping29_ : (BitVec 5) :=
                                                          (Sail.BitVec.extractLsb v__391 24 20)
                                                        match ((← (encdec_reg_backwards mapping29_)), (← (encdec_reg_backwards
                                                            mapping30_)), (← (encdec_reg_backwards
                                                            mapping31_))) with
                                                        | (rs2, rs1, rd) => (pure (some true)))
                                                    else (pure none)) with
                                                  | .some result => (pure result)
                                                  | none =>
                                                    (do
                                                      match (← do
                                                        let v__387 := head_exp_
                                                        if (((let mapping34_ : (BitVec 5) :=
                                                               (Sail.BitVec.extractLsb v__387 11 7)
                                                             let mapping33_ : (BitVec 5) :=
                                                               (Sail.BitVec.extractLsb v__387 19 15)
                                                             let mapping32_ : (BitVec 5) :=
                                                               (Sail.BitVec.extractLsb v__387 24 20)
                                                             ((encdec_reg_backwards_matches
                                                                 mapping32_) && ((encdec_reg_backwards_matches
                                                                   mapping33_) && (encdec_reg_backwards_matches
                                                                   mapping34_)))) && (((Sail.BitVec.extractLsb
                                                                   v__387 31 25) == (0b0000000#7 : (BitVec 7))) && (((Sail.BitVec.extractLsb
                                                                     v__387 14 12) == (0b100#3 : (BitVec 3))) && ((Sail.BitVec.extractLsb
                                                                     v__387 6 0) == (0b0110011#7 : (BitVec 7)))))) : Bool)
                                                        then
                                                          (do
                                                            let mapping34_ : (BitVec 5) :=
                                                              (Sail.BitVec.extractLsb v__387 11 7)
                                                            let mapping33_ : (BitVec 5) :=
                                                              (Sail.BitVec.extractLsb v__387 19 15)
                                                            let mapping32_ : (BitVec 5) :=
                                                              (Sail.BitVec.extractLsb v__387 24 20)
                                                            match ((← (encdec_reg_backwards
                                                                mapping32_)), (← (encdec_reg_backwards
                                                                mapping33_)), (← (encdec_reg_backwards
                                                                mapping34_))) with
                                                            | (rs2, rs1, rd) => (pure (some true)))
                                                        else (pure none)) with
                                                      | .some result => (pure result)
                                                      | none =>
                                                        (do
                                                          match (← do
                                                            let v__383 := head_exp_
                                                            if (((let mapping37_ : (BitVec 5) :=
                                                                   (Sail.BitVec.extractLsb v__383 11
                                                                     7)
                                                                 let mapping36_ : (BitVec 5) :=
                                                                   (Sail.BitVec.extractLsb v__383 19
                                                                     15)
                                                                 let mapping35_ : (BitVec 5) :=
                                                                   (Sail.BitVec.extractLsb v__383 24
                                                                     20)
                                                                 ((encdec_reg_backwards_matches
                                                                     mapping35_) && ((encdec_reg_backwards_matches
                                                                       mapping36_) && (encdec_reg_backwards_matches
                                                                       mapping37_)))) && (((Sail.BitVec.extractLsb
                                                                       v__383 31 25) == (0b0000000#7 : (BitVec 7))) && (((Sail.BitVec.extractLsb
                                                                         v__383 14 12) == (0b001#3 : (BitVec 3))) && ((Sail.BitVec.extractLsb
                                                                         v__383 6 0) == (0b0110011#7 : (BitVec 7)))))) : Bool)
                                                            then
                                                              (do
                                                                let mapping37_ : (BitVec 5) :=
                                                                  (Sail.BitVec.extractLsb v__383 11
                                                                    7)
                                                                let mapping36_ : (BitVec 5) :=
                                                                  (Sail.BitVec.extractLsb v__383 19
                                                                    15)
                                                                let mapping35_ : (BitVec 5) :=
                                                                  (Sail.BitVec.extractLsb v__383 24
                                                                    20)
                                                                match ((← (encdec_reg_backwards
                                                                    mapping35_)), (← (encdec_reg_backwards
                                                                    mapping36_)), (← (encdec_reg_backwards
                                                                    mapping37_))) with
                                                                | (rs2, rs1, rd) =>
                                                                  (pure (some true)))
                                                            else (pure none)) with
                                                          | .some result => (pure result)
                                                          | none =>
                                                            (do
                                                              match (← do
                                                                let v__379 := head_exp_
                                                                if (((let mapping40_ : (BitVec 5) :=
                                                                       (Sail.BitVec.extractLsb
                                                                         v__379 11 7)
                                                                     let mapping39_ : (BitVec 5) :=
                                                                       (Sail.BitVec.extractLsb
                                                                         v__379 19 15)
                                                                     let mapping38_ : (BitVec 5) :=
                                                                       (Sail.BitVec.extractLsb
                                                                         v__379 24 20)
                                                                     ((encdec_reg_backwards_matches
                                                                         mapping38_) && ((encdec_reg_backwards_matches
                                                                           mapping39_) && (encdec_reg_backwards_matches
                                                                           mapping40_)))) && (((Sail.BitVec.extractLsb
                                                                           v__379 31 25) == (0b0000000#7 : (BitVec 7))) && (((Sail.BitVec.extractLsb
                                                                             v__379 14 12) == (0b101#3 : (BitVec 3))) && ((Sail.BitVec.extractLsb
                                                                             v__379 6 0) == (0b0110011#7 : (BitVec 7)))))) : Bool)
                                                                then
                                                                  (do
                                                                    let mapping40_ : (BitVec 5) :=
                                                                      (Sail.BitVec.extractLsb v__379
                                                                        11 7)
                                                                    let mapping39_ : (BitVec 5) :=
                                                                      (Sail.BitVec.extractLsb v__379
                                                                        19 15)
                                                                    let mapping38_ : (BitVec 5) :=
                                                                      (Sail.BitVec.extractLsb v__379
                                                                        24 20)
                                                                    match ((← (encdec_reg_backwards
                                                                        mapping38_)), (← (encdec_reg_backwards
                                                                        mapping39_)), (← (encdec_reg_backwards
                                                                        mapping40_))) with
                                                                    | (rs2, rs1, rd) =>
                                                                      (pure (some true)))
                                                                else (pure none)) with
                                                              | .some result => (pure result)
                                                              | none =>
                                                                (do
                                                                  match (← do
                                                                    let v__375 := head_exp_
                                                                    if (((let mapping43_ : (BitVec 5) :=
                                                                           (Sail.BitVec.extractLsb
                                                                             v__375 11 7)
                                                                         let mapping42_ : (BitVec 5) :=
                                                                           (Sail.BitVec.extractLsb
                                                                             v__375 19 15)
                                                                         let mapping41_ : (BitVec 5) :=
                                                                           (Sail.BitVec.extractLsb
                                                                             v__375 24 20)
                                                                         ((encdec_reg_backwards_matches
                                                                             mapping41_) && ((encdec_reg_backwards_matches
                                                                               mapping42_) && (encdec_reg_backwards_matches
                                                                               mapping43_)))) && (((Sail.BitVec.extractLsb
                                                                               v__375 31 25) == (0b0100000#7 : (BitVec 7))) && (((Sail.BitVec.extractLsb
                                                                                 v__375 14 12) == (0b000#3 : (BitVec 3))) && ((Sail.BitVec.extractLsb
                                                                                 v__375 6 0) == (0b0110011#7 : (BitVec 7)))))) : Bool)
                                                                    then
                                                                      (do
                                                                        let mapping43_ : (BitVec 5) :=
                                                                          (Sail.BitVec.extractLsb
                                                                            v__375 11 7)
                                                                        let mapping42_ : (BitVec 5) :=
                                                                          (Sail.BitVec.extractLsb
                                                                            v__375 19 15)
                                                                        let mapping41_ : (BitVec 5) :=
                                                                          (Sail.BitVec.extractLsb
                                                                            v__375 24 20)
                                                                        match ((← (encdec_reg_backwards
                                                                            mapping41_)), (← (encdec_reg_backwards
                                                                            mapping42_)), (← (encdec_reg_backwards
                                                                            mapping43_))) with
                                                                        | (rs2, rs1, rd) =>
                                                                          (pure (some true)))
                                                                    else (pure none)) with
                                                                  | .some result => (pure result)
                                                                  | none =>
                                                                    (do
                                                                      match (← do
                                                                        let v__371 := head_exp_
                                                                        if (((let mapping46_ : (BitVec 5) :=
                                                                               (Sail.BitVec.extractLsb
                                                                                 v__371 11 7)
                                                                             let mapping45_ : (BitVec 5) :=
                                                                               (Sail.BitVec.extractLsb
                                                                                 v__371 19 15)
                                                                             let mapping44_ : (BitVec 5) :=
                                                                               (Sail.BitVec.extractLsb
                                                                                 v__371 24 20)
                                                                             ((encdec_reg_backwards_matches
                                                                                 mapping44_) && ((encdec_reg_backwards_matches
                                                                                   mapping45_) && (encdec_reg_backwards_matches
                                                                                   mapping46_)))) && (((Sail.BitVec.extractLsb
                                                                                   v__371 31 25) == (0b0100000#7 : (BitVec 7))) && (((Sail.BitVec.extractLsb
                                                                                     v__371 14 12) == (0b101#3 : (BitVec 3))) && ((Sail.BitVec.extractLsb
                                                                                     v__371 6 0) == (0b0110011#7 : (BitVec 7)))))) : Bool)
                                                                        then
                                                                          (do
                                                                            let mapping46_ : (BitVec 5) :=
                                                                              (Sail.BitVec.extractLsb
                                                                                v__371 11 7)
                                                                            let mapping45_ : (BitVec 5) :=
                                                                              (Sail.BitVec.extractLsb
                                                                                v__371 19 15)
                                                                            let mapping44_ : (BitVec 5) :=
                                                                              (Sail.BitVec.extractLsb
                                                                                v__371 24 20)
                                                                            match ((← (encdec_reg_backwards
                                                                                mapping44_)), (← (encdec_reg_backwards
                                                                                mapping45_)), (← (encdec_reg_backwards
                                                                                mapping46_))) with
                                                                            | (rs2, rs1, rd) =>
                                                                              (pure (some true)))
                                                                        else (pure none)) with
                                                                      | .some result =>
                                                                        (pure result)
                                                                      | none =>
                                                                        (do
                                                                          match (← do
                                                                            let v__369 := head_exp_
                                                                            if (((let mapping50_ : (BitVec 5) :=
                                                                                   (Sail.BitVec.extractLsb
                                                                                     v__369 11 7)
                                                                                 let mapping49_ : (BitVec 2) :=
                                                                                   (Sail.BitVec.extractLsb
                                                                                     v__369 13 12)
                                                                                 let mapping48_ : (BitVec 1) :=
                                                                                   (Sail.BitVec.extractLsb
                                                                                     v__369 14 14)
                                                                                 let mapping47_ : (BitVec 5) :=
                                                                                   (Sail.BitVec.extractLsb
                                                                                     v__369 19 15)
                                                                                 ((encdec_reg_backwards_matches
                                                                                     mapping47_) && ((bool_bits_backwards_matches
                                                                                       mapping48_) && ((width_enc_backwards_matches
                                                                                         mapping49_) && (encdec_reg_backwards_matches
                                                                                         mapping50_))))) && ((Sail.BitVec.extractLsb
                                                                                     v__369 6 0) == (0b0000011#7 : (BitVec 7)))) : Bool)
                                                                            then
                                                                              (do
                                                                                let mapping50_ : (BitVec 5) :=
                                                                                  (Sail.BitVec.extractLsb
                                                                                    v__369 11 7)
                                                                                let mapping49_ : (BitVec 2) :=
                                                                                  (Sail.BitVec.extractLsb
                                                                                    v__369 13 12)
                                                                                let mapping48_ : (BitVec 1) :=
                                                                                  (Sail.BitVec.extractLsb
                                                                                    v__369 14 14)
                                                                                let mapping47_ : (BitVec 5) :=
                                                                                  (Sail.BitVec.extractLsb
                                                                                    v__369 19 15)
                                                                                match ((← (encdec_reg_backwards
                                                                                    mapping47_)), (bool_bits_backwards
                                                                                  mapping48_), (width_enc_backwards
                                                                                  mapping49_), (← (encdec_reg_backwards
                                                                                    mapping50_))) with
                                                                                | (rs1, is_unsigned, width, rd) =>
                                                                                  (if ((valid_load_encdec
                                                                                       width
                                                                                       is_unsigned) : Bool)
                                                                                  then
                                                                                    (pure (some true))
                                                                                  else (pure none)))
                                                                            else (pure none)) with
                                                                          | .some result =>
                                                                            (pure result)
                                                                          | none =>
                                                                            (do
                                                                              match (← do
                                                                                let v__366 :=
                                                                                  head_exp_
                                                                                if (((let mapping53_ : (BitVec 2) :=
                                                                                       (Sail.BitVec.extractLsb
                                                                                         v__366 13
                                                                                         12)
                                                                                     let mapping52_ : (BitVec 5) :=
                                                                                       (Sail.BitVec.extractLsb
                                                                                         v__366 19
                                                                                         15)
                                                                                     let mapping51_ : (BitVec 5) :=
                                                                                       (Sail.BitVec.extractLsb
                                                                                         v__366 24
                                                                                         20)
                                                                                     ((encdec_reg_backwards_matches
                                                                                         mapping51_) && ((encdec_reg_backwards_matches
                                                                                           mapping52_) && (width_enc_backwards_matches
                                                                                           mapping53_)))) && (((Sail.BitVec.extractLsb
                                                                                           v__366 14
                                                                                           14) == (0#1 : (BitVec 1))) && ((Sail.BitVec.extractLsb
                                                                                           v__366 6
                                                                                           0) == (0b0100011#7 : (BitVec 7))))) : Bool)
                                                                                then
                                                                                  (do
                                                                                    let mapping53_ : (BitVec 2) :=
                                                                                      (Sail.BitVec.extractLsb
                                                                                        v__366 13 12)
                                                                                    let mapping52_ : (BitVec 5) :=
                                                                                      (Sail.BitVec.extractLsb
                                                                                        v__366 19 15)
                                                                                    let mapping51_ : (BitVec 5) :=
                                                                                      (Sail.BitVec.extractLsb
                                                                                        v__366 24 20)
                                                                                    match ((← (encdec_reg_backwards
                                                                                        mapping51_)), (← (encdec_reg_backwards
                                                                                        mapping52_)), (width_enc_backwards
                                                                                      mapping53_)) with
                                                                                    | (rs2, rs1, width) =>
                                                                                      (if ((width ≤b xlen_bytes) : Bool)
                                                                                      then
                                                                                        (pure (some
                                                                                            true))
                                                                                      else
                                                                                        (pure none)))
                                                                                else (pure none)) with
                                                                              | .some result =>
                                                                                (pure result)
                                                                              | none =>
                                                                                (do
                                                                                  match (← do
                                                                                    let v__363 :=
                                                                                      head_exp_
                                                                                    if (((let mapping55_ : (BitVec 5) :=
                                                                                           (Sail.BitVec.extractLsb
                                                                                             v__363
                                                                                             11 7)
                                                                                         let mapping54_ : (BitVec 5) :=
                                                                                           (Sail.BitVec.extractLsb
                                                                                             v__363
                                                                                             19 15)
                                                                                         ((encdec_reg_backwards_matches
                                                                                             mapping54_) && (encdec_reg_backwards_matches
                                                                                             mapping55_))) && (((Sail.BitVec.extractLsb
                                                                                               v__363
                                                                                               14 12) == (0b000#3 : (BitVec 3))) && ((Sail.BitVec.extractLsb
                                                                                               v__363
                                                                                               6 0) == (0b0011011#7 : (BitVec 7))))) : Bool)
                                                                                    then
                                                                                      (do
                                                                                        let mapping55_ : (BitVec 5) :=
                                                                                          (Sail.BitVec.extractLsb
                                                                                            v__363
                                                                                            11 7)
                                                                                        let mapping54_ : (BitVec 5) :=
                                                                                          (Sail.BitVec.extractLsb
                                                                                            v__363
                                                                                            19 15)
                                                                                        match ((← (encdec_reg_backwards
                                                                                            mapping54_)), (← (encdec_reg_backwards
                                                                                            mapping55_))) with
                                                                                        | (rs1, rd) =>
                                                                                          (if ((xlen == 64) : Bool)
                                                                                          then
                                                                                            (pure (some
                                                                                                true))
                                                                                          else
                                                                                            (pure none)))
                                                                                    else (pure none)) with
                                                                                  | .some result =>
                                                                                    (pure result)
                                                                                  | none =>
                                                                                    (do
                                                                                      match (← do
                                                                                        let v__359 :=
                                                                                          head_exp_
                                                                                        if (((let mapping58_ : (BitVec 5) :=
                                                                                               (Sail.BitVec.extractLsb
                                                                                                 v__359
                                                                                                 11
                                                                                                 7)
                                                                                             let mapping57_ : (BitVec 5) :=
                                                                                               (Sail.BitVec.extractLsb
                                                                                                 v__359
                                                                                                 19
                                                                                                 15)
                                                                                             let mapping56_ : (BitVec 5) :=
                                                                                               (Sail.BitVec.extractLsb
                                                                                                 v__359
                                                                                                 24
                                                                                                 20)
                                                                                             ((encdec_reg_backwards_matches
                                                                                                 mapping56_) && ((encdec_reg_backwards_matches
                                                                                                   mapping57_) && (encdec_reg_backwards_matches
                                                                                                   mapping58_)))) && (((Sail.BitVec.extractLsb
                                                                                                   v__359
                                                                                                   31
                                                                                                   25) == (0b0000000#7 : (BitVec 7))) && (((Sail.BitVec.extractLsb
                                                                                                     v__359
                                                                                                     14
                                                                                                     12) == (0b000#3 : (BitVec 3))) && ((Sail.BitVec.extractLsb
                                                                                                     v__359
                                                                                                     6
                                                                                                     0) == (0b0111011#7 : (BitVec 7)))))) : Bool)
                                                                                        then
                                                                                          (do
                                                                                            let mapping58_ : (BitVec 5) :=
                                                                                              (Sail.BitVec.extractLsb
                                                                                                v__359
                                                                                                11 7)
                                                                                            let mapping57_ : (BitVec 5) :=
                                                                                              (Sail.BitVec.extractLsb
                                                                                                v__359
                                                                                                19
                                                                                                15)
                                                                                            let mapping56_ : (BitVec 5) :=
                                                                                              (Sail.BitVec.extractLsb
                                                                                                v__359
                                                                                                24
                                                                                                20)
                                                                                            match ((← (encdec_reg_backwards
                                                                                                mapping56_)), (← (encdec_reg_backwards
                                                                                                mapping57_)), (← (encdec_reg_backwards
                                                                                                mapping58_))) with
                                                                                            | (rs2, rs1, rd) =>
                                                                                              (if ((xlen == 64) : Bool)
                                                                                              then
                                                                                                (pure (some
                                                                                                    true))
                                                                                              else
                                                                                                (pure none)))
                                                                                        else
                                                                                          (pure none)) with
                                                                                      | .some result =>
                                                                                        (pure result)
                                                                                      | none =>
                                                                                        (do
                                                                                          match (← do
                                                                                            let v__355 :=
                                                                                              head_exp_
                                                                                            if (((let mapping61_ : (BitVec 5) :=
                                                                                                   (Sail.BitVec.extractLsb
                                                                                                     v__355
                                                                                                     11
                                                                                                     7)
                                                                                                 let mapping60_ : (BitVec 5) :=
                                                                                                   (Sail.BitVec.extractLsb
                                                                                                     v__355
                                                                                                     19
                                                                                                     15)
                                                                                                 let mapping59_ : (BitVec 5) :=
                                                                                                   (Sail.BitVec.extractLsb
                                                                                                     v__355
                                                                                                     24
                                                                                                     20)
                                                                                                 ((encdec_reg_backwards_matches
                                                                                                     mapping59_) && ((encdec_reg_backwards_matches
                                                                                                       mapping60_) && (encdec_reg_backwards_matches
                                                                                                       mapping61_)))) && (((Sail.BitVec.extractLsb
                                                                                                       v__355
                                                                                                       31
                                                                                                       25) == (0b0100000#7 : (BitVec 7))) && (((Sail.BitVec.extractLsb
                                                                                                         v__355
                                                                                                         14
                                                                                                         12) == (0b000#3 : (BitVec 3))) && ((Sail.BitVec.extractLsb
                                                                                                         v__355
                                                                                                         6
                                                                                                         0) == (0b0111011#7 : (BitVec 7)))))) : Bool)
                                                                                            then
                                                                                              (do
                                                                                                let mapping61_ : (BitVec 5) :=
                                                                                                  (Sail.BitVec.extractLsb
                                                                                                    v__355
                                                                                                    11
                                                                                                    7)
                                                                                                let mapping60_ : (BitVec 5) :=
                                                                                                  (Sail.BitVec.extractLsb
                                                                                                    v__355
                                                                                                    19
                                                                                                    15)
                                                                                                let mapping59_ : (BitVec 5) :=
                                                                                                  (Sail.BitVec.extractLsb
                                                                                                    v__355
                                                                                                    24
                                                                                                    20)
                                                                                                match ((← (encdec_reg_backwards
                                                                                                    mapping59_)), (← (encdec_reg_backwards
                                                                                                    mapping60_)), (← (encdec_reg_backwards
                                                                                                    mapping61_))) with
                                                                                                | (rs2, rs1, rd) =>
                                                                                                  (if ((xlen == 64) : Bool)
                                                                                                  then
                                                                                                    (pure (some
                                                                                                        true))
                                                                                                  else
                                                                                                    (pure none)))
                                                                                            else
                                                                                              (pure none)) with
                                                                                          | .some result =>
                                                                                            (pure result)
                                                                                          | none =>
                                                                                            (do
                                                                                              match (← do
                                                                                                let v__351 :=
                                                                                                  head_exp_
                                                                                                if (((let mapping64_ : (BitVec 5) :=
                                                                                                       (Sail.BitVec.extractLsb
                                                                                                         v__351
                                                                                                         11
                                                                                                         7)
                                                                                                     let mapping63_ : (BitVec 5) :=
                                                                                                       (Sail.BitVec.extractLsb
                                                                                                         v__351
                                                                                                         19
                                                                                                         15)
                                                                                                     let mapping62_ : (BitVec 5) :=
                                                                                                       (Sail.BitVec.extractLsb
                                                                                                         v__351
                                                                                                         24
                                                                                                         20)
                                                                                                     ((encdec_reg_backwards_matches
                                                                                                         mapping62_) && ((encdec_reg_backwards_matches
                                                                                                           mapping63_) && (encdec_reg_backwards_matches
                                                                                                           mapping64_)))) && (((Sail.BitVec.extractLsb
                                                                                                           v__351
                                                                                                           31
                                                                                                           25) == (0b0000000#7 : (BitVec 7))) && (((Sail.BitVec.extractLsb
                                                                                                             v__351
                                                                                                             14
                                                                                                             12) == (0b001#3 : (BitVec 3))) && ((Sail.BitVec.extractLsb
                                                                                                             v__351
                                                                                                             6
                                                                                                             0) == (0b0111011#7 : (BitVec 7)))))) : Bool)
                                                                                                then
                                                                                                  (do
                                                                                                    let mapping64_ : (BitVec 5) :=
                                                                                                      (Sail.BitVec.extractLsb
                                                                                                        v__351
                                                                                                        11
                                                                                                        7)
                                                                                                    let mapping63_ : (BitVec 5) :=
                                                                                                      (Sail.BitVec.extractLsb
                                                                                                        v__351
                                                                                                        19
                                                                                                        15)
                                                                                                    let mapping62_ : (BitVec 5) :=
                                                                                                      (Sail.BitVec.extractLsb
                                                                                                        v__351
                                                                                                        24
                                                                                                        20)
                                                                                                    match ((← (encdec_reg_backwards
                                                                                                        mapping62_)), (← (encdec_reg_backwards
                                                                                                        mapping63_)), (← (encdec_reg_backwards
                                                                                                        mapping64_))) with
                                                                                                    | (rs2, rs1, rd) =>
                                                                                                      (if ((xlen == 64) : Bool)
                                                                                                      then
                                                                                                        (pure (some
                                                                                                            true))
                                                                                                      else
                                                                                                        (pure none)))
                                                                                                else
                                                                                                  (pure none)) with
                                                                                              | .some result =>
                                                                                                (pure result)
                                                                                              | none =>
                                                                                                (do
                                                                                                  match (← do
                                                                                                    let v__347 :=
                                                                                                      head_exp_
                                                                                                    if (((let mapping67_ : (BitVec 5) :=
                                                                                                           (Sail.BitVec.extractLsb
                                                                                                             v__347
                                                                                                             11
                                                                                                             7)
                                                                                                         let mapping66_ : (BitVec 5) :=
                                                                                                           (Sail.BitVec.extractLsb
                                                                                                             v__347
                                                                                                             19
                                                                                                             15)
                                                                                                         let mapping65_ : (BitVec 5) :=
                                                                                                           (Sail.BitVec.extractLsb
                                                                                                             v__347
                                                                                                             24
                                                                                                             20)
                                                                                                         ((encdec_reg_backwards_matches
                                                                                                             mapping65_) && ((encdec_reg_backwards_matches
                                                                                                               mapping66_) && (encdec_reg_backwards_matches
                                                                                                               mapping67_)))) && (((Sail.BitVec.extractLsb
                                                                                                               v__347
                                                                                                               31
                                                                                                               25) == (0b0000000#7 : (BitVec 7))) && (((Sail.BitVec.extractLsb
                                                                                                                 v__347
                                                                                                                 14
                                                                                                                 12) == (0b101#3 : (BitVec 3))) && ((Sail.BitVec.extractLsb
                                                                                                                 v__347
                                                                                                                 6
                                                                                                                 0) == (0b0111011#7 : (BitVec 7)))))) : Bool)
                                                                                                    then
                                                                                                      (do
                                                                                                        let mapping67_ : (BitVec 5) :=
                                                                                                          (Sail.BitVec.extractLsb
                                                                                                            v__347
                                                                                                            11
                                                                                                            7)
                                                                                                        let mapping66_ : (BitVec 5) :=
                                                                                                          (Sail.BitVec.extractLsb
                                                                                                            v__347
                                                                                                            19
                                                                                                            15)
                                                                                                        let mapping65_ : (BitVec 5) :=
                                                                                                          (Sail.BitVec.extractLsb
                                                                                                            v__347
                                                                                                            24
                                                                                                            20)
                                                                                                        match ((← (encdec_reg_backwards
                                                                                                            mapping65_)), (← (encdec_reg_backwards
                                                                                                            mapping66_)), (← (encdec_reg_backwards
                                                                                                            mapping67_))) with
                                                                                                        | (rs2, rs1, rd) =>
                                                                                                          (if ((xlen == 64) : Bool)
                                                                                                          then
                                                                                                            (pure (some
                                                                                                                true))
                                                                                                          else
                                                                                                            (pure none)))
                                                                                                    else
                                                                                                      (pure none)) with
                                                                                                  | .some result =>
                                                                                                    (pure result)
                                                                                                  | none =>
                                                                                                    (do
                                                                                                      match (← do
                                                                                                        let v__343 :=
                                                                                                          head_exp_
                                                                                                        if (((let mapping70_ : (BitVec 5) :=
                                                                                                               (Sail.BitVec.extractLsb
                                                                                                                 v__343
                                                                                                                 11
                                                                                                                 7)
                                                                                                             let mapping69_ : (BitVec 5) :=
                                                                                                               (Sail.BitVec.extractLsb
                                                                                                                 v__343
                                                                                                                 19
                                                                                                                 15)
                                                                                                             let mapping68_ : (BitVec 5) :=
                                                                                                               (Sail.BitVec.extractLsb
                                                                                                                 v__343
                                                                                                                 24
                                                                                                                 20)
                                                                                                             ((encdec_reg_backwards_matches
                                                                                                                 mapping68_) && ((encdec_reg_backwards_matches
                                                                                                                   mapping69_) && (encdec_reg_backwards_matches
                                                                                                                   mapping70_)))) && (((Sail.BitVec.extractLsb
                                                                                                                   v__343
                                                                                                                   31
                                                                                                                   25) == (0b0100000#7 : (BitVec 7))) && (((Sail.BitVec.extractLsb
                                                                                                                     v__343
                                                                                                                     14
                                                                                                                     12) == (0b101#3 : (BitVec 3))) && ((Sail.BitVec.extractLsb
                                                                                                                     v__343
                                                                                                                     6
                                                                                                                     0) == (0b0111011#7 : (BitVec 7)))))) : Bool)
                                                                                                        then
                                                                                                          (do
                                                                                                            let mapping70_ : (BitVec 5) :=
                                                                                                              (Sail.BitVec.extractLsb
                                                                                                                v__343
                                                                                                                11
                                                                                                                7)
                                                                                                            let mapping69_ : (BitVec 5) :=
                                                                                                              (Sail.BitVec.extractLsb
                                                                                                                v__343
                                                                                                                19
                                                                                                                15)
                                                                                                            let mapping68_ : (BitVec 5) :=
                                                                                                              (Sail.BitVec.extractLsb
                                                                                                                v__343
                                                                                                                24
                                                                                                                20)
                                                                                                            match ((← (encdec_reg_backwards
                                                                                                                mapping68_)), (← (encdec_reg_backwards
                                                                                                                mapping69_)), (← (encdec_reg_backwards
                                                                                                                mapping70_))) with
                                                                                                            | (rs2, rs1, rd) =>
                                                                                                              (if ((xlen == 64) : Bool)
                                                                                                              then
                                                                                                                (pure (some
                                                                                                                    true))
                                                                                                              else
                                                                                                                (pure none)))
                                                                                                        else
                                                                                                          (pure none)) with
                                                                                                      | .some result =>
                                                                                                        (pure result)
                                                                                                      | none =>
                                                                                                        (do
                                                                                                          match (← do
                                                                                                            let v__339 :=
                                                                                                              head_exp_
                                                                                                            if (((let mapping72_ : (BitVec 5) :=
                                                                                                                   (Sail.BitVec.extractLsb
                                                                                                                     v__339
                                                                                                                     11
                                                                                                                     7)
                                                                                                                 let mapping71_ : (BitVec 5) :=
                                                                                                                   (Sail.BitVec.extractLsb
                                                                                                                     v__339
                                                                                                                     19
                                                                                                                     15)
                                                                                                                 ((encdec_reg_backwards_matches
                                                                                                                     mapping71_) && (encdec_reg_backwards_matches
                                                                                                                     mapping72_))) && (((Sail.BitVec.extractLsb
                                                                                                                       v__339
                                                                                                                       31
                                                                                                                       25) == (0b0000000#7 : (BitVec 7))) && (((Sail.BitVec.extractLsb
                                                                                                                         v__339
                                                                                                                         14
                                                                                                                         12) == (0b001#3 : (BitVec 3))) && ((Sail.BitVec.extractLsb
                                                                                                                         v__339
                                                                                                                         6
                                                                                                                         0) == (0b0011011#7 : (BitVec 7)))))) : Bool)
                                                                                                            then
                                                                                                              (do
                                                                                                                let mapping72_ : (BitVec 5) :=
                                                                                                                  (Sail.BitVec.extractLsb
                                                                                                                    v__339
                                                                                                                    11
                                                                                                                    7)
                                                                                                                let mapping71_ : (BitVec 5) :=
                                                                                                                  (Sail.BitVec.extractLsb
                                                                                                                    v__339
                                                                                                                    19
                                                                                                                    15)
                                                                                                                match ((← (encdec_reg_backwards
                                                                                                                    mapping71_)), (← (encdec_reg_backwards
                                                                                                                    mapping72_))) with
                                                                                                                | (rs1, rd) =>
                                                                                                                  (if ((xlen == 64) : Bool)
                                                                                                                  then
                                                                                                                    (pure (some
                                                                                                                        true))
                                                                                                                  else
                                                                                                                    (pure none)))
                                                                                                            else
                                                                                                              (pure none)) with
                                                                                                          | .some result =>
                                                                                                            (pure result)
                                                                                                          | none =>
                                                                                                            (do
                                                                                                              match (← do
                                                                                                                let v__335 :=
                                                                                                                  head_exp_
                                                                                                                if (((let mapping74_ : (BitVec 5) :=
                                                                                                                       (Sail.BitVec.extractLsb
                                                                                                                         v__335
                                                                                                                         11
                                                                                                                         7)
                                                                                                                     let mapping73_ : (BitVec 5) :=
                                                                                                                       (Sail.BitVec.extractLsb
                                                                                                                         v__335
                                                                                                                         19
                                                                                                                         15)
                                                                                                                     ((encdec_reg_backwards_matches
                                                                                                                         mapping73_) && (encdec_reg_backwards_matches
                                                                                                                         mapping74_))) && (((Sail.BitVec.extractLsb
                                                                                                                           v__335
                                                                                                                           31
                                                                                                                           25) == (0b0000000#7 : (BitVec 7))) && (((Sail.BitVec.extractLsb
                                                                                                                             v__335
                                                                                                                             14
                                                                                                                             12) == (0b101#3 : (BitVec 3))) && ((Sail.BitVec.extractLsb
                                                                                                                             v__335
                                                                                                                             6
                                                                                                                             0) == (0b0011011#7 : (BitVec 7)))))) : Bool)
                                                                                                                then
                                                                                                                  (do
                                                                                                                    let mapping74_ : (BitVec 5) :=
                                                                                                                      (Sail.BitVec.extractLsb
                                                                                                                        v__335
                                                                                                                        11
                                                                                                                        7)
                                                                                                                    let mapping73_ : (BitVec 5) :=
                                                                                                                      (Sail.BitVec.extractLsb
                                                                                                                        v__335
                                                                                                                        19
                                                                                                                        15)
                                                                                                                    match ((← (encdec_reg_backwards
                                                                                                                        mapping73_)), (← (encdec_reg_backwards
                                                                                                                        mapping74_))) with
                                                                                                                    | (rs1, rd) =>
                                                                                                                      (if ((xlen == 64) : Bool)
                                                                                                                      then
                                                                                                                        (pure (some
                                                                                                                            true))
                                                                                                                      else
                                                                                                                        (pure none)))
                                                                                                                else
                                                                                                                  (pure none)) with
                                                                                                              | .some result =>
                                                                                                                (pure result)
                                                                                                              | none =>
                                                                                                                (do
                                                                                                                  match (← do
                                                                                                                    let v__331 :=
                                                                                                                      head_exp_
                                                                                                                    if (((let mapping76_ : (BitVec 5) :=
                                                                                                                           (Sail.BitVec.extractLsb
                                                                                                                             v__331
                                                                                                                             11
                                                                                                                             7)
                                                                                                                         let mapping75_ : (BitVec 5) :=
                                                                                                                           (Sail.BitVec.extractLsb
                                                                                                                             v__331
                                                                                                                             19
                                                                                                                             15)
                                                                                                                         ((encdec_reg_backwards_matches
                                                                                                                             mapping75_) && (encdec_reg_backwards_matches
                                                                                                                             mapping76_))) && (((Sail.BitVec.extractLsb
                                                                                                                               v__331
                                                                                                                               31
                                                                                                                               25) == (0b0100000#7 : (BitVec 7))) && (((Sail.BitVec.extractLsb
                                                                                                                                 v__331
                                                                                                                                 14
                                                                                                                                 12) == (0b101#3 : (BitVec 3))) && ((Sail.BitVec.extractLsb
                                                                                                                                 v__331
                                                                                                                                 6
                                                                                                                                 0) == (0b0011011#7 : (BitVec 7)))))) : Bool)
                                                                                                                    then
                                                                                                                      (do
                                                                                                                        let mapping76_ : (BitVec 5) :=
                                                                                                                          (Sail.BitVec.extractLsb
                                                                                                                            v__331
                                                                                                                            11
                                                                                                                            7)
                                                                                                                        let mapping75_ : (BitVec 5) :=
                                                                                                                          (Sail.BitVec.extractLsb
                                                                                                                            v__331
                                                                                                                            19
                                                                                                                            15)
                                                                                                                        match ((← (encdec_reg_backwards
                                                                                                                            mapping75_)), (← (encdec_reg_backwards
                                                                                                                            mapping76_))) with
                                                                                                                        | (rs1, rd) =>
                                                                                                                          (if ((xlen == 64) : Bool)
                                                                                                                          then
                                                                                                                            (pure (some
                                                                                                                                true))
                                                                                                                          else
                                                                                                                            (pure none)))
                                                                                                                    else
                                                                                                                      (pure none)) with
                                                                                                                  | .some result =>
                                                                                                                    (pure result)
                                                                                                                  | none =>
                                                                                                                    (do
                                                                                                                      match (← do
                                                                                                                        let v__280 :=
                                                                                                                          head_exp_
                                                                                                                        if ((((Sail.BitVec.extractLsb
                                                                                                                                 v__280
                                                                                                                                 31
                                                                                                                                 28) == (0x0#4 : (BitVec 4))) && ((Sail.BitVec.extractLsb
                                                                                                                                 v__280
                                                                                                                                 19
                                                                                                                                 0) == (0x0000F#20 : (BitVec 20)))) : Bool)
                                                                                                                        then
                                                                                                                          (pure (some
                                                                                                                              true))
                                                                                                                        else
                                                                                                                          (do
                                                                                                                            if ((v__280 == (0x8330000F#32 : (BitVec 32))) : Bool)
                                                                                                                            then
                                                                                                                              (pure (some
                                                                                                                                  true))
                                                                                                                            else
                                                                                                                              (do
                                                                                                                                if ((v__280 == (0x00000073#32 : (BitVec 32))) : Bool)
                                                                                                                                then
                                                                                                                                  (pure (some
                                                                                                                                      true))
                                                                                                                                else
                                                                                                                                  (do
                                                                                                                                    if ((v__280 == (0x30200073#32 : (BitVec 32))) : Bool)
                                                                                                                                    then
                                                                                                                                      (pure (some
                                                                                                                                          true))
                                                                                                                                    else
                                                                                                                                      (do
                                                                                                                                        if ((v__280 == (0x10200073#32 : (BitVec 32))) : Bool)
                                                                                                                                        then
                                                                                                                                          (pure (some
                                                                                                                                              true))
                                                                                                                                        else
                                                                                                                                          (do
                                                                                                                                            if ((v__280 == (0x00100073#32 : (BitVec 32))) : Bool)
                                                                                                                                            then
                                                                                                                                              (pure (some
                                                                                                                                                  true))
                                                                                                                                            else
                                                                                                                                              (do
                                                                                                                                                if ((v__280 == (0x10500073#32 : (BitVec 32))) : Bool)
                                                                                                                                                then
                                                                                                                                                  (pure (some
                                                                                                                                                      true))
                                                                                                                                                else
                                                                                                                                                  (do
                                                                                                                                                    if (((let mapping78_ : (BitVec 5) :=
                                                                                                                                                           (Sail.BitVec.extractLsb
                                                                                                                                                             v__280
                                                                                                                                                             19
                                                                                                                                                             15)
                                                                                                                                                         let mapping77_ : (BitVec 5) :=
                                                                                                                                                           (Sail.BitVec.extractLsb
                                                                                                                                                             v__280
                                                                                                                                                             24
                                                                                                                                                             20)
                                                                                                                                                         ((encdec_reg_backwards_matches
                                                                                                                                                             mapping77_) && (encdec_reg_backwards_matches
                                                                                                                                                             mapping78_))) && (((Sail.BitVec.extractLsb
                                                                                                                                                               v__280
                                                                                                                                                               31
                                                                                                                                                               25) == (0b0001001#7 : (BitVec 7))) && ((Sail.BitVec.extractLsb
                                                                                                                                                               v__280
                                                                                                                                                               14
                                                                                                                                                               0) == (0b000000001110011#15 : (BitVec 15))))) : Bool)
                                                                                                                                                    then
                                                                                                                                                      (do
                                                                                                                                                        let mapping78_ : (BitVec 5) :=
                                                                                                                                                          (Sail.BitVec.extractLsb
                                                                                                                                                            v__280
                                                                                                                                                            19
                                                                                                                                                            15)
                                                                                                                                                        let mapping77_ : (BitVec 5) :=
                                                                                                                                                          (Sail.BitVec.extractLsb
                                                                                                                                                            v__280
                                                                                                                                                            24
                                                                                                                                                            20)
                                                                                                                                                        match ((← (encdec_reg_backwards
                                                                                                                                                            mapping77_)), (← (encdec_reg_backwards
                                                                                                                                                            mapping78_))) with
                                                                                                                                                        | (rs2, rs1) =>
                                                                                                                                                          (do
                                                                                                                                                            if (((← (virtual_memory_supported
                                                                                                                                                                     ())) || (not
                                                                                                                                                                   (true : Bool))) : Bool)
                                                                                                                                                            then
                                                                                                                                                              (pure (some
                                                                                                                                                                  true))
                                                                                                                                                            else
                                                                                                                                                              (pure none)))
                                                                                                                                                    else
                                                                                                                                                      (pure none))))))))) with
                                                                                                                      | .some result =>
                                                                                                                        (pure result)
                                                                                                                      | none =>
                                                                                                                        (do
                                                                                                                          match (← do
                                                                                                                            let v__277 :=
                                                                                                                              head_exp_
                                                                                                                            if (((let mapping80_ : (BitVec 5) :=
                                                                                                                                   (Sail.BitVec.extractLsb
                                                                                                                                     v__277
                                                                                                                                     11
                                                                                                                                     7)
                                                                                                                                 let mapping79_ : (BitVec 5) :=
                                                                                                                                   (Sail.BitVec.extractLsb
                                                                                                                                     v__277
                                                                                                                                     19
                                                                                                                                     15)
                                                                                                                                 ((encdec_reg_backwards_matches
                                                                                                                                     mapping79_) && (encdec_reg_backwards_matches
                                                                                                                                     mapping80_))) && (((Sail.BitVec.extractLsb
                                                                                                                                       v__277
                                                                                                                                       14
                                                                                                                                       12) == (0b000#3 : (BitVec 3))) && ((Sail.BitVec.extractLsb
                                                                                                                                       v__277
                                                                                                                                       6
                                                                                                                                       0) == (0b0001111#7 : (BitVec 7))))) : Bool)
                                                                                                                            then
                                                                                                                              (do
                                                                                                                                let fm : (BitVec 4) :=
                                                                                                                                  (Sail.BitVec.extractLsb
                                                                                                                                    v__277
                                                                                                                                    31
                                                                                                                                    28)
                                                                                                                                let mapping80_ : (BitVec 5) :=
                                                                                                                                  (Sail.BitVec.extractLsb
                                                                                                                                    v__277
                                                                                                                                    11
                                                                                                                                    7)
                                                                                                                                let mapping79_ : (BitVec 5) :=
                                                                                                                                  (Sail.BitVec.extractLsb
                                                                                                                                    v__277
                                                                                                                                    19
                                                                                                                                    15)
                                                                                                                                let fm : (BitVec 4) :=
                                                                                                                                  (Sail.BitVec.extractLsb
                                                                                                                                    v__277
                                                                                                                                    31
                                                                                                                                    28)
                                                                                                                                match ((← (encdec_reg_backwards
                                                                                                                                    mapping79_)), (← (encdec_reg_backwards
                                                                                                                                    mapping80_))) with
                                                                                                                                | (rs, rd) =>
                                                                                                                                  (if ((((fm != 0b0000#4) && (fm != 0b1000#4)) || ((bne
                                                                                                                                           rs
                                                                                                                                           zreg) || (bne
                                                                                                                                           rd
                                                                                                                                           zreg))) : Bool)
                                                                                                                                  then
                                                                                                                                    (pure (some
                                                                                                                                        true))
                                                                                                                                  else
                                                                                                                                    (pure none)))
                                                                                                                            else
                                                                                                                              (pure none)) with
                                                                                                                          | .some result =>
                                                                                                                            (pure result)
                                                                                                                          | none =>
                                                                                                                            (do
                                                                                                                              match (← do
                                                                                                                                let v__274 :=
                                                                                                                                  head_exp_
                                                                                                                                if (((let mapping82_ : (BitVec 5) :=
                                                                                                                                       (Sail.BitVec.extractLsb
                                                                                                                                         v__274
                                                                                                                                         11
                                                                                                                                         7)
                                                                                                                                     let mapping81_ : (BitVec 5) :=
                                                                                                                                       (Sail.BitVec.extractLsb
                                                                                                                                         v__274
                                                                                                                                         19
                                                                                                                                         15)
                                                                                                                                     ((encdec_reg_backwards_matches
                                                                                                                                         mapping81_) && (encdec_reg_backwards_matches
                                                                                                                                         mapping82_))) && (((Sail.BitVec.extractLsb
                                                                                                                                           v__274
                                                                                                                                           14
                                                                                                                                           12) == (0b001#3 : (BitVec 3))) && ((Sail.BitVec.extractLsb
                                                                                                                                           v__274
                                                                                                                                           6
                                                                                                                                           0) == (0b0001111#7 : (BitVec 7))))) : Bool)
                                                                                                                                then
                                                                                                                                  (do
                                                                                                                                    let imm : (BitVec 12) :=
                                                                                                                                      (Sail.BitVec.extractLsb
                                                                                                                                        v__274
                                                                                                                                        31
                                                                                                                                        20)
                                                                                                                                    let mapping82_ : (BitVec 5) :=
                                                                                                                                      (Sail.BitVec.extractLsb
                                                                                                                                        v__274
                                                                                                                                        11
                                                                                                                                        7)
                                                                                                                                    let mapping81_ : (BitVec 5) :=
                                                                                                                                      (Sail.BitVec.extractLsb
                                                                                                                                        v__274
                                                                                                                                        19
                                                                                                                                        15)
                                                                                                                                    let imm : (BitVec 12) :=
                                                                                                                                      (Sail.BitVec.extractLsb
                                                                                                                                        v__274
                                                                                                                                        31
                                                                                                                                        20)
                                                                                                                                    match ((← (encdec_reg_backwards
                                                                                                                                        mapping81_)), (← (encdec_reg_backwards
                                                                                                                                        mapping82_))) with
                                                                                                                                    | (rs, rd) =>
                                                                                                                                      (if (((imm != 0b000000000000#12) || ((bne
                                                                                                                                               rs
                                                                                                                                               zreg) || (bne
                                                                                                                                               rd
                                                                                                                                               zreg))) : Bool)
                                                                                                                                      then
                                                                                                                                        (pure (some
                                                                                                                                            true))
                                                                                                                                      else
                                                                                                                                        (pure none)))
                                                                                                                                else
                                                                                                                                  (pure none)) with
                                                                                                                              | .some result =>
                                                                                                                                (pure result)
                                                                                                                              | none =>
                                                                                                                                (do
                                                                                                                                  match (← do
                                                                                                                                    let v__272 :=
                                                                                                                                      head_exp_
                                                                                                                                    if (((let mapping83_ : (BitVec 5) :=
                                                                                                                                           (Sail.BitVec.extractLsb
                                                                                                                                             v__272
                                                                                                                                             31
                                                                                                                                             27)
                                                                                                                                         let mapping89_ : (BitVec 5) :=
                                                                                                                                           (Sail.BitVec.extractLsb
                                                                                                                                             v__272
                                                                                                                                             11
                                                                                                                                             7)
                                                                                                                                         let mapping88_ : (BitVec 3) :=
                                                                                                                                           (Sail.BitVec.extractLsb
                                                                                                                                             v__272
                                                                                                                                             14
                                                                                                                                             12)
                                                                                                                                         let mapping87_ : (BitVec 5) :=
                                                                                                                                           (Sail.BitVec.extractLsb
                                                                                                                                             v__272
                                                                                                                                             19
                                                                                                                                             15)
                                                                                                                                         let mapping86_ : (BitVec 5) :=
                                                                                                                                           (Sail.BitVec.extractLsb
                                                                                                                                             v__272
                                                                                                                                             24
                                                                                                                                             20)
                                                                                                                                         let mapping85_ : (BitVec 1) :=
                                                                                                                                           (Sail.BitVec.extractLsb
                                                                                                                                             v__272
                                                                                                                                             25
                                                                                                                                             25)
                                                                                                                                         let mapping84_ : (BitVec 1) :=
                                                                                                                                           (Sail.BitVec.extractLsb
                                                                                                                                             v__272
                                                                                                                                             26
                                                                                                                                             26)
                                                                                                                                         let mapping83_ : (BitVec 5) :=
                                                                                                                                           (Sail.BitVec.extractLsb
                                                                                                                                             v__272
                                                                                                                                             31
                                                                                                                                             27)
                                                                                                                                         ((encdec_amoop_backwards_matches
                                                                                                                                             mapping83_) && ((bool_bits_backwards_matches
                                                                                                                                               mapping84_) && ((bool_bits_backwards_matches
                                                                                                                                                 mapping85_) && ((encdec_reg_backwards_matches
                                                                                                                                                   mapping86_) && ((encdec_reg_backwards_matches
                                                                                                                                                     mapping87_) && ((width_enc_wide_backwards_matches
                                                                                                                                                       mapping88_) && (encdec_reg_backwards_matches
                                                                                                                                                       mapping89_)))))))) && ((Sail.BitVec.extractLsb
                                                                                                                                             v__272
                                                                                                                                             6
                                                                                                                                             0) == (0b0101111#7 : (BitVec 7)))) : Bool)
                                                                                                                                    then
                                                                                                                                      (do
                                                                                                                                        let mapping83_ : (BitVec 5) :=
                                                                                                                                          (Sail.BitVec.extractLsb
                                                                                                                                            v__272
                                                                                                                                            31
                                                                                                                                            27)
                                                                                                                                        let mapping89_ : (BitVec 5) :=
                                                                                                                                          (Sail.BitVec.extractLsb
                                                                                                                                            v__272
                                                                                                                                            11
                                                                                                                                            7)
                                                                                                                                        let mapping88_ : (BitVec 3) :=
                                                                                                                                          (Sail.BitVec.extractLsb
                                                                                                                                            v__272
                                                                                                                                            14
                                                                                                                                            12)
                                                                                                                                        let mapping87_ : (BitVec 5) :=
                                                                                                                                          (Sail.BitVec.extractLsb
                                                                                                                                            v__272
                                                                                                                                            19
                                                                                                                                            15)
                                                                                                                                        let mapping86_ : (BitVec 5) :=
                                                                                                                                          (Sail.BitVec.extractLsb
                                                                                                                                            v__272
                                                                                                                                            24
                                                                                                                                            20)
                                                                                                                                        let mapping85_ : (BitVec 1) :=
                                                                                                                                          (Sail.BitVec.extractLsb
                                                                                                                                            v__272
                                                                                                                                            25
                                                                                                                                            25)
                                                                                                                                        let mapping84_ : (BitVec 1) :=
                                                                                                                                          (Sail.BitVec.extractLsb
                                                                                                                                            v__272
                                                                                                                                            26
                                                                                                                                            26)
                                                                                                                                        let mapping83_ : (BitVec 5) :=
                                                                                                                                          (Sail.BitVec.extractLsb
                                                                                                                                            v__272
                                                                                                                                            31
                                                                                                                                            27)
                                                                                                                                        match ((← (encdec_amoop_backwards
                                                                                                                                            mapping83_)), (bool_bits_backwards
                                                                                                                                          mapping84_), (bool_bits_backwards
                                                                                                                                          mapping85_), (← (encdec_reg_backwards
                                                                                                                                            mapping86_)), (← (encdec_reg_backwards
                                                                                                                                            mapping87_)), (← (width_enc_wide_backwards
                                                                                                                                            mapping88_)), (← (encdec_reg_backwards
                                                                                                                                            mapping89_))) with
                                                                                                                                        | (op, aq, rl, rs2, rs1, size, rd) =>
                                                                                                                                          (do
                                                                                                                                            if ((← (amo_encoding_valid
                                                                                                                                                   size
                                                                                                                                                   op
                                                                                                                                                   rs2
                                                                                                                                                   rd)) : Bool)
                                                                                                                                            then
                                                                                                                                              (pure (some
                                                                                                                                                  true))
                                                                                                                                            else
                                                                                                                                              (pure none)))
                                                                                                                                    else
                                                                                                                                      (pure none)) with
                                                                                                                                  | .some result =>
                                                                                                                                    (pure result)
                                                                                                                                  | none =>
                                                                                                                                    (do
                                                                                                                                      match (← do
                                                                                                                                        let v__267 :=
                                                                                                                                          head_exp_
                                                                                                                                        if (((let mapping94_ : (BitVec 5) :=
                                                                                                                                               (Sail.BitVec.extractLsb
                                                                                                                                                 v__267
                                                                                                                                                 11
                                                                                                                                                 7)
                                                                                                                                             let mapping93_ : (BitVec 2) :=
                                                                                                                                               (Sail.BitVec.extractLsb
                                                                                                                                                 v__267
                                                                                                                                                 13
                                                                                                                                                 12)
                                                                                                                                             let mapping92_ : (BitVec 5) :=
                                                                                                                                               (Sail.BitVec.extractLsb
                                                                                                                                                 v__267
                                                                                                                                                 19
                                                                                                                                                 15)
                                                                                                                                             let mapping91_ : (BitVec 1) :=
                                                                                                                                               (Sail.BitVec.extractLsb
                                                                                                                                                 v__267
                                                                                                                                                 25
                                                                                                                                                 25)
                                                                                                                                             let mapping90_ : (BitVec 1) :=
                                                                                                                                               (Sail.BitVec.extractLsb
                                                                                                                                                 v__267
                                                                                                                                                 26
                                                                                                                                                 26)
                                                                                                                                             ((bool_bits_backwards_matches
                                                                                                                                                 mapping90_) && ((bool_bits_backwards_matches
                                                                                                                                                   mapping91_) && ((encdec_reg_backwards_matches
                                                                                                                                                     mapping92_) && ((width_enc_backwards_matches
                                                                                                                                                       mapping93_) && (encdec_reg_backwards_matches
                                                                                                                                                       mapping94_)))))) && (((Sail.BitVec.extractLsb
                                                                                                                                                   v__267
                                                                                                                                                   31
                                                                                                                                                   27) == (0b00010#5 : (BitVec 5))) && (((Sail.BitVec.extractLsb
                                                                                                                                                     v__267
                                                                                                                                                     24
                                                                                                                                                     20) == (0b00000#5 : (BitVec 5))) && (((Sail.BitVec.extractLsb
                                                                                                                                                       v__267
                                                                                                                                                       14
                                                                                                                                                       14) == (0#1 : (BitVec 1))) && ((Sail.BitVec.extractLsb
                                                                                                                                                       v__267
                                                                                                                                                       6
                                                                                                                                                       0) == (0b0101111#7 : (BitVec 7))))))) : Bool)
                                                                                                                                        then
                                                                                                                                          (do
                                                                                                                                            let mapping94_ : (BitVec 5) :=
                                                                                                                                              (Sail.BitVec.extractLsb
                                                                                                                                                v__267
                                                                                                                                                11
                                                                                                                                                7)
                                                                                                                                            let mapping93_ : (BitVec 2) :=
                                                                                                                                              (Sail.BitVec.extractLsb
                                                                                                                                                v__267
                                                                                                                                                13
                                                                                                                                                12)
                                                                                                                                            let mapping92_ : (BitVec 5) :=
                                                                                                                                              (Sail.BitVec.extractLsb
                                                                                                                                                v__267
                                                                                                                                                19
                                                                                                                                                15)
                                                                                                                                            let mapping91_ : (BitVec 1) :=
                                                                                                                                              (Sail.BitVec.extractLsb
                                                                                                                                                v__267
                                                                                                                                                25
                                                                                                                                                25)
                                                                                                                                            let mapping90_ : (BitVec 1) :=
                                                                                                                                              (Sail.BitVec.extractLsb
                                                                                                                                                v__267
                                                                                                                                                26
                                                                                                                                                26)
                                                                                                                                            match ((bool_bits_backwards
                                                                                                                                              mapping90_), (bool_bits_backwards
                                                                                                                                              mapping91_), (← (encdec_reg_backwards
                                                                                                                                                mapping92_)), (width_enc_backwards
                                                                                                                                              mapping93_), (← (encdec_reg_backwards
                                                                                                                                                mapping94_))) with
                                                                                                                                            | (aq, rl, rs1, width, rd) =>
                                                                                                                                              (do
                                                                                                                                                if (((← (currentlyEnabled
                                                                                                                                                         Ext_Zalrsc)) && (lrsc_width_valid
                                                                                                                                                       width)) : Bool)
                                                                                                                                                then
                                                                                                                                                  (pure (some
                                                                                                                                                      true))
                                                                                                                                                else
                                                                                                                                                  (pure none)))
                                                                                                                                        else
                                                                                                                                          (pure none)) with
                                                                                                                                      | .some result =>
                                                                                                                                        (pure result)
                                                                                                                                      | none =>
                                                                                                                                        (do
                                                                                                                                          match (← do
                                                                                                                                            let v__263 :=
                                                                                                                                              head_exp_
                                                                                                                                            if (((let mapping99_ : (BitVec 2) :=
                                                                                                                                                   (Sail.BitVec.extractLsb
                                                                                                                                                     v__263
                                                                                                                                                     13
                                                                                                                                                     12)
                                                                                                                                                 let mapping98_ : (BitVec 5) :=
                                                                                                                                                   (Sail.BitVec.extractLsb
                                                                                                                                                     v__263
                                                                                                                                                     19
                                                                                                                                                     15)
                                                                                                                                                 let mapping97_ : (BitVec 5) :=
                                                                                                                                                   (Sail.BitVec.extractLsb
                                                                                                                                                     v__263
                                                                                                                                                     24
                                                                                                                                                     20)
                                                                                                                                                 let mapping96_ : (BitVec 1) :=
                                                                                                                                                   (Sail.BitVec.extractLsb
                                                                                                                                                     v__263
                                                                                                                                                     25
                                                                                                                                                     25)
                                                                                                                                                 let mapping95_ : (BitVec 1) :=
                                                                                                                                                   (Sail.BitVec.extractLsb
                                                                                                                                                     v__263
                                                                                                                                                     26
                                                                                                                                                     26)
                                                                                                                                                 let mapping100_ : (BitVec 5) :=
                                                                                                                                                   (Sail.BitVec.extractLsb
                                                                                                                                                     v__263
                                                                                                                                                     11
                                                                                                                                                     7)
                                                                                                                                                 ((bool_bits_backwards_matches
                                                                                                                                                     mapping95_) && ((bool_bits_backwards_matches
                                                                                                                                                       mapping96_) && ((encdec_reg_backwards_matches
                                                                                                                                                         mapping97_) && ((encdec_reg_backwards_matches
                                                                                                                                                           mapping98_) && ((width_enc_backwards_matches
                                                                                                                                                             mapping99_) && (encdec_reg_backwards_matches
                                                                                                                                                             mapping100_))))))) && (((Sail.BitVec.extractLsb
                                                                                                                                                       v__263
                                                                                                                                                       31
                                                                                                                                                       27) == (0b00011#5 : (BitVec 5))) && (((Sail.BitVec.extractLsb
                                                                                                                                                         v__263
                                                                                                                                                         14
                                                                                                                                                         14) == (0#1 : (BitVec 1))) && ((Sail.BitVec.extractLsb
                                                                                                                                                         v__263
                                                                                                                                                         6
                                                                                                                                                         0) == (0b0101111#7 : (BitVec 7)))))) : Bool)
                                                                                                                                            then
                                                                                                                                              (do
                                                                                                                                                let mapping99_ : (BitVec 2) :=
                                                                                                                                                  (Sail.BitVec.extractLsb
                                                                                                                                                    v__263
                                                                                                                                                    13
                                                                                                                                                    12)
                                                                                                                                                let mapping98_ : (BitVec 5) :=
                                                                                                                                                  (Sail.BitVec.extractLsb
                                                                                                                                                    v__263
                                                                                                                                                    19
                                                                                                                                                    15)
                                                                                                                                                let mapping97_ : (BitVec 5) :=
                                                                                                                                                  (Sail.BitVec.extractLsb
                                                                                                                                                    v__263
                                                                                                                                                    24
                                                                                                                                                    20)
                                                                                                                                                let mapping96_ : (BitVec 1) :=
                                                                                                                                                  (Sail.BitVec.extractLsb
                                                                                                                                                    v__263
                                                                                                                                                    25
                                                                                                                                                    25)
                                                                                                                                                let mapping95_ : (BitVec 1) :=
                                                                                                                                                  (Sail.BitVec.extractLsb
                                                                                                                                                    v__263
                                                                                                                                                    26
                                                                                                                                                    26)
                                                                                                                                                let mapping100_ : (BitVec 5) :=
                                                                                                                                                  (Sail.BitVec.extractLsb
                                                                                                                                                    v__263
                                                                                                                                                    11
                                                                                                                                                    7)
                                                                                                                                                match ((bool_bits_backwards
                                                                                                                                                  mapping95_), (bool_bits_backwards
                                                                                                                                                  mapping96_), (← (encdec_reg_backwards
                                                                                                                                                    mapping97_)), (← (encdec_reg_backwards
                                                                                                                                                    mapping98_)), (width_enc_backwards
                                                                                                                                                  mapping99_), (← (encdec_reg_backwards
                                                                                                                                                    mapping100_))) with
                                                                                                                                                | (aq, rl, rs2, rs1, width, rd) =>
                                                                                                                                                  (do
                                                                                                                                                    if (((← (currentlyEnabled
                                                                                                                                                             Ext_Zalrsc)) && (lrsc_width_valid
                                                                                                                                                           width)) : Bool)
                                                                                                                                                    then
                                                                                                                                                      (pure (some
                                                                                                                                                          true))
                                                                                                                                                    else
                                                                                                                                                      (pure none)))
                                                                                                                                            else
                                                                                                                                              (pure none)) with
                                                                                                                                          | .some result =>
                                                                                                                                            (pure result)
                                                                                                                                          | none =>
                                                                                                                                            (do
                                                                                                                                              match (← do
                                                                                                                                                let v__260 :=
                                                                                                                                                  head_exp_
                                                                                                                                                if (((let mapping104_ : (BitVec 5) :=
                                                                                                                                                       (Sail.BitVec.extractLsb
                                                                                                                                                         v__260
                                                                                                                                                         11
                                                                                                                                                         7)
                                                                                                                                                     let mapping103_ : (BitVec 3) :=
                                                                                                                                                       (Sail.BitVec.extractLsb
                                                                                                                                                         v__260
                                                                                                                                                         14
                                                                                                                                                         12)
                                                                                                                                                     let mapping102_ : (BitVec 5) :=
                                                                                                                                                       (Sail.BitVec.extractLsb
                                                                                                                                                         v__260
                                                                                                                                                         19
                                                                                                                                                         15)
                                                                                                                                                     let mapping101_ : (BitVec 5) :=
                                                                                                                                                       (Sail.BitVec.extractLsb
                                                                                                                                                         v__260
                                                                                                                                                         24
                                                                                                                                                         20)
                                                                                                                                                     ((encdec_reg_backwards_matches
                                                                                                                                                         mapping101_) && ((encdec_reg_backwards_matches
                                                                                                                                                           mapping102_) && ((encdec_mul_op_backwards_matches
                                                                                                                                                             mapping103_) && (encdec_reg_backwards_matches
                                                                                                                                                             mapping104_))))) && (((Sail.BitVec.extractLsb
                                                                                                                                                           v__260
                                                                                                                                                           31
                                                                                                                                                           25) == (0b0000001#7 : (BitVec 7))) && ((Sail.BitVec.extractLsb
                                                                                                                                                           v__260
                                                                                                                                                           6
                                                                                                                                                           0) == (0b0110011#7 : (BitVec 7))))) : Bool)
                                                                                                                                                then
                                                                                                                                                  (do
                                                                                                                                                    let mapping104_ : (BitVec 5) :=
                                                                                                                                                      (Sail.BitVec.extractLsb
                                                                                                                                                        v__260
                                                                                                                                                        11
                                                                                                                                                        7)
                                                                                                                                                    let mapping103_ : (BitVec 3) :=
                                                                                                                                                      (Sail.BitVec.extractLsb
                                                                                                                                                        v__260
                                                                                                                                                        14
                                                                                                                                                        12)
                                                                                                                                                    let mapping102_ : (BitVec 5) :=
                                                                                                                                                      (Sail.BitVec.extractLsb
                                                                                                                                                        v__260
                                                                                                                                                        19
                                                                                                                                                        15)
                                                                                                                                                    let mapping101_ : (BitVec 5) :=
                                                                                                                                                      (Sail.BitVec.extractLsb
                                                                                                                                                        v__260
                                                                                                                                                        24
                                                                                                                                                        20)
                                                                                                                                                    match ((← (encdec_reg_backwards
                                                                                                                                                        mapping101_)), (← (encdec_reg_backwards
                                                                                                                                                        mapping102_)), (← (encdec_mul_op_backwards
                                                                                                                                                        mapping103_)), (← (encdec_reg_backwards
                                                                                                                                                        mapping104_))) with
                                                                                                                                                    | (rs2, rs1, mul_op, rd) =>
                                                                                                                                                      (do
                                                                                                                                                        if (((← (currentlyEnabled
                                                                                                                                                                 Ext_M)) || (← (currentlyEnabled
                                                                                                                                                                 Ext_Zmmul))) : Bool)
                                                                                                                                                        then
                                                                                                                                                          (pure (some
                                                                                                                                                              true))
                                                                                                                                                        else
                                                                                                                                                          (pure none)))
                                                                                                                                                else
                                                                                                                                                  (pure none)) with
                                                                                                                                              | .some result =>
                                                                                                                                                (pure result)
                                                                                                                                              | none =>
                                                                                                                                                (do
                                                                                                                                                  match (← do
                                                                                                                                                    let v__256 :=
                                                                                                                                                      head_exp_
                                                                                                                                                    if (((let mapping108_ : (BitVec 5) :=
                                                                                                                                                           (Sail.BitVec.extractLsb
                                                                                                                                                             v__256
                                                                                                                                                             11
                                                                                                                                                             7)
                                                                                                                                                         let mapping107_ : (BitVec 1) :=
                                                                                                                                                           (Sail.BitVec.extractLsb
                                                                                                                                                             v__256
                                                                                                                                                             12
                                                                                                                                                             12)
                                                                                                                                                         let mapping106_ : (BitVec 5) :=
                                                                                                                                                           (Sail.BitVec.extractLsb
                                                                                                                                                             v__256
                                                                                                                                                             19
                                                                                                                                                             15)
                                                                                                                                                         let mapping105_ : (BitVec 5) :=
                                                                                                                                                           (Sail.BitVec.extractLsb
                                                                                                                                                             v__256
                                                                                                                                                             24
                                                                                                                                                             20)
                                                                                                                                                         ((encdec_reg_backwards_matches
                                                                                                                                                             mapping105_) && ((encdec_reg_backwards_matches
                                                                                                                                                               mapping106_) && ((bool_bits_backwards_matches
                                                                                                                                                                 mapping107_) && (encdec_reg_backwards_matches
                                                                                                                                                                 mapping108_))))) && (((Sail.BitVec.extractLsb
                                                                                                                                                               v__256
                                                                                                                                                               31
                                                                                                                                                               25) == (0b0000001#7 : (BitVec 7))) && (((Sail.BitVec.extractLsb
                                                                                                                                                                 v__256
                                                                                                                                                                 14
                                                                                                                                                                 13) == (0b10#2 : (BitVec 2))) && ((Sail.BitVec.extractLsb
                                                                                                                                                                 v__256
                                                                                                                                                                 6
                                                                                                                                                                 0) == (0b0110011#7 : (BitVec 7)))))) : Bool)
                                                                                                                                                    then
                                                                                                                                                      (do
                                                                                                                                                        let mapping108_ : (BitVec 5) :=
                                                                                                                                                          (Sail.BitVec.extractLsb
                                                                                                                                                            v__256
                                                                                                                                                            11
                                                                                                                                                            7)
                                                                                                                                                        let mapping107_ : (BitVec 1) :=
                                                                                                                                                          (Sail.BitVec.extractLsb
                                                                                                                                                            v__256
                                                                                                                                                            12
                                                                                                                                                            12)
                                                                                                                                                        let mapping106_ : (BitVec 5) :=
                                                                                                                                                          (Sail.BitVec.extractLsb
                                                                                                                                                            v__256
                                                                                                                                                            19
                                                                                                                                                            15)
                                                                                                                                                        let mapping105_ : (BitVec 5) :=
                                                                                                                                                          (Sail.BitVec.extractLsb
                                                                                                                                                            v__256
                                                                                                                                                            24
                                                                                                                                                            20)
                                                                                                                                                        match ((← (encdec_reg_backwards
                                                                                                                                                            mapping105_)), (← (encdec_reg_backwards
                                                                                                                                                            mapping106_)), (bool_bits_backwards
                                                                                                                                                          mapping107_), (← (encdec_reg_backwards
                                                                                                                                                            mapping108_))) with
                                                                                                                                                        | (rs2, rs1, is_unsigned, rd) =>
                                                                                                                                                          (do
                                                                                                                                                            if ((← (currentlyEnabled
                                                                                                                                                                   Ext_M)) : Bool)
                                                                                                                                                            then
                                                                                                                                                              (pure (some
                                                                                                                                                                  true))
                                                                                                                                                            else
                                                                                                                                                              (pure none)))
                                                                                                                                                    else
                                                                                                                                                      (pure none)) with
                                                                                                                                                  | .some result =>
                                                                                                                                                    (pure result)
                                                                                                                                                  | none =>
                                                                                                                                                    (do
                                                                                                                                                      match (← do
                                                                                                                                                        let v__252 :=
                                                                                                                                                          head_exp_
                                                                                                                                                        if (((let mapping112_ : (BitVec 5) :=
                                                                                                                                                               (Sail.BitVec.extractLsb
                                                                                                                                                                 v__252
                                                                                                                                                                 11
                                                                                                                                                                 7)
                                                                                                                                                             let mapping111_ : (BitVec 1) :=
                                                                                                                                                               (Sail.BitVec.extractLsb
                                                                                                                                                                 v__252
                                                                                                                                                                 12
                                                                                                                                                                 12)
                                                                                                                                                             let mapping110_ : (BitVec 5) :=
                                                                                                                                                               (Sail.BitVec.extractLsb
                                                                                                                                                                 v__252
                                                                                                                                                                 19
                                                                                                                                                                 15)
                                                                                                                                                             let mapping109_ : (BitVec 5) :=
                                                                                                                                                               (Sail.BitVec.extractLsb
                                                                                                                                                                 v__252
                                                                                                                                                                 24
                                                                                                                                                                 20)
                                                                                                                                                             ((encdec_reg_backwards_matches
                                                                                                                                                                 mapping109_) && ((encdec_reg_backwards_matches
                                                                                                                                                                   mapping110_) && ((bool_bits_backwards_matches
                                                                                                                                                                     mapping111_) && (encdec_reg_backwards_matches
                                                                                                                                                                     mapping112_))))) && (((Sail.BitVec.extractLsb
                                                                                                                                                                   v__252
                                                                                                                                                                   31
                                                                                                                                                                   25) == (0b0000001#7 : (BitVec 7))) && (((Sail.BitVec.extractLsb
                                                                                                                                                                     v__252
                                                                                                                                                                     14
                                                                                                                                                                     13) == (0b11#2 : (BitVec 2))) && ((Sail.BitVec.extractLsb
                                                                                                                                                                     v__252
                                                                                                                                                                     6
                                                                                                                                                                     0) == (0b0110011#7 : (BitVec 7)))))) : Bool)
                                                                                                                                                        then
                                                                                                                                                          (do
                                                                                                                                                            let mapping112_ : (BitVec 5) :=
                                                                                                                                                              (Sail.BitVec.extractLsb
                                                                                                                                                                v__252
                                                                                                                                                                11
                                                                                                                                                                7)
                                                                                                                                                            let mapping111_ : (BitVec 1) :=
                                                                                                                                                              (Sail.BitVec.extractLsb
                                                                                                                                                                v__252
                                                                                                                                                                12
                                                                                                                                                                12)
                                                                                                                                                            let mapping110_ : (BitVec 5) :=
                                                                                                                                                              (Sail.BitVec.extractLsb
                                                                                                                                                                v__252
                                                                                                                                                                19
                                                                                                                                                                15)
                                                                                                                                                            let mapping109_ : (BitVec 5) :=
                                                                                                                                                              (Sail.BitVec.extractLsb
                                                                                                                                                                v__252
                                                                                                                                                                24
                                                                                                                                                                20)
                                                                                                                                                            match ((← (encdec_reg_backwards
                                                                                                                                                                mapping109_)), (← (encdec_reg_backwards
                                                                                                                                                                mapping110_)), (bool_bits_backwards
                                                                                                                                                              mapping111_), (← (encdec_reg_backwards
                                                                                                                                                                mapping112_))) with
                                                                                                                                                            | (rs2, rs1, is_unsigned, rd) =>
                                                                                                                                                              (do
                                                                                                                                                                if ((← (currentlyEnabled
                                                                                                                                                                       Ext_M)) : Bool)
                                                                                                                                                                then
                                                                                                                                                                  (pure (some
                                                                                                                                                                      true))
                                                                                                                                                                else
                                                                                                                                                                  (pure none)))
                                                                                                                                                        else
                                                                                                                                                          (pure none)) with
                                                                                                                                                      | .some result =>
                                                                                                                                                        (pure result)
                                                                                                                                                      | none =>
                                                                                                                                                        (do
                                                                                                                                                          match (← do
                                                                                                                                                            let v__248 :=
                                                                                                                                                              head_exp_
                                                                                                                                                            if (((let mapping115_ : (BitVec 5) :=
                                                                                                                                                                   (Sail.BitVec.extractLsb
                                                                                                                                                                     v__248
                                                                                                                                                                     11
                                                                                                                                                                     7)
                                                                                                                                                                 let mapping114_ : (BitVec 5) :=
                                                                                                                                                                   (Sail.BitVec.extractLsb
                                                                                                                                                                     v__248
                                                                                                                                                                     19
                                                                                                                                                                     15)
                                                                                                                                                                 let mapping113_ : (BitVec 5) :=
                                                                                                                                                                   (Sail.BitVec.extractLsb
                                                                                                                                                                     v__248
                                                                                                                                                                     24
                                                                                                                                                                     20)
                                                                                                                                                                 ((encdec_reg_backwards_matches
                                                                                                                                                                     mapping113_) && ((encdec_reg_backwards_matches
                                                                                                                                                                       mapping114_) && (encdec_reg_backwards_matches
                                                                                                                                                                       mapping115_)))) && (((Sail.BitVec.extractLsb
                                                                                                                                                                       v__248
                                                                                                                                                                       31
                                                                                                                                                                       25) == (0b0000001#7 : (BitVec 7))) && (((Sail.BitVec.extractLsb
                                                                                                                                                                         v__248
                                                                                                                                                                         14
                                                                                                                                                                         12) == (0b000#3 : (BitVec 3))) && ((Sail.BitVec.extractLsb
                                                                                                                                                                         v__248
                                                                                                                                                                         6
                                                                                                                                                                         0) == (0b0111011#7 : (BitVec 7)))))) : Bool)
                                                                                                                                                            then
                                                                                                                                                              (do
                                                                                                                                                                let mapping115_ : (BitVec 5) :=
                                                                                                                                                                  (Sail.BitVec.extractLsb
                                                                                                                                                                    v__248
                                                                                                                                                                    11
                                                                                                                                                                    7)
                                                                                                                                                                let mapping114_ : (BitVec 5) :=
                                                                                                                                                                  (Sail.BitVec.extractLsb
                                                                                                                                                                    v__248
                                                                                                                                                                    19
                                                                                                                                                                    15)
                                                                                                                                                                let mapping113_ : (BitVec 5) :=
                                                                                                                                                                  (Sail.BitVec.extractLsb
                                                                                                                                                                    v__248
                                                                                                                                                                    24
                                                                                                                                                                    20)
                                                                                                                                                                match ((← (encdec_reg_backwards
                                                                                                                                                                    mapping113_)), (← (encdec_reg_backwards
                                                                                                                                                                    mapping114_)), (← (encdec_reg_backwards
                                                                                                                                                                    mapping115_))) with
                                                                                                                                                                | (rs2, rs1, rd) =>
                                                                                                                                                                  (do
                                                                                                                                                                    if (((xlen == 64) && ((← (currentlyEnabled
                                                                                                                                                                               Ext_M)) || (← (currentlyEnabled
                                                                                                                                                                               Ext_Zmmul)))) : Bool)
                                                                                                                                                                    then
                                                                                                                                                                      (pure (some
                                                                                                                                                                          true))
                                                                                                                                                                    else
                                                                                                                                                                      (pure none)))
                                                                                                                                                            else
                                                                                                                                                              (pure none)) with
                                                                                                                                                          | .some result =>
                                                                                                                                                            (pure result)
                                                                                                                                                          | none =>
                                                                                                                                                            (do
                                                                                                                                                              match (← do
                                                                                                                                                                let v__244 :=
                                                                                                                                                                  head_exp_
                                                                                                                                                                if (((let mapping119_ : (BitVec 5) :=
                                                                                                                                                                       (Sail.BitVec.extractLsb
                                                                                                                                                                         v__244
                                                                                                                                                                         11
                                                                                                                                                                         7)
                                                                                                                                                                     let mapping118_ : (BitVec 1) :=
                                                                                                                                                                       (Sail.BitVec.extractLsb
                                                                                                                                                                         v__244
                                                                                                                                                                         12
                                                                                                                                                                         12)
                                                                                                                                                                     let mapping117_ : (BitVec 5) :=
                                                                                                                                                                       (Sail.BitVec.extractLsb
                                                                                                                                                                         v__244
                                                                                                                                                                         19
                                                                                                                                                                         15)
                                                                                                                                                                     let mapping116_ : (BitVec 5) :=
                                                                                                                                                                       (Sail.BitVec.extractLsb
                                                                                                                                                                         v__244
                                                                                                                                                                         24
                                                                                                                                                                         20)
                                                                                                                                                                     ((encdec_reg_backwards_matches
                                                                                                                                                                         mapping116_) && ((encdec_reg_backwards_matches
                                                                                                                                                                           mapping117_) && ((bool_bits_backwards_matches
                                                                                                                                                                             mapping118_) && (encdec_reg_backwards_matches
                                                                                                                                                                             mapping119_))))) && (((Sail.BitVec.extractLsb
                                                                                                                                                                           v__244
                                                                                                                                                                           31
                                                                                                                                                                           25) == (0b0000001#7 : (BitVec 7))) && (((Sail.BitVec.extractLsb
                                                                                                                                                                             v__244
                                                                                                                                                                             14
                                                                                                                                                                             13) == (0b10#2 : (BitVec 2))) && ((Sail.BitVec.extractLsb
                                                                                                                                                                             v__244
                                                                                                                                                                             6
                                                                                                                                                                             0) == (0b0111011#7 : (BitVec 7)))))) : Bool)
                                                                                                                                                                then
                                                                                                                                                                  (do
                                                                                                                                                                    let mapping119_ : (BitVec 5) :=
                                                                                                                                                                      (Sail.BitVec.extractLsb
                                                                                                                                                                        v__244
                                                                                                                                                                        11
                                                                                                                                                                        7)
                                                                                                                                                                    let mapping118_ : (BitVec 1) :=
                                                                                                                                                                      (Sail.BitVec.extractLsb
                                                                                                                                                                        v__244
                                                                                                                                                                        12
                                                                                                                                                                        12)
                                                                                                                                                                    let mapping117_ : (BitVec 5) :=
                                                                                                                                                                      (Sail.BitVec.extractLsb
                                                                                                                                                                        v__244
                                                                                                                                                                        19
                                                                                                                                                                        15)
                                                                                                                                                                    let mapping116_ : (BitVec 5) :=
                                                                                                                                                                      (Sail.BitVec.extractLsb
                                                                                                                                                                        v__244
                                                                                                                                                                        24
                                                                                                                                                                        20)
                                                                                                                                                                    match ((← (encdec_reg_backwards
                                                                                                                                                                        mapping116_)), (← (encdec_reg_backwards
                                                                                                                                                                        mapping117_)), (bool_bits_backwards
                                                                                                                                                                      mapping118_), (← (encdec_reg_backwards
                                                                                                                                                                        mapping119_))) with
                                                                                                                                                                    | (rs2, rs1, is_unsigned, rd) =>
                                                                                                                                                                      (do
                                                                                                                                                                        if (((xlen == 64) && (← (currentlyEnabled
                                                                                                                                                                                 Ext_M))) : Bool)
                                                                                                                                                                        then
                                                                                                                                                                          (pure (some
                                                                                                                                                                              true))
                                                                                                                                                                        else
                                                                                                                                                                          (pure none)))
                                                                                                                                                                else
                                                                                                                                                                  (pure none)) with
                                                                                                                                                              | .some result =>
                                                                                                                                                                (pure result)
                                                                                                                                                              | none =>
                                                                                                                                                                (do
                                                                                                                                                                  match (← do
                                                                                                                                                                    let v__240 :=
                                                                                                                                                                      head_exp_
                                                                                                                                                                    if (((let mapping123_ : (BitVec 5) :=
                                                                                                                                                                           (Sail.BitVec.extractLsb
                                                                                                                                                                             v__240
                                                                                                                                                                             11
                                                                                                                                                                             7)
                                                                                                                                                                         let mapping122_ : (BitVec 1) :=
                                                                                                                                                                           (Sail.BitVec.extractLsb
                                                                                                                                                                             v__240
                                                                                                                                                                             12
                                                                                                                                                                             12)
                                                                                                                                                                         let mapping121_ : (BitVec 5) :=
                                                                                                                                                                           (Sail.BitVec.extractLsb
                                                                                                                                                                             v__240
                                                                                                                                                                             19
                                                                                                                                                                             15)
                                                                                                                                                                         let mapping120_ : (BitVec 5) :=
                                                                                                                                                                           (Sail.BitVec.extractLsb
                                                                                                                                                                             v__240
                                                                                                                                                                             24
                                                                                                                                                                             20)
                                                                                                                                                                         ((encdec_reg_backwards_matches
                                                                                                                                                                             mapping120_) && ((encdec_reg_backwards_matches
                                                                                                                                                                               mapping121_) && ((bool_bits_backwards_matches
                                                                                                                                                                                 mapping122_) && (encdec_reg_backwards_matches
                                                                                                                                                                                 mapping123_))))) && (((Sail.BitVec.extractLsb
                                                                                                                                                                               v__240
                                                                                                                                                                               31
                                                                                                                                                                               25) == (0b0000001#7 : (BitVec 7))) && (((Sail.BitVec.extractLsb
                                                                                                                                                                                 v__240
                                                                                                                                                                                 14
                                                                                                                                                                                 13) == (0b11#2 : (BitVec 2))) && ((Sail.BitVec.extractLsb
                                                                                                                                                                                 v__240
                                                                                                                                                                                 6
                                                                                                                                                                                 0) == (0b0111011#7 : (BitVec 7)))))) : Bool)
                                                                                                                                                                    then
                                                                                                                                                                      (do
                                                                                                                                                                        let mapping123_ : (BitVec 5) :=
                                                                                                                                                                          (Sail.BitVec.extractLsb
                                                                                                                                                                            v__240
                                                                                                                                                                            11
                                                                                                                                                                            7)
                                                                                                                                                                        let mapping122_ : (BitVec 1) :=
                                                                                                                                                                          (Sail.BitVec.extractLsb
                                                                                                                                                                            v__240
                                                                                                                                                                            12
                                                                                                                                                                            12)
                                                                                                                                                                        let mapping121_ : (BitVec 5) :=
                                                                                                                                                                          (Sail.BitVec.extractLsb
                                                                                                                                                                            v__240
                                                                                                                                                                            19
                                                                                                                                                                            15)
                                                                                                                                                                        let mapping120_ : (BitVec 5) :=
                                                                                                                                                                          (Sail.BitVec.extractLsb
                                                                                                                                                                            v__240
                                                                                                                                                                            24
                                                                                                                                                                            20)
                                                                                                                                                                        match ((← (encdec_reg_backwards
                                                                                                                                                                            mapping120_)), (← (encdec_reg_backwards
                                                                                                                                                                            mapping121_)), (bool_bits_backwards
                                                                                                                                                                          mapping122_), (← (encdec_reg_backwards
                                                                                                                                                                            mapping123_))) with
                                                                                                                                                                        | (rs2, rs1, is_unsigned, rd) =>
                                                                                                                                                                          (do
                                                                                                                                                                            if (((xlen == 64) && (← (currentlyEnabled
                                                                                                                                                                                     Ext_M))) : Bool)
                                                                                                                                                                            then
                                                                                                                                                                              (pure (some
                                                                                                                                                                                  true))
                                                                                                                                                                            else
                                                                                                                                                                              (pure none)))
                                                                                                                                                                    else
                                                                                                                                                                      (pure none)) with
                                                                                                                                                                  | .some result =>
                                                                                                                                                                    (pure result)
                                                                                                                                                                  | none =>
                                                                                                                                                                    (do
                                                                                                                                                                      match (← do
                                                                                                                                                                        let v__237 :=
                                                                                                                                                                          head_exp_
                                                                                                                                                                        if (((let mapping126_ : (BitVec 5) :=
                                                                                                                                                                               (Sail.BitVec.extractLsb
                                                                                                                                                                                 v__237
                                                                                                                                                                                 11
                                                                                                                                                                                 7)
                                                                                                                                                                             let mapping125_ : (BitVec 2) :=
                                                                                                                                                                               (Sail.BitVec.extractLsb
                                                                                                                                                                                 v__237
                                                                                                                                                                                 13
                                                                                                                                                                                 12)
                                                                                                                                                                             let mapping124_ : (BitVec 5) :=
                                                                                                                                                                               (Sail.BitVec.extractLsb
                                                                                                                                                                                 v__237
                                                                                                                                                                                 19
                                                                                                                                                                                 15)
                                                                                                                                                                             ((encdec_reg_backwards_matches
                                                                                                                                                                                 mapping124_) && ((encdec_csrop_backwards_matches
                                                                                                                                                                                   mapping125_) && (encdec_reg_backwards_matches
                                                                                                                                                                                   mapping126_)))) && (((Sail.BitVec.extractLsb
                                                                                                                                                                                   v__237
                                                                                                                                                                                   14
                                                                                                                                                                                   14) == (0#1 : (BitVec 1))) && ((Sail.BitVec.extractLsb
                                                                                                                                                                                   v__237
                                                                                                                                                                                   6
                                                                                                                                                                                   0) == (0b1110011#7 : (BitVec 7))))) : Bool)
                                                                                                                                                                        then
                                                                                                                                                                          (do
                                                                                                                                                                            let mapping126_ : (BitVec 5) :=
                                                                                                                                                                              (Sail.BitVec.extractLsb
                                                                                                                                                                                v__237
                                                                                                                                                                                11
                                                                                                                                                                                7)
                                                                                                                                                                            let mapping125_ : (BitVec 2) :=
                                                                                                                                                                              (Sail.BitVec.extractLsb
                                                                                                                                                                                v__237
                                                                                                                                                                                13
                                                                                                                                                                                12)
                                                                                                                                                                            let mapping124_ : (BitVec 5) :=
                                                                                                                                                                              (Sail.BitVec.extractLsb
                                                                                                                                                                                v__237
                                                                                                                                                                                19
                                                                                                                                                                                15)
                                                                                                                                                                            match ((← (encdec_reg_backwards
                                                                                                                                                                                mapping124_)), (← (encdec_csrop_backwards
                                                                                                                                                                                mapping125_)), (← (encdec_reg_backwards
                                                                                                                                                                                mapping126_))) with
                                                                                                                                                                            | (rs1, op, rd) =>
                                                                                                                                                                              (do
                                                                                                                                                                                if ((← (currentlyEnabled
                                                                                                                                                                                       Ext_Zicsr)) : Bool)
                                                                                                                                                                                then
                                                                                                                                                                                  (pure (some
                                                                                                                                                                                      true))
                                                                                                                                                                                else
                                                                                                                                                                                  (pure none)))
                                                                                                                                                                        else
                                                                                                                                                                          (pure none)) with
                                                                                                                                                                      | .some result =>
                                                                                                                                                                        (pure result)
                                                                                                                                                                      | none =>
                                                                                                                                                                        (do
                                                                                                                                                                          match (← do
                                                                                                                                                                            let v__234 :=
                                                                                                                                                                              head_exp_
                                                                                                                                                                            if (((let mapping128_ : (BitVec 5) :=
                                                                                                                                                                                   (Sail.BitVec.extractLsb
                                                                                                                                                                                     v__234
                                                                                                                                                                                     11
                                                                                                                                                                                     7)
                                                                                                                                                                                 let mapping127_ : (BitVec 2) :=
                                                                                                                                                                                   (Sail.BitVec.extractLsb
                                                                                                                                                                                     v__234
                                                                                                                                                                                     13
                                                                                                                                                                                     12)
                                                                                                                                                                                 ((encdec_csrop_backwards_matches
                                                                                                                                                                                     mapping127_) && (encdec_reg_backwards_matches
                                                                                                                                                                                     mapping128_))) && (((Sail.BitVec.extractLsb
                                                                                                                                                                                       v__234
                                                                                                                                                                                       14
                                                                                                                                                                                       14) == (1#1 : (BitVec 1))) && ((Sail.BitVec.extractLsb
                                                                                                                                                                                       v__234
                                                                                                                                                                                       6
                                                                                                                                                                                       0) == (0b1110011#7 : (BitVec 7))))) : Bool)
                                                                                                                                                                            then
                                                                                                                                                                              (do
                                                                                                                                                                                let mapping128_ : (BitVec 5) :=
                                                                                                                                                                                  (Sail.BitVec.extractLsb
                                                                                                                                                                                    v__234
                                                                                                                                                                                    11
                                                                                                                                                                                    7)
                                                                                                                                                                                let mapping127_ : (BitVec 2) :=
                                                                                                                                                                                  (Sail.BitVec.extractLsb
                                                                                                                                                                                    v__234
                                                                                                                                                                                    13
                                                                                                                                                                                    12)
                                                                                                                                                                                match ((← (encdec_csrop_backwards
                                                                                                                                                                                    mapping127_)), (← (encdec_reg_backwards
                                                                                                                                                                                    mapping128_))) with
                                                                                                                                                                                | (op, rd) =>
                                                                                                                                                                                  (do
                                                                                                                                                                                    if ((← (currentlyEnabled
                                                                                                                                                                                           Ext_Zicsr)) : Bool)
                                                                                                                                                                                    then
                                                                                                                                                                                      (pure (some
                                                                                                                                                                                          true))
                                                                                                                                                                                    else
                                                                                                                                                                                      (pure none)))
                                                                                                                                                                            else
                                                                                                                                                                              (pure none)) with
                                                                                                                                                                          | .some result =>
                                                                                                                                                                            (pure result)
                                                                                                                                                                          | none =>
                                                                                                                                                                            (do
                                                                                                                                                                              let v__228 :=
                                                                                                                                                                                head_exp_
                                                                                                                                                                              if (((← (currentlyEnabled
                                                                                                                                                                                       Ext_Zifencei)) && (v__228 == (0x0000100F#32 : (BitVec 32)))) : Bool)
                                                                                                                                                                              then
                                                                                                                                                                                (pure true)
                                                                                                                                                                              else
                                                                                                                                                                                (pure true))))))))))))))))))))))))))))))))))))))))))))

def encdec_compressed_forwards (arg_ : instruction) : SailM (BitVec 16) := do
  match arg_ with
  | .C_NOP v__436 =>
    (do
      if ((← (currentlyEnabled Ext_Zca)) : Bool)
      then
        (let imm5 : (BitVec 1) := (Sail.BitVec.extractLsb v__436 5 5)
        let imm5 : (BitVec 1) := (Sail.BitVec.extractLsb v__436 5 5)
        let imm40 : (BitVec 5) := (Sail.BitVec.extractLsb v__436 4 0)
        (pure (0b000#3 +++ ((imm5 : (BitVec 1)) +++ (0b00000#5 +++ ((imm40 : (BitVec 5)) +++ 0b01#2))))))
      else
        (do
          (PreSail.assert false "Pattern match failure at unknown location" : SailM Unit)
          throw Error.Exit))
  | .C_ADDI4SPN (rd, v__437) =>
    (do
      if ((← do
           let nz96 : (BitVec 4) := (Sail.BitVec.extractLsb v__437 7 4)
           let nz96 : (BitVec 4) := (Sail.BitVec.extractLsb v__437 7 4)
           let nz54 : (BitVec 2) := (Sail.BitVec.extractLsb v__437 3 2)
           let nz3 : (BitVec 1) := (Sail.BitVec.extractLsb v__437 1 1)
           let nz2 : (BitVec 1) := (Sail.BitVec.extractLsb v__437 0 0)
           (pure (((nz96 +++ (nz54 +++ (nz3 +++ nz2))) != 0b00000000#8) && (← (currentlyEnabled
                   Ext_Zca))))) : Bool)
      then
        (let nz96 : (BitVec 4) := (Sail.BitVec.extractLsb v__437 7 4)
        let nz96 : (BitVec 4) := (Sail.BitVec.extractLsb v__437 7 4)
        let nz54 : (BitVec 2) := (Sail.BitVec.extractLsb v__437 3 2)
        let nz3 : (BitVec 1) := (Sail.BitVec.extractLsb v__437 1 1)
        let nz2 : (BitVec 1) := (Sail.BitVec.extractLsb v__437 0 0)
        (pure (0b000#3 +++ ((nz54 : (BitVec 2)) +++ ((nz96 : (BitVec 4)) +++ ((nz2 : (BitVec 1)) +++ ((nz3 : (BitVec 1)) +++ ((encdec_creg_forwards
                        rd) +++ 0b00#2))))))))
      else
        (do
          (PreSail.assert false "Pattern match failure at unknown location" : SailM Unit)
          throw Error.Exit))
  | .C_LW (v__438, rs1, rd) =>
    (do
      if ((← (currentlyEnabled Ext_Zca)) : Bool)
      then
        (let ui6 : (BitVec 1) := (Sail.BitVec.extractLsb v__438 4 4)
        let ui6 : (BitVec 1) := (Sail.BitVec.extractLsb v__438 4 4)
        let ui53 : (BitVec 3) := (Sail.BitVec.extractLsb v__438 3 1)
        let ui2 : (BitVec 1) := (Sail.BitVec.extractLsb v__438 0 0)
        (pure (0b010#3 +++ ((ui53 : (BitVec 3)) +++ ((encdec_creg_forwards rs1) +++ ((ui2 : (BitVec 1)) +++ ((ui6 : (BitVec 1)) +++ ((encdec_creg_forwards
                        rd) +++ 0b00#2))))))))
      else
        (do
          (PreSail.assert false "Pattern match failure at unknown location" : SailM Unit)
          throw Error.Exit))
  | .C_LD (v__439, rs1, rd) =>
    (do
      if (((xlen == 64) && (← (currentlyEnabled Ext_Zca))) : Bool)
      then
        (let ui76 : (BitVec 2) := (Sail.BitVec.extractLsb v__439 4 3)
        let ui76 : (BitVec 2) := (Sail.BitVec.extractLsb v__439 4 3)
        let ui53 : (BitVec 3) := (Sail.BitVec.extractLsb v__439 2 0)
        (pure (0b011#3 +++ ((ui53 : (BitVec 3)) +++ ((encdec_creg_forwards rs1) +++ ((ui76 : (BitVec 2)) +++ ((encdec_creg_forwards
                      rd) +++ 0b00#2)))))))
      else
        (do
          (PreSail.assert false "Pattern match failure at unknown location" : SailM Unit)
          throw Error.Exit))
  | .C_SW (v__440, rs1, rs2) =>
    (do
      if ((← (currentlyEnabled Ext_Zca)) : Bool)
      then
        (let ui6 : (BitVec 1) := (Sail.BitVec.extractLsb v__440 4 4)
        let ui6 : (BitVec 1) := (Sail.BitVec.extractLsb v__440 4 4)
        let ui53 : (BitVec 3) := (Sail.BitVec.extractLsb v__440 3 1)
        let ui2 : (BitVec 1) := (Sail.BitVec.extractLsb v__440 0 0)
        (pure (0b110#3 +++ ((ui53 : (BitVec 3)) +++ ((encdec_creg_forwards rs1) +++ ((ui2 : (BitVec 1)) +++ ((ui6 : (BitVec 1)) +++ ((encdec_creg_forwards
                        rs2) +++ 0b00#2))))))))
      else
        (do
          (PreSail.assert false "Pattern match failure at unknown location" : SailM Unit)
          throw Error.Exit))
  | .C_SD (v__441, rs1, rs2) =>
    (do
      if (((xlen == 64) && (← (currentlyEnabled Ext_Zca))) : Bool)
      then
        (let ui76 : (BitVec 2) := (Sail.BitVec.extractLsb v__441 4 3)
        let ui76 : (BitVec 2) := (Sail.BitVec.extractLsb v__441 4 3)
        let ui53 : (BitVec 3) := (Sail.BitVec.extractLsb v__441 2 0)
        (pure (0b111#3 +++ ((ui53 : (BitVec 3)) +++ ((encdec_creg_forwards rs1) +++ ((ui76 : (BitVec 2)) +++ ((encdec_creg_forwards
                      rs2) +++ 0b00#2)))))))
      else
        (do
          (PreSail.assert false "Pattern match failure at unknown location" : SailM Unit)
          throw Error.Exit))
  | .C_ADDI (v__442, rsd) =>
    (do
      if (((bne rsd zreg) && (← (currentlyEnabled Ext_Zca))) : Bool)
      then
        (let imm5 : (BitVec 1) := (Sail.BitVec.extractLsb v__442 5 5)
        let imm5 : (BitVec 1) := (Sail.BitVec.extractLsb v__442 5 5)
        let imm40 : (BitVec 5) := (Sail.BitVec.extractLsb v__442 4 0)
        (pure (0b000#3 +++ ((imm5 : (BitVec 1)) +++ ((encdec_reg_forwards rsd) +++ ((imm40 : (BitVec 5)) +++ 0b01#2))))))
      else
        (do
          (PreSail.assert false "Pattern match failure at unknown location" : SailM Unit)
          throw Error.Exit))
  | .C_JAL v__443 =>
    (do
      if (((xlen == 32) && (← (currentlyEnabled Ext_Zca))) : Bool)
      then
        (let i11 : (BitVec 1) := (Sail.BitVec.extractLsb v__443 10 10)
        let i98 : (BitVec 2) := (Sail.BitVec.extractLsb v__443 8 7)
        let i7 : (BitVec 1) := (Sail.BitVec.extractLsb v__443 6 6)
        let i6 : (BitVec 1) := (Sail.BitVec.extractLsb v__443 5 5)
        let i5 : (BitVec 1) := (Sail.BitVec.extractLsb v__443 4 4)
        let i4 : (BitVec 1) := (Sail.BitVec.extractLsb v__443 3 3)
        let i31 : (BitVec 3) := (Sail.BitVec.extractLsb v__443 2 0)
        let i11 : (BitVec 1) := (Sail.BitVec.extractLsb v__443 10 10)
        let i10 : (BitVec 1) := (Sail.BitVec.extractLsb v__443 9 9)
        (pure (0b001#3 +++ ((i11 : (BitVec 1)) +++ ((i4 : (BitVec 1)) +++ ((i98 : (BitVec 2)) +++ ((i10 : (BitVec 1)) +++ ((i6 : (BitVec 1)) +++ ((i7 : (BitVec 1)) +++ ((i31 : (BitVec 3)) +++ ((i5 : (BitVec 1)) +++ 0b01#2)))))))))))
      else
        (do
          (PreSail.assert false "Pattern match failure at unknown location" : SailM Unit)
          throw Error.Exit))
  | .C_ADDIW (v__444, rsd) =>
    (do
      if (((bne rsd zreg) && ((xlen == 64) && (← (currentlyEnabled Ext_Zca)))) : Bool)
      then
        (let imm5 : (BitVec 1) := (Sail.BitVec.extractLsb v__444 5 5)
        let imm5 : (BitVec 1) := (Sail.BitVec.extractLsb v__444 5 5)
        let imm40 : (BitVec 5) := (Sail.BitVec.extractLsb v__444 4 0)
        (pure (0b001#3 +++ ((imm5 : (BitVec 1)) +++ ((encdec_reg_forwards rsd) +++ ((imm40 : (BitVec 5)) +++ 0b01#2))))))
      else
        (do
          (PreSail.assert false "Pattern match failure at unknown location" : SailM Unit)
          throw Error.Exit))
  | .C_LI (v__445, rd) =>
    (do
      if ((← (currentlyEnabled Ext_Zca)) : Bool)
      then
        (let imm5 : (BitVec 1) := (Sail.BitVec.extractLsb v__445 5 5)
        let imm5 : (BitVec 1) := (Sail.BitVec.extractLsb v__445 5 5)
        let imm40 : (BitVec 5) := (Sail.BitVec.extractLsb v__445 4 0)
        (pure (0b010#3 +++ ((imm5 : (BitVec 1)) +++ ((encdec_reg_forwards rd) +++ ((imm40 : (BitVec 5)) +++ 0b01#2))))))
      else
        (do
          (PreSail.assert false "Pattern match failure at unknown location" : SailM Unit)
          throw Error.Exit))
  | .C_ADDI16SP v__446 =>
    (do
      if ((← do
           let nzi9 : (BitVec 1) := (Sail.BitVec.extractLsb v__446 5 5)
           let nzi9 : (BitVec 1) := (Sail.BitVec.extractLsb v__446 5 5)
           let nzi87 : (BitVec 2) := (Sail.BitVec.extractLsb v__446 4 3)
           let nzi6 : (BitVec 1) := (Sail.BitVec.extractLsb v__446 2 2)
           let nzi5 : (BitVec 1) := (Sail.BitVec.extractLsb v__446 1 1)
           let nzi4 : (BitVec 1) := (Sail.BitVec.extractLsb v__446 0 0)
           (pure (((nzi9 +++ (nzi87 +++ (nzi6 +++ (nzi5 +++ nzi4)))) != 0b000000#6) && (← (currentlyEnabled
                   Ext_Zca))))) : Bool)
      then
        (let nzi9 : (BitVec 1) := (Sail.BitVec.extractLsb v__446 5 5)
        let nzi9 : (BitVec 1) := (Sail.BitVec.extractLsb v__446 5 5)
        let nzi87 : (BitVec 2) := (Sail.BitVec.extractLsb v__446 4 3)
        let nzi6 : (BitVec 1) := (Sail.BitVec.extractLsb v__446 2 2)
        let nzi5 : (BitVec 1) := (Sail.BitVec.extractLsb v__446 1 1)
        let nzi4 : (BitVec 1) := (Sail.BitVec.extractLsb v__446 0 0)
        (pure (0b011#3 +++ ((nzi9 : (BitVec 1)) +++ (0b00010#5 +++ ((nzi4 : (BitVec 1)) +++ ((nzi6 : (BitVec 1)) +++ ((nzi87 : (BitVec 2)) +++ ((nzi5 : (BitVec 1)) +++ 0b01#2)))))))))
      else
        (do
          (PreSail.assert false "Pattern match failure at unknown location" : SailM Unit)
          throw Error.Exit))
  | .C_LUI (v__447, rd) =>
    (do
      if ((← do
           let imm17 : (BitVec 1) := (Sail.BitVec.extractLsb v__447 5 5)
           let imm17 : (BitVec 1) := (Sail.BitVec.extractLsb v__447 5 5)
           let imm1612 : (BitVec 5) := (Sail.BitVec.extractLsb v__447 4 0)
           (pure ((bne rd sp) && (((imm17 +++ imm1612) != 0b000000#6) && (← (currentlyEnabled
                     Ext_Zca)))))) : Bool)
      then
        (let imm17 : (BitVec 1) := (Sail.BitVec.extractLsb v__447 5 5)
        let imm17 : (BitVec 1) := (Sail.BitVec.extractLsb v__447 5 5)
        let imm1612 : (BitVec 5) := (Sail.BitVec.extractLsb v__447 4 0)
        (pure (0b011#3 +++ ((imm17 : (BitVec 1)) +++ ((encdec_reg_forwards rd) +++ ((imm1612 : (BitVec 5)) +++ 0b01#2))))))
      else
        (do
          (PreSail.assert false "Pattern match failure at unknown location" : SailM Unit)
          throw Error.Exit))
  | .C_SRLI (v__448, rsd) =>
    (do
      if ((← do
           let shamt5 : (BitVec 1) := (Sail.BitVec.extractLsb v__448 5 5)
           let shamt5 : (BitVec 1) := (Sail.BitVec.extractLsb v__448 5 5)
           (pure (((xlen == 64) || (shamt5 == 0#1)) && (← (currentlyEnabled Ext_Zca))))) : Bool)
      then
        (let shamt5 : (BitVec 1) := (Sail.BitVec.extractLsb v__448 5 5)
        let shamt5 : (BitVec 1) := (Sail.BitVec.extractLsb v__448 5 5)
        let shamt40 : (BitVec 5) := (Sail.BitVec.extractLsb v__448 4 0)
        (pure (0b100#3 +++ ((shamt5 : (BitVec 1)) +++ (0b00#2 +++ ((encdec_creg_forwards rsd) +++ ((shamt40 : (BitVec 5)) +++ 0b01#2)))))))
      else
        (do
          (PreSail.assert false "Pattern match failure at unknown location" : SailM Unit)
          throw Error.Exit))
  | .C_SRAI (v__449, rsd) =>
    (do
      if ((← do
           let shamt5 : (BitVec 1) := (Sail.BitVec.extractLsb v__449 5 5)
           let shamt5 : (BitVec 1) := (Sail.BitVec.extractLsb v__449 5 5)
           (pure (((xlen == 64) || (shamt5 == 0#1)) && (← (currentlyEnabled Ext_Zca))))) : Bool)
      then
        (let shamt5 : (BitVec 1) := (Sail.BitVec.extractLsb v__449 5 5)
        let shamt5 : (BitVec 1) := (Sail.BitVec.extractLsb v__449 5 5)
        let shamt40 : (BitVec 5) := (Sail.BitVec.extractLsb v__449 4 0)
        (pure (0b100#3 +++ ((shamt5 : (BitVec 1)) +++ (0b01#2 +++ ((encdec_creg_forwards rsd) +++ ((shamt40 : (BitVec 5)) +++ 0b01#2)))))))
      else
        (do
          (PreSail.assert false "Pattern match failure at unknown location" : SailM Unit)
          throw Error.Exit))
  | .C_ANDI (v__450, rsd) =>
    (do
      if ((← (currentlyEnabled Ext_Zca)) : Bool)
      then
        (let i5 : (BitVec 1) := (Sail.BitVec.extractLsb v__450 5 5)
        let i5 : (BitVec 1) := (Sail.BitVec.extractLsb v__450 5 5)
        let i40 : (BitVec 5) := (Sail.BitVec.extractLsb v__450 4 0)
        (pure (0b100#3 +++ ((i5 : (BitVec 1)) +++ (0b10#2 +++ ((encdec_creg_forwards rsd) +++ ((i40 : (BitVec 5)) +++ 0b01#2)))))))
      else
        (do
          (PreSail.assert false "Pattern match failure at unknown location" : SailM Unit)
          throw Error.Exit))
  | .C_SUB (rsd, rs2) =>
    (do
      if ((← (currentlyEnabled Ext_Zca)) : Bool)
      then
        (pure (0b100#3 +++ (0#1 +++ (0b11#2 +++ ((encdec_creg_forwards rsd) +++ (0b00#2 +++ ((encdec_creg_forwards
                        rs2) +++ 0b01#2)))))))
      else
        (do
          (PreSail.assert false "Pattern match failure at unknown location" : SailM Unit)
          throw Error.Exit))
  | .C_XOR (rsd, rs2) =>
    (do
      if ((← (currentlyEnabled Ext_Zca)) : Bool)
      then
        (pure (0b100#3 +++ (0#1 +++ (0b11#2 +++ ((encdec_creg_forwards rsd) +++ (0b01#2 +++ ((encdec_creg_forwards
                        rs2) +++ 0b01#2)))))))
      else
        (do
          (PreSail.assert false "Pattern match failure at unknown location" : SailM Unit)
          throw Error.Exit))
  | .C_OR (rsd, rs2) =>
    (do
      if ((← (currentlyEnabled Ext_Zca)) : Bool)
      then
        (pure (0b100#3 +++ (0#1 +++ (0b11#2 +++ ((encdec_creg_forwards rsd) +++ (0b10#2 +++ ((encdec_creg_forwards
                        rs2) +++ 0b01#2)))))))
      else
        (do
          (PreSail.assert false "Pattern match failure at unknown location" : SailM Unit)
          throw Error.Exit))
  | .C_AND (rsd, rs2) =>
    (do
      if ((← (currentlyEnabled Ext_Zca)) : Bool)
      then
        (pure (0b100#3 +++ (0#1 +++ (0b11#2 +++ ((encdec_creg_forwards rsd) +++ (0b11#2 +++ ((encdec_creg_forwards
                        rs2) +++ 0b01#2)))))))
      else
        (do
          (PreSail.assert false "Pattern match failure at unknown location" : SailM Unit)
          throw Error.Exit))
  | .C_SUBW (rsd, rs2) =>
    (do
      if (((xlen == 64) && (← (currentlyEnabled Ext_Zca))) : Bool)
      then
        (pure (0b100#3 +++ (1#1 +++ (0b11#2 +++ ((encdec_creg_forwards rsd) +++ (0b00#2 +++ ((encdec_creg_forwards
                        rs2) +++ 0b01#2)))))))
      else
        (do
          (PreSail.assert false "Pattern match failure at unknown location" : SailM Unit)
          throw Error.Exit))
  | .C_ADDW (rsd, rs2) =>
    (do
      if (((xlen == 64) && (← (currentlyEnabled Ext_Zca))) : Bool)
      then
        (pure (0b100#3 +++ (1#1 +++ (0b11#2 +++ ((encdec_creg_forwards rsd) +++ (0b01#2 +++ ((encdec_creg_forwards
                        rs2) +++ 0b01#2)))))))
      else
        (do
          (PreSail.assert false "Pattern match failure at unknown location" : SailM Unit)
          throw Error.Exit))
  | .C_J v__451 =>
    (do
      if ((← (currentlyEnabled Ext_Zca)) : Bool)
      then
        (let i11 : (BitVec 1) := (Sail.BitVec.extractLsb v__451 10 10)
        let i98 : (BitVec 2) := (Sail.BitVec.extractLsb v__451 8 7)
        let i7 : (BitVec 1) := (Sail.BitVec.extractLsb v__451 6 6)
        let i6 : (BitVec 1) := (Sail.BitVec.extractLsb v__451 5 5)
        let i5 : (BitVec 1) := (Sail.BitVec.extractLsb v__451 4 4)
        let i4 : (BitVec 1) := (Sail.BitVec.extractLsb v__451 3 3)
        let i31 : (BitVec 3) := (Sail.BitVec.extractLsb v__451 2 0)
        let i11 : (BitVec 1) := (Sail.BitVec.extractLsb v__451 10 10)
        let i10 : (BitVec 1) := (Sail.BitVec.extractLsb v__451 9 9)
        (pure (0b101#3 +++ ((i11 : (BitVec 1)) +++ ((i4 : (BitVec 1)) +++ ((i98 : (BitVec 2)) +++ ((i10 : (BitVec 1)) +++ ((i6 : (BitVec 1)) +++ ((i7 : (BitVec 1)) +++ ((i31 : (BitVec 3)) +++ ((i5 : (BitVec 1)) +++ 0b01#2)))))))))))
      else
        (do
          (PreSail.assert false "Pattern match failure at unknown location" : SailM Unit)
          throw Error.Exit))
  | .C_BEQZ (v__452, rs) =>
    (do
      if ((← (currentlyEnabled Ext_Zca)) : Bool)
      then
        (let i8 : (BitVec 1) := (Sail.BitVec.extractLsb v__452 7 7)
        let i8 : (BitVec 1) := (Sail.BitVec.extractLsb v__452 7 7)
        let i76 : (BitVec 2) := (Sail.BitVec.extractLsb v__452 6 5)
        let i5 : (BitVec 1) := (Sail.BitVec.extractLsb v__452 4 4)
        let i43 : (BitVec 2) := (Sail.BitVec.extractLsb v__452 3 2)
        let i21 : (BitVec 2) := (Sail.BitVec.extractLsb v__452 1 0)
        (pure (0b110#3 +++ ((i8 : (BitVec 1)) +++ ((i43 : (BitVec 2)) +++ ((encdec_creg_forwards rs) +++ ((i76 : (BitVec 2)) +++ ((i21 : (BitVec 2)) +++ ((i5 : (BitVec 1)) +++ 0b01#2)))))))))
      else
        (do
          (PreSail.assert false "Pattern match failure at unknown location" : SailM Unit)
          throw Error.Exit))
  | .C_BNEZ (v__453, rs) =>
    (do
      if ((← (currentlyEnabled Ext_Zca)) : Bool)
      then
        (let i8 : (BitVec 1) := (Sail.BitVec.extractLsb v__453 7 7)
        let i8 : (BitVec 1) := (Sail.BitVec.extractLsb v__453 7 7)
        let i76 : (BitVec 2) := (Sail.BitVec.extractLsb v__453 6 5)
        let i5 : (BitVec 1) := (Sail.BitVec.extractLsb v__453 4 4)
        let i43 : (BitVec 2) := (Sail.BitVec.extractLsb v__453 3 2)
        let i21 : (BitVec 2) := (Sail.BitVec.extractLsb v__453 1 0)
        (pure (0b111#3 +++ ((i8 : (BitVec 1)) +++ ((i43 : (BitVec 2)) +++ ((encdec_creg_forwards rs) +++ ((i76 : (BitVec 2)) +++ ((i21 : (BitVec 2)) +++ ((i5 : (BitVec 1)) +++ 0b01#2)))))))))
      else
        (do
          (PreSail.assert false "Pattern match failure at unknown location" : SailM Unit)
          throw Error.Exit))
  | .C_SLLI (v__454, rsd) =>
    (do
      if ((← do
           let shamt5 : (BitVec 1) := (Sail.BitVec.extractLsb v__454 5 5)
           let shamt5 : (BitVec 1) := (Sail.BitVec.extractLsb v__454 5 5)
           (pure (((xlen == 64) || (shamt5 == 0#1)) && (← (currentlyEnabled Ext_Zca))))) : Bool)
      then
        (let shamt5 : (BitVec 1) := (Sail.BitVec.extractLsb v__454 5 5)
        let shamt5 : (BitVec 1) := (Sail.BitVec.extractLsb v__454 5 5)
        let shamt40 : (BitVec 5) := (Sail.BitVec.extractLsb v__454 4 0)
        (pure (0b000#3 +++ ((shamt5 : (BitVec 1)) +++ ((encdec_reg_forwards rsd) +++ ((shamt40 : (BitVec 5)) +++ 0b10#2))))))
      else
        (do
          (PreSail.assert false "Pattern match failure at unknown location" : SailM Unit)
          throw Error.Exit))
  | .C_LWSP (v__455, rd) =>
    (do
      if (((bne rd zreg) && (← (currentlyEnabled Ext_Zca))) : Bool)
      then
        (let ui76 : (BitVec 2) := (Sail.BitVec.extractLsb v__455 5 4)
        let ui76 : (BitVec 2) := (Sail.BitVec.extractLsb v__455 5 4)
        let ui5 : (BitVec 1) := (Sail.BitVec.extractLsb v__455 3 3)
        let ui42 : (BitVec 3) := (Sail.BitVec.extractLsb v__455 2 0)
        (pure (0b010#3 +++ ((ui5 : (BitVec 1)) +++ ((encdec_reg_forwards rd) +++ ((ui42 : (BitVec 3)) +++ ((ui76 : (BitVec 2)) +++ 0b10#2)))))))
      else
        (do
          (PreSail.assert false "Pattern match failure at unknown location" : SailM Unit)
          throw Error.Exit))
  | .C_LDSP (v__456, rd) =>
    (do
      if (((bne rd zreg) && ((xlen == 64) && (← (currentlyEnabled Ext_Zca)))) : Bool)
      then
        (let ui86 : (BitVec 3) := (Sail.BitVec.extractLsb v__456 5 3)
        let ui86 : (BitVec 3) := (Sail.BitVec.extractLsb v__456 5 3)
        let ui5 : (BitVec 1) := (Sail.BitVec.extractLsb v__456 2 2)
        let ui43 : (BitVec 2) := (Sail.BitVec.extractLsb v__456 1 0)
        (pure (0b011#3 +++ ((ui5 : (BitVec 1)) +++ ((encdec_reg_forwards rd) +++ ((ui43 : (BitVec 2)) +++ ((ui86 : (BitVec 3)) +++ 0b10#2)))))))
      else
        (do
          (PreSail.assert false "Pattern match failure at unknown location" : SailM Unit)
          throw Error.Exit))
  | .C_SWSP (v__457, rs2) =>
    (do
      if ((← (currentlyEnabled Ext_Zca)) : Bool)
      then
        (let ui76 : (BitVec 2) := (Sail.BitVec.extractLsb v__457 5 4)
        let ui76 : (BitVec 2) := (Sail.BitVec.extractLsb v__457 5 4)
        let ui52 : (BitVec 4) := (Sail.BitVec.extractLsb v__457 3 0)
        (pure (0b110#3 +++ ((ui52 : (BitVec 4)) +++ ((ui76 : (BitVec 2)) +++ ((encdec_reg_forwards
                    rs2) +++ 0b10#2))))))
      else
        (do
          (PreSail.assert false "Pattern match failure at unknown location" : SailM Unit)
          throw Error.Exit))
  | .C_SDSP (v__458, rs2) =>
    (do
      if (((xlen == 64) && (← (currentlyEnabled Ext_Zca))) : Bool)
      then
        (let ui86 : (BitVec 3) := (Sail.BitVec.extractLsb v__458 5 3)
        let ui86 : (BitVec 3) := (Sail.BitVec.extractLsb v__458 5 3)
        let ui53 : (BitVec 3) := (Sail.BitVec.extractLsb v__458 2 0)
        (pure (0b111#3 +++ ((ui53 : (BitVec 3)) +++ ((ui86 : (BitVec 3)) +++ ((encdec_reg_forwards
                    rs2) +++ 0b10#2))))))
      else
        (do
          (PreSail.assert false "Pattern match failure at unknown location" : SailM Unit)
          throw Error.Exit))
  | .C_JR rs1 =>
    (do
      if (((bne rs1 zreg) && (← (currentlyEnabled Ext_Zca))) : Bool)
      then (pure (0b100#3 +++ (0#1 +++ ((encdec_reg_forwards rs1) +++ (0b00000#5 +++ 0b10#2)))))
      else
        (do
          (PreSail.assert false "Pattern match failure at unknown location" : SailM Unit)
          throw Error.Exit))
  | .C_JALR rs1 =>
    (do
      if (((bne rs1 zreg) && (← (currentlyEnabled Ext_Zca))) : Bool)
      then (pure (0b100#3 +++ (1#1 +++ ((encdec_reg_forwards rs1) +++ (0b00000#5 +++ 0b10#2)))))
      else
        (do
          (PreSail.assert false "Pattern match failure at unknown location" : SailM Unit)
          throw Error.Exit))
  | .C_MV (rd, rs2) =>
    (do
      if (((bne rs2 zreg) && (← (currentlyEnabled Ext_Zca))) : Bool)
      then
        (pure (0b100#3 +++ (0#1 +++ ((encdec_reg_forwards rd) +++ ((encdec_reg_forwards rs2) +++ 0b10#2)))))
      else
        (do
          (PreSail.assert false "Pattern match failure at unknown location" : SailM Unit)
          throw Error.Exit))
  | .C_EBREAK () =>
    (do
      if ((← (currentlyEnabled Ext_Zca)) : Bool)
      then (pure (0b100#3 +++ (1#1 +++ (0b00000#5 +++ (0b00000#5 +++ 0b10#2)))))
      else
        (do
          (PreSail.assert false "Pattern match failure at unknown location" : SailM Unit)
          throw Error.Exit))
  | .C_ADD (rsd, rs2) =>
    (do
      if (((bne rs2 zreg) && (← (currentlyEnabled Ext_Zca))) : Bool)
      then
        (pure (0b100#3 +++ (1#1 +++ ((encdec_reg_forwards rsd) +++ ((encdec_reg_forwards rs2) +++ 0b10#2)))))
      else
        (do
          (PreSail.assert false "Pattern match failure at unknown location" : SailM Unit)
          throw Error.Exit))
  | .C_ILLEGAL s => (pure s)
  | _ =>
    (do
      (PreSail.assert false "Pattern match failure at unknown location" : SailM Unit)
      throw Error.Exit)

def encdec_compressed_backwards (arg_ : (BitVec 16)) : SailM instruction := do
  let head_exp_ := arg_
  match (← do
    let v__586 := head_exp_
    if (((← (currentlyEnabled Ext_Zca)) && (((Sail.BitVec.extractLsb v__586 15 13) == (0b000#3 : (BitVec 3))) && (((Sail.BitVec.extractLsb
                 v__586 11 7) == (0b00000#5 : (BitVec 5))) && ((Sail.BitVec.extractLsb v__586 1 0) == (0b01#2 : (BitVec 2)))))) : Bool)
    then
      (let imm5 : (BitVec 1) := (Sail.BitVec.extractLsb v__586 12 12)
      let imm40 : (BitVec 5) := (Sail.BitVec.extractLsb v__586 6 2)
      (pure (some (C_NOP ((imm5 : (BitVec 1)) +++ (imm40 : (BitVec 5)))))))
    else
      (do
        if (((let mapping0_ : (BitVec 3) := (Sail.BitVec.extractLsb v__586 4 2)
             (encdec_creg_backwards_matches mapping0_)) && (((Sail.BitVec.extractLsb v__586 15 13) == (0b000#3 : (BitVec 3))) && ((Sail.BitVec.extractLsb
                   v__586 1 0) == (0b00#2 : (BitVec 2))))) : Bool)
        then
          (do
            let nz96 : (BitVec 4) := (Sail.BitVec.extractLsb v__586 10 7)
            let nz54 : (BitVec 2) := (Sail.BitVec.extractLsb v__586 12 11)
            let nz3 : (BitVec 1) := (Sail.BitVec.extractLsb v__586 5 5)
            let nz2 : (BitVec 1) := (Sail.BitVec.extractLsb v__586 6 6)
            let mapping0_ : (BitVec 3) := (Sail.BitVec.extractLsb v__586 4 2)
            let rd := (encdec_creg_backwards mapping0_)
            if ((((nz96 +++ (nz54 +++ (nz3 +++ nz2))) != 0b00000000#8) && (← (currentlyEnabled
                     Ext_Zca))) : Bool)
            then
              (pure (some
                  (C_ADDI4SPN
                    (rd, ((nz96 : (BitVec 4)) +++ ((nz54 : (BitVec 2)) +++ ((nz3 : (BitVec 1)) +++ (nz2 : (BitVec 1)))))))))
            else (pure none))
        else (pure none))) with
  | .some result => (pure result)
  | none =>
    (do
      match (← do
        let v__583 := head_exp_
        if (((let mapping2_ : (BitVec 3) := (Sail.BitVec.extractLsb v__583 4 2)
             let mapping1_ : (BitVec 3) := (Sail.BitVec.extractLsb v__583 9 7)
             ((encdec_creg_backwards_matches mapping1_) && (encdec_creg_backwards_matches mapping2_))) && (((Sail.BitVec.extractLsb
                   v__583 15 13) == (0b010#3 : (BitVec 3))) && ((Sail.BitVec.extractLsb v__583 1 0) == (0b00#2 : (BitVec 2))))) : Bool)
        then
          (do
            let ui6 : (BitVec 1) := (Sail.BitVec.extractLsb v__583 5 5)
            let ui53 : (BitVec 3) := (Sail.BitVec.extractLsb v__583 12 10)
            let ui2 : (BitVec 1) := (Sail.BitVec.extractLsb v__583 6 6)
            let mapping2_ : (BitVec 3) := (Sail.BitVec.extractLsb v__583 4 2)
            let mapping1_ : (BitVec 3) := (Sail.BitVec.extractLsb v__583 9 7)
            match ((encdec_creg_backwards mapping1_), (encdec_creg_backwards mapping2_)) with
            | (rs1, rd) =>
              (do
                if ((← (currentlyEnabled Ext_Zca)) : Bool)
                then
                  (pure (some
                      (C_LW
                        (((ui6 : (BitVec 1)) +++ ((ui53 : (BitVec 3)) +++ (ui2 : (BitVec 1)))), rs1, rd))))
                else (pure none)))
        else (pure none)) with
      | .some result => (pure result)
      | none =>
        (do
          match (← do
            let v__580 := head_exp_
            if (((let mapping4_ : (BitVec 3) := (Sail.BitVec.extractLsb v__580 4 2)
                 let mapping3_ : (BitVec 3) := (Sail.BitVec.extractLsb v__580 9 7)
                 ((encdec_creg_backwards_matches mapping3_) && (encdec_creg_backwards_matches
                     mapping4_))) && (((Sail.BitVec.extractLsb v__580 15 13) == (0b011#3 : (BitVec 3))) && ((Sail.BitVec.extractLsb
                       v__580 1 0) == (0b00#2 : (BitVec 2))))) : Bool)
            then
              (do
                let ui76 : (BitVec 2) := (Sail.BitVec.extractLsb v__580 6 5)
                let ui53 : (BitVec 3) := (Sail.BitVec.extractLsb v__580 12 10)
                let mapping4_ : (BitVec 3) := (Sail.BitVec.extractLsb v__580 4 2)
                let mapping3_ : (BitVec 3) := (Sail.BitVec.extractLsb v__580 9 7)
                match ((encdec_creg_backwards mapping3_), (encdec_creg_backwards mapping4_)) with
                | (rs1, rd) =>
                  (do
                    if (((xlen == 64) && (← (currentlyEnabled Ext_Zca))) : Bool)
                    then
                      (pure (some (C_LD (((ui76 : (BitVec 2)) +++ (ui53 : (BitVec 3))), rs1, rd))))
                    else (pure none)))
            else (pure none)) with
          | .some result => (pure result)
          | none =>
            (do
              match (← do
                let v__577 := head_exp_
                if (((let mapping6_ : (BitVec 3) := (Sail.BitVec.extractLsb v__577 4 2)
                     let mapping5_ : (BitVec 3) := (Sail.BitVec.extractLsb v__577 9 7)
                     ((encdec_creg_backwards_matches mapping5_) && (encdec_creg_backwards_matches
                         mapping6_))) && (((Sail.BitVec.extractLsb v__577 15 13) == (0b110#3 : (BitVec 3))) && ((Sail.BitVec.extractLsb
                           v__577 1 0) == (0b00#2 : (BitVec 2))))) : Bool)
                then
                  (do
                    let ui6 : (BitVec 1) := (Sail.BitVec.extractLsb v__577 5 5)
                    let ui53 : (BitVec 3) := (Sail.BitVec.extractLsb v__577 12 10)
                    let ui2 : (BitVec 1) := (Sail.BitVec.extractLsb v__577 6 6)
                    let mapping6_ : (BitVec 3) := (Sail.BitVec.extractLsb v__577 4 2)
                    let mapping5_ : (BitVec 3) := (Sail.BitVec.extractLsb v__577 9 7)
                    match ((encdec_creg_backwards mapping5_), (encdec_creg_backwards mapping6_)) with
                    | (rs1, rs2) =>
                      (do
                        if ((← (currentlyEnabled Ext_Zca)) : Bool)
                        then
                          (pure (some
                              (C_SW
                                (((ui6 : (BitVec 1)) +++ ((ui53 : (BitVec 3)) +++ (ui2 : (BitVec 1)))), rs1, rs2))))
                        else (pure none)))
                else (pure none)) with
              | .some result => (pure result)
              | none =>
                (do
                  match (← do
                    let v__574 := head_exp_
                    if (((let mapping8_ : (BitVec 3) := (Sail.BitVec.extractLsb v__574 4 2)
                         let mapping7_ : (BitVec 3) := (Sail.BitVec.extractLsb v__574 9 7)
                         ((encdec_creg_backwards_matches mapping7_) && (encdec_creg_backwards_matches
                             mapping8_))) && (((Sail.BitVec.extractLsb v__574 15 13) == (0b111#3 : (BitVec 3))) && ((Sail.BitVec.extractLsb
                               v__574 1 0) == (0b00#2 : (BitVec 2))))) : Bool)
                    then
                      (do
                        let ui76 : (BitVec 2) := (Sail.BitVec.extractLsb v__574 6 5)
                        let ui53 : (BitVec 3) := (Sail.BitVec.extractLsb v__574 12 10)
                        let mapping8_ : (BitVec 3) := (Sail.BitVec.extractLsb v__574 4 2)
                        let mapping7_ : (BitVec 3) := (Sail.BitVec.extractLsb v__574 9 7)
                        match ((encdec_creg_backwards mapping7_), (encdec_creg_backwards mapping8_)) with
                        | (rs1, rs2) =>
                          (do
                            if (((xlen == 64) && (← (currentlyEnabled Ext_Zca))) : Bool)
                            then
                              (pure (some
                                  (C_SD (((ui76 : (BitVec 2)) +++ (ui53 : (BitVec 3))), rs1, rs2))))
                            else (pure none)))
                    else (pure none)) with
                  | .some result => (pure result)
                  | none =>
                    (do
                      match (← do
                        let v__571 := head_exp_
                        if (((let mapping9_ : (BitVec 5) := (Sail.BitVec.extractLsb v__571 11 7)
                             (encdec_reg_backwards_matches mapping9_)) && (((Sail.BitVec.extractLsb
                                   v__571 15 13) == (0b000#3 : (BitVec 3))) && ((Sail.BitVec.extractLsb
                                   v__571 1 0) == (0b01#2 : (BitVec 2))))) : Bool)
                        then
                          (do
                            let mapping9_ : (BitVec 5) := (Sail.BitVec.extractLsb v__571 11 7)
                            let imm5 : (BitVec 1) := (Sail.BitVec.extractLsb v__571 12 12)
                            let imm40 : (BitVec 5) := (Sail.BitVec.extractLsb v__571 6 2)
                            let rsd ← do (encdec_reg_backwards mapping9_)
                            if (((bne rsd zreg) && (← (currentlyEnabled Ext_Zca))) : Bool)
                            then
                              (pure (some
                                  (C_ADDI (((imm5 : (BitVec 1)) +++ (imm40 : (BitVec 5))), rsd))))
                            else (pure none))
                        else (pure none)) with
                      | .some result => (pure result)
                      | none =>
                        (do
                          match (← do
                            let v__565 := head_exp_
                            if ((((xlen == 32) && (← (currentlyEnabled Ext_Zca))) && (((Sail.BitVec.extractLsb
                                       v__565 15 13) == (0b001#3 : (BitVec 3))) && ((Sail.BitVec.extractLsb
                                       v__565 1 0) == (0b01#2 : (BitVec 2))))) : Bool)
                            then
                              (let i98 : (BitVec 2) := (Sail.BitVec.extractLsb v__565 10 9)
                              let i7 : (BitVec 1) := (Sail.BitVec.extractLsb v__565 6 6)
                              let i6 : (BitVec 1) := (Sail.BitVec.extractLsb v__565 7 7)
                              let i5 : (BitVec 1) := (Sail.BitVec.extractLsb v__565 2 2)
                              let i4 : (BitVec 1) := (Sail.BitVec.extractLsb v__565 11 11)
                              let i31 : (BitVec 3) := (Sail.BitVec.extractLsb v__565 5 3)
                              let i11 : (BitVec 1) := (Sail.BitVec.extractLsb v__565 12 12)
                              let i10 : (BitVec 1) := (Sail.BitVec.extractLsb v__565 8 8)
                              (pure (some
                                  (C_JAL
                                    ((i11 : (BitVec 1)) +++ ((i10 : (BitVec 1)) +++ ((i98 : (BitVec 2)) +++ ((i7 : (BitVec 1)) +++ ((i6 : (BitVec 1)) +++ ((i5 : (BitVec 1)) +++ ((i4 : (BitVec 1)) +++ (i31 : (BitVec 3)))))))))))))
                            else
                              (do
                                if (((let mapping10_ : (BitVec 5) :=
                                       (Sail.BitVec.extractLsb v__565 11 7)
                                     (encdec_reg_backwards_matches mapping10_)) && (((Sail.BitVec.extractLsb
                                           v__565 15 13) == (0b001#3 : (BitVec 3))) && ((Sail.BitVec.extractLsb
                                           v__565 1 0) == (0b01#2 : (BitVec 2))))) : Bool)
                                then
                                  (do
                                    let mapping10_ : (BitVec 5) :=
                                      (Sail.BitVec.extractLsb v__565 11 7)
                                    let imm5 : (BitVec 1) := (Sail.BitVec.extractLsb v__565 12 12)
                                    let imm40 : (BitVec 5) := (Sail.BitVec.extractLsb v__565 6 2)
                                    let rsd ← do (encdec_reg_backwards mapping10_)
                                    if (((bne rsd zreg) && ((xlen == 64) && (← (currentlyEnabled
                                               Ext_Zca)))) : Bool)
                                    then
                                      (pure (some
                                          (C_ADDIW
                                            (((imm5 : (BitVec 1)) +++ (imm40 : (BitVec 5))), rsd))))
                                    else (pure none))
                                else (pure none))) with
                          | .some result => (pure result)
                          | none =>
                            (do
                              match (← do
                                let v__562 := head_exp_
                                if (((let mapping11_ : (BitVec 5) :=
                                       (Sail.BitVec.extractLsb v__562 11 7)
                                     (encdec_reg_backwards_matches mapping11_)) && (((Sail.BitVec.extractLsb
                                           v__562 15 13) == (0b010#3 : (BitVec 3))) && ((Sail.BitVec.extractLsb
                                           v__562 1 0) == (0b01#2 : (BitVec 2))))) : Bool)
                                then
                                  (do
                                    let mapping11_ : (BitVec 5) :=
                                      (Sail.BitVec.extractLsb v__562 11 7)
                                    let imm5 : (BitVec 1) := (Sail.BitVec.extractLsb v__562 12 12)
                                    let imm40 : (BitVec 5) := (Sail.BitVec.extractLsb v__562 6 2)
                                    let rd ← do (encdec_reg_backwards mapping11_)
                                    if ((← (currentlyEnabled Ext_Zca)) : Bool)
                                    then
                                      (pure (some
                                          (C_LI (((imm5 : (BitVec 1)) +++ (imm40 : (BitVec 5))), rd))))
                                    else (pure none))
                                else (pure none)) with
                              | .some result => (pure result)
                              | none =>
                                (do
                                  match (← do
                                    let v__555 := head_exp_
                                    if (((← do
                                           let nzi9 : (BitVec 1) :=
                                             (Sail.BitVec.extractLsb v__555 12 12)
                                           let nzi87 : (BitVec 2) :=
                                             (Sail.BitVec.extractLsb v__555 4 3)
                                           let nzi6 : (BitVec 1) :=
                                             (Sail.BitVec.extractLsb v__555 5 5)
                                           let nzi5 : (BitVec 1) :=
                                             (Sail.BitVec.extractLsb v__555 2 2)
                                           let nzi4 : (BitVec 1) :=
                                             (Sail.BitVec.extractLsb v__555 6 6)
                                           (pure (((nzi9 +++ (nzi87 +++ (nzi6 +++ (nzi5 +++ nzi4)))) != 0b000000#6) && (← (currentlyEnabled
                                                   Ext_Zca))))) && (((Sail.BitVec.extractLsb v__555
                                               15 13) == (0b011#3 : (BitVec 3))) && (((Sail.BitVec.extractLsb
                                                 v__555 11 7) == (0b00010#5 : (BitVec 5))) && ((Sail.BitVec.extractLsb
                                                 v__555 1 0) == (0b01#2 : (BitVec 2)))))) : Bool)
                                    then
                                      (let nzi9 : (BitVec 1) :=
                                        (Sail.BitVec.extractLsb v__555 12 12)
                                      let nzi87 : (BitVec 2) := (Sail.BitVec.extractLsb v__555 4 3)
                                      let nzi6 : (BitVec 1) := (Sail.BitVec.extractLsb v__555 5 5)
                                      let nzi5 : (BitVec 1) := (Sail.BitVec.extractLsb v__555 2 2)
                                      let nzi4 : (BitVec 1) := (Sail.BitVec.extractLsb v__555 6 6)
                                      (pure (some
                                          (C_ADDI16SP
                                            ((nzi9 : (BitVec 1)) +++ ((nzi87 : (BitVec 2)) +++ ((nzi6 : (BitVec 1)) +++ ((nzi5 : (BitVec 1)) +++ (nzi4 : (BitVec 1))))))))))
                                    else
                                      (do
                                        if (((let mapping12_ : (BitVec 5) :=
                                               (Sail.BitVec.extractLsb v__555 11 7)
                                             (encdec_reg_backwards_matches mapping12_)) && (((Sail.BitVec.extractLsb
                                                   v__555 15 13) == (0b011#3 : (BitVec 3))) && ((Sail.BitVec.extractLsb
                                                   v__555 1 0) == (0b01#2 : (BitVec 2))))) : Bool)
                                        then
                                          (do
                                            let mapping12_ : (BitVec 5) :=
                                              (Sail.BitVec.extractLsb v__555 11 7)
                                            let imm17 : (BitVec 1) :=
                                              (Sail.BitVec.extractLsb v__555 12 12)
                                            let imm1612 : (BitVec 5) :=
                                              (Sail.BitVec.extractLsb v__555 6 2)
                                            let rd ← do (encdec_reg_backwards mapping12_)
                                            if (((bne rd sp) && (((imm17 +++ imm1612) != 0b000000#6) && (← (currentlyEnabled
                                                       Ext_Zca)))) : Bool)
                                            then
                                              (pure (some
                                                  (C_LUI
                                                    (((imm17 : (BitVec 1)) +++ (imm1612 : (BitVec 5))), rd))))
                                            else (pure none))
                                        else (pure none))) with
                                  | .some result => (pure result)
                                  | none =>
                                    (do
                                      match (← do
                                        let v__551 := head_exp_
                                        if (((let mapping13_ : (BitVec 3) :=
                                               (Sail.BitVec.extractLsb v__551 9 7)
                                             (encdec_creg_backwards_matches mapping13_)) && (((Sail.BitVec.extractLsb
                                                   v__551 15 13) == (0b100#3 : (BitVec 3))) && (((Sail.BitVec.extractLsb
                                                     v__551 11 10) == (0b00#2 : (BitVec 2))) && ((Sail.BitVec.extractLsb
                                                     v__551 1 0) == (0b01#2 : (BitVec 2)))))) : Bool)
                                        then
                                          (do
                                            let shamt5 : (BitVec 1) :=
                                              (Sail.BitVec.extractLsb v__551 12 12)
                                            let shamt40 : (BitVec 5) :=
                                              (Sail.BitVec.extractLsb v__551 6 2)
                                            let mapping13_ : (BitVec 3) :=
                                              (Sail.BitVec.extractLsb v__551 9 7)
                                            let rsd := (encdec_creg_backwards mapping13_)
                                            if ((((xlen == 64) || (shamt5 == 0#1)) && (← (currentlyEnabled
                                                     Ext_Zca))) : Bool)
                                            then
                                              (pure (some
                                                  (C_SRLI
                                                    (((shamt5 : (BitVec 1)) +++ (shamt40 : (BitVec 5))), rsd))))
                                            else (pure none))
                                        else (pure none)) with
                                      | .some result => (pure result)
                                      | none =>
                                        (do
                                          match (← do
                                            let v__547 := head_exp_
                                            if (((let mapping14_ : (BitVec 3) :=
                                                   (Sail.BitVec.extractLsb v__547 9 7)
                                                 (encdec_creg_backwards_matches mapping14_)) && (((Sail.BitVec.extractLsb
                                                       v__547 15 13) == (0b100#3 : (BitVec 3))) && (((Sail.BitVec.extractLsb
                                                         v__547 11 10) == (0b01#2 : (BitVec 2))) && ((Sail.BitVec.extractLsb
                                                         v__547 1 0) == (0b01#2 : (BitVec 2)))))) : Bool)
                                            then
                                              (do
                                                let shamt5 : (BitVec 1) :=
                                                  (Sail.BitVec.extractLsb v__547 12 12)
                                                let shamt40 : (BitVec 5) :=
                                                  (Sail.BitVec.extractLsb v__547 6 2)
                                                let mapping14_ : (BitVec 3) :=
                                                  (Sail.BitVec.extractLsb v__547 9 7)
                                                let rsd := (encdec_creg_backwards mapping14_)
                                                if ((((xlen == 64) || (shamt5 == 0#1)) && (← (currentlyEnabled
                                                         Ext_Zca))) : Bool)
                                                then
                                                  (pure (some
                                                      (C_SRAI
                                                        (((shamt5 : (BitVec 1)) +++ (shamt40 : (BitVec 5))), rsd))))
                                                else (pure none))
                                            else (pure none)) with
                                          | .some result => (pure result)
                                          | none =>
                                            (do
                                              match (← do
                                                let v__543 := head_exp_
                                                if (((let mapping15_ : (BitVec 3) :=
                                                       (Sail.BitVec.extractLsb v__543 9 7)
                                                     (encdec_creg_backwards_matches mapping15_)) && (((Sail.BitVec.extractLsb
                                                           v__543 15 13) == (0b100#3 : (BitVec 3))) && (((Sail.BitVec.extractLsb
                                                             v__543 11 10) == (0b10#2 : (BitVec 2))) && ((Sail.BitVec.extractLsb
                                                             v__543 1 0) == (0b01#2 : (BitVec 2)))))) : Bool)
                                                then
                                                  (do
                                                    let mapping15_ : (BitVec 3) :=
                                                      (Sail.BitVec.extractLsb v__543 9 7)
                                                    let i5 : (BitVec 1) :=
                                                      (Sail.BitVec.extractLsb v__543 12 12)
                                                    let i40 : (BitVec 5) :=
                                                      (Sail.BitVec.extractLsb v__543 6 2)
                                                    let rsd := (encdec_creg_backwards mapping15_)
                                                    if ((← (currentlyEnabled Ext_Zca)) : Bool)
                                                    then
                                                      (pure (some
                                                          (C_ANDI
                                                            (((i5 : (BitVec 1)) +++ (i40 : (BitVec 5))), rsd))))
                                                    else (pure none))
                                                else (pure none)) with
                                              | .some result => (pure result)
                                              | none =>
                                                (do
                                                  match (← do
                                                    let v__537 := head_exp_
                                                    if (((let mapping17_ : (BitVec 3) :=
                                                           (Sail.BitVec.extractLsb v__537 4 2)
                                                         let mapping16_ : (BitVec 3) :=
                                                           (Sail.BitVec.extractLsb v__537 9 7)
                                                         ((encdec_creg_backwards_matches mapping16_) && (encdec_creg_backwards_matches
                                                             mapping17_))) && (((Sail.BitVec.extractLsb
                                                               v__537 15 10) == (0b100011#6 : (BitVec 6))) && (((Sail.BitVec.extractLsb
                                                                 v__537 6 5) == (0b00#2 : (BitVec 2))) && ((Sail.BitVec.extractLsb
                                                                 v__537 1 0) == (0b01#2 : (BitVec 2)))))) : Bool)
                                                    then
                                                      (do
                                                        let mapping17_ : (BitVec 3) :=
                                                          (Sail.BitVec.extractLsb v__537 4 2)
                                                        let mapping16_ : (BitVec 3) :=
                                                          (Sail.BitVec.extractLsb v__537 9 7)
                                                        match ((encdec_creg_backwards mapping16_), (encdec_creg_backwards
                                                          mapping17_)) with
                                                        | (rsd, rs2) =>
                                                          (do
                                                            if ((← (currentlyEnabled Ext_Zca)) : Bool)
                                                            then (pure (some (C_SUB (rsd, rs2))))
                                                            else (pure none)))
                                                    else (pure none)) with
                                                  | .some result => (pure result)
                                                  | none =>
                                                    (do
                                                      match (← do
                                                        let v__531 := head_exp_
                                                        if (((let mapping19_ : (BitVec 3) :=
                                                               (Sail.BitVec.extractLsb v__531 4 2)
                                                             let mapping18_ : (BitVec 3) :=
                                                               (Sail.BitVec.extractLsb v__531 9 7)
                                                             ((encdec_creg_backwards_matches
                                                                 mapping18_) && (encdec_creg_backwards_matches
                                                                 mapping19_))) && (((Sail.BitVec.extractLsb
                                                                   v__531 15 10) == (0b100011#6 : (BitVec 6))) && (((Sail.BitVec.extractLsb
                                                                     v__531 6 5) == (0b01#2 : (BitVec 2))) && ((Sail.BitVec.extractLsb
                                                                     v__531 1 0) == (0b01#2 : (BitVec 2)))))) : Bool)
                                                        then
                                                          (do
                                                            let mapping19_ : (BitVec 3) :=
                                                              (Sail.BitVec.extractLsb v__531 4 2)
                                                            let mapping18_ : (BitVec 3) :=
                                                              (Sail.BitVec.extractLsb v__531 9 7)
                                                            match ((encdec_creg_backwards mapping18_), (encdec_creg_backwards
                                                              mapping19_)) with
                                                            | (rsd, rs2) =>
                                                              (do
                                                                if ((← (currentlyEnabled Ext_Zca)) : Bool)
                                                                then
                                                                  (pure (some (C_XOR (rsd, rs2))))
                                                                else (pure none)))
                                                        else (pure none)) with
                                                      | .some result => (pure result)
                                                      | none =>
                                                        (do
                                                          match (← do
                                                            let v__525 := head_exp_
                                                            if (((let mapping21_ : (BitVec 3) :=
                                                                   (Sail.BitVec.extractLsb v__525 4
                                                                     2)
                                                                 let mapping20_ : (BitVec 3) :=
                                                                   (Sail.BitVec.extractLsb v__525 9
                                                                     7)
                                                                 ((encdec_creg_backwards_matches
                                                                     mapping20_) && (encdec_creg_backwards_matches
                                                                     mapping21_))) && (((Sail.BitVec.extractLsb
                                                                       v__525 15 10) == (0b100011#6 : (BitVec 6))) && (((Sail.BitVec.extractLsb
                                                                         v__525 6 5) == (0b10#2 : (BitVec 2))) && ((Sail.BitVec.extractLsb
                                                                         v__525 1 0) == (0b01#2 : (BitVec 2)))))) : Bool)
                                                            then
                                                              (do
                                                                let mapping21_ : (BitVec 3) :=
                                                                  (Sail.BitVec.extractLsb v__525 4 2)
                                                                let mapping20_ : (BitVec 3) :=
                                                                  (Sail.BitVec.extractLsb v__525 9 7)
                                                                match ((encdec_creg_backwards
                                                                  mapping20_), (encdec_creg_backwards
                                                                  mapping21_)) with
                                                                | (rsd, rs2) =>
                                                                  (do
                                                                    if ((← (currentlyEnabled
                                                                           Ext_Zca)) : Bool)
                                                                    then
                                                                      (pure (some (C_OR (rsd, rs2))))
                                                                    else (pure none)))
                                                            else (pure none)) with
                                                          | .some result => (pure result)
                                                          | none =>
                                                            (do
                                                              match (← do
                                                                let v__519 := head_exp_
                                                                if (((let mapping23_ : (BitVec 3) :=
                                                                       (Sail.BitVec.extractLsb
                                                                         v__519 4 2)
                                                                     let mapping22_ : (BitVec 3) :=
                                                                       (Sail.BitVec.extractLsb
                                                                         v__519 9 7)
                                                                     ((encdec_creg_backwards_matches
                                                                         mapping22_) && (encdec_creg_backwards_matches
                                                                         mapping23_))) && (((Sail.BitVec.extractLsb
                                                                           v__519 15 10) == (0b100011#6 : (BitVec 6))) && (((Sail.BitVec.extractLsb
                                                                             v__519 6 5) == (0b11#2 : (BitVec 2))) && ((Sail.BitVec.extractLsb
                                                                             v__519 1 0) == (0b01#2 : (BitVec 2)))))) : Bool)
                                                                then
                                                                  (do
                                                                    let mapping23_ : (BitVec 3) :=
                                                                      (Sail.BitVec.extractLsb v__519
                                                                        4 2)
                                                                    let mapping22_ : (BitVec 3) :=
                                                                      (Sail.BitVec.extractLsb v__519
                                                                        9 7)
                                                                    match ((encdec_creg_backwards
                                                                      mapping22_), (encdec_creg_backwards
                                                                      mapping23_)) with
                                                                    | (rsd, rs2) =>
                                                                      (do
                                                                        if ((← (currentlyEnabled
                                                                               Ext_Zca)) : Bool)
                                                                        then
                                                                          (pure (some
                                                                              (C_AND (rsd, rs2))))
                                                                        else (pure none)))
                                                                else (pure none)) with
                                                              | .some result => (pure result)
                                                              | none =>
                                                                (do
                                                                  match (← do
                                                                    let v__513 := head_exp_
                                                                    if (((let mapping25_ : (BitVec 3) :=
                                                                           (Sail.BitVec.extractLsb
                                                                             v__513 4 2)
                                                                         let mapping24_ : (BitVec 3) :=
                                                                           (Sail.BitVec.extractLsb
                                                                             v__513 9 7)
                                                                         ((encdec_creg_backwards_matches
                                                                             mapping24_) && (encdec_creg_backwards_matches
                                                                             mapping25_))) && (((Sail.BitVec.extractLsb
                                                                               v__513 15 10) == (0b100111#6 : (BitVec 6))) && (((Sail.BitVec.extractLsb
                                                                                 v__513 6 5) == (0b00#2 : (BitVec 2))) && ((Sail.BitVec.extractLsb
                                                                                 v__513 1 0) == (0b01#2 : (BitVec 2)))))) : Bool)
                                                                    then
                                                                      (do
                                                                        let mapping25_ : (BitVec 3) :=
                                                                          (Sail.BitVec.extractLsb
                                                                            v__513 4 2)
                                                                        let mapping24_ : (BitVec 3) :=
                                                                          (Sail.BitVec.extractLsb
                                                                            v__513 9 7)
                                                                        match ((encdec_creg_backwards
                                                                          mapping24_), (encdec_creg_backwards
                                                                          mapping25_)) with
                                                                        | (rsd, rs2) =>
                                                                          (do
                                                                            if (((xlen == 64) && (← (currentlyEnabled
                                                                                     Ext_Zca))) : Bool)
                                                                            then
                                                                              (pure (some
                                                                                  (C_SUBW (rsd, rs2))))
                                                                            else (pure none)))
                                                                    else (pure none)) with
                                                                  | .some result => (pure result)
                                                                  | none =>
                                                                    (do
                                                                      match (← do
                                                                        let v__507 := head_exp_
                                                                        if (((let mapping27_ : (BitVec 3) :=
                                                                               (Sail.BitVec.extractLsb
                                                                                 v__507 4 2)
                                                                             let mapping26_ : (BitVec 3) :=
                                                                               (Sail.BitVec.extractLsb
                                                                                 v__507 9 7)
                                                                             ((encdec_creg_backwards_matches
                                                                                 mapping26_) && (encdec_creg_backwards_matches
                                                                                 mapping27_))) && (((Sail.BitVec.extractLsb
                                                                                   v__507 15 10) == (0b100111#6 : (BitVec 6))) && (((Sail.BitVec.extractLsb
                                                                                     v__507 6 5) == (0b01#2 : (BitVec 2))) && ((Sail.BitVec.extractLsb
                                                                                     v__507 1 0) == (0b01#2 : (BitVec 2)))))) : Bool)
                                                                        then
                                                                          (do
                                                                            let mapping27_ : (BitVec 3) :=
                                                                              (Sail.BitVec.extractLsb
                                                                                v__507 4 2)
                                                                            let mapping26_ : (BitVec 3) :=
                                                                              (Sail.BitVec.extractLsb
                                                                                v__507 9 7)
                                                                            match ((encdec_creg_backwards
                                                                              mapping26_), (encdec_creg_backwards
                                                                              mapping27_)) with
                                                                            | (rsd, rs2) =>
                                                                              (do
                                                                                if (((xlen == 64) && (← (currentlyEnabled
                                                                                         Ext_Zca))) : Bool)
                                                                                then
                                                                                  (pure (some
                                                                                      (C_ADDW
                                                                                        (rsd, rs2))))
                                                                                else (pure none)))
                                                                        else (pure none)) with
                                                                      | .some result =>
                                                                        (pure result)
                                                                      | none =>
                                                                        (do
                                                                          match (← do
                                                                            let v__501 := head_exp_
                                                                            if (((← (currentlyEnabled
                                                                                     Ext_Zca)) && (((Sail.BitVec.extractLsb
                                                                                       v__501 15 13) == (0b101#3 : (BitVec 3))) && ((Sail.BitVec.extractLsb
                                                                                       v__501 1 0) == (0b01#2 : (BitVec 2))))) : Bool)
                                                                            then
                                                                              (let i98 : (BitVec 2) :=
                                                                                (Sail.BitVec.extractLsb
                                                                                  v__501 10 9)
                                                                              let i7 : (BitVec 1) :=
                                                                                (Sail.BitVec.extractLsb
                                                                                  v__501 6 6)
                                                                              let i6 : (BitVec 1) :=
                                                                                (Sail.BitVec.extractLsb
                                                                                  v__501 7 7)
                                                                              let i5 : (BitVec 1) :=
                                                                                (Sail.BitVec.extractLsb
                                                                                  v__501 2 2)
                                                                              let i4 : (BitVec 1) :=
                                                                                (Sail.BitVec.extractLsb
                                                                                  v__501 11 11)
                                                                              let i31 : (BitVec 3) :=
                                                                                (Sail.BitVec.extractLsb
                                                                                  v__501 5 3)
                                                                              let i11 : (BitVec 1) :=
                                                                                (Sail.BitVec.extractLsb
                                                                                  v__501 12 12)
                                                                              let i10 : (BitVec 1) :=
                                                                                (Sail.BitVec.extractLsb
                                                                                  v__501 8 8)
                                                                              (pure (some
                                                                                  (C_J
                                                                                    ((i11 : (BitVec 1)) +++ ((i10 : (BitVec 1)) +++ ((i98 : (BitVec 2)) +++ ((i7 : (BitVec 1)) +++ ((i6 : (BitVec 1)) +++ ((i5 : (BitVec 1)) +++ ((i4 : (BitVec 1)) +++ (i31 : (BitVec 3)))))))))))))
                                                                            else
                                                                              (do
                                                                                if (((let mapping28_ : (BitVec 3) :=
                                                                                       (Sail.BitVec.extractLsb
                                                                                         v__501 9 7)
                                                                                     (encdec_creg_backwards_matches
                                                                                       mapping28_)) && (((Sail.BitVec.extractLsb
                                                                                           v__501 15
                                                                                           13) == (0b110#3 : (BitVec 3))) && ((Sail.BitVec.extractLsb
                                                                                           v__501 1
                                                                                           0) == (0b01#2 : (BitVec 2))))) : Bool)
                                                                                then
                                                                                  (do
                                                                                    let mapping28_ : (BitVec 3) :=
                                                                                      (Sail.BitVec.extractLsb
                                                                                        v__501 9 7)
                                                                                    let i8 : (BitVec 1) :=
                                                                                      (Sail.BitVec.extractLsb
                                                                                        v__501 12 12)
                                                                                    let i76 : (BitVec 2) :=
                                                                                      (Sail.BitVec.extractLsb
                                                                                        v__501 6 5)
                                                                                    let i5 : (BitVec 1) :=
                                                                                      (Sail.BitVec.extractLsb
                                                                                        v__501 2 2)
                                                                                    let i43 : (BitVec 2) :=
                                                                                      (Sail.BitVec.extractLsb
                                                                                        v__501 11 10)
                                                                                    let i21 : (BitVec 2) :=
                                                                                      (Sail.BitVec.extractLsb
                                                                                        v__501 4 3)
                                                                                    let rs :=
                                                                                      (encdec_creg_backwards
                                                                                        mapping28_)
                                                                                    if ((← (currentlyEnabled
                                                                                           Ext_Zca)) : Bool)
                                                                                    then
                                                                                      (pure (some
                                                                                          (C_BEQZ
                                                                                            (((i8 : (BitVec 1)) +++ ((i76 : (BitVec 2)) +++ ((i5 : (BitVec 1)) +++ ((i43 : (BitVec 2)) +++ (i21 : (BitVec 2)))))), rs))))
                                                                                    else (pure none))
                                                                                else (pure none))) with
                                                                          | .some result =>
                                                                            (pure result)
                                                                          | none =>
                                                                            (do
                                                                              match (← do
                                                                                let v__498 :=
                                                                                  head_exp_
                                                                                if (((let mapping29_ : (BitVec 3) :=
                                                                                       (Sail.BitVec.extractLsb
                                                                                         v__498 9 7)
                                                                                     (encdec_creg_backwards_matches
                                                                                       mapping29_)) && (((Sail.BitVec.extractLsb
                                                                                           v__498 15
                                                                                           13) == (0b111#3 : (BitVec 3))) && ((Sail.BitVec.extractLsb
                                                                                           v__498 1
                                                                                           0) == (0b01#2 : (BitVec 2))))) : Bool)
                                                                                then
                                                                                  (do
                                                                                    let mapping29_ : (BitVec 3) :=
                                                                                      (Sail.BitVec.extractLsb
                                                                                        v__498 9 7)
                                                                                    let i8 : (BitVec 1) :=
                                                                                      (Sail.BitVec.extractLsb
                                                                                        v__498 12 12)
                                                                                    let i76 : (BitVec 2) :=
                                                                                      (Sail.BitVec.extractLsb
                                                                                        v__498 6 5)
                                                                                    let i5 : (BitVec 1) :=
                                                                                      (Sail.BitVec.extractLsb
                                                                                        v__498 2 2)
                                                                                    let i43 : (BitVec 2) :=
                                                                                      (Sail.BitVec.extractLsb
                                                                                        v__498 11 10)
                                                                                    let i21 : (BitVec 2) :=
                                                                                      (Sail.BitVec.extractLsb
                                                                                        v__498 4 3)
                                                                                    let rs :=
                                                                                      (encdec_creg_backwards
                                                                                        mapping29_)
                                                                                    if ((← (currentlyEnabled
                                                                                           Ext_Zca)) : Bool)
                                                                                    then
                                                                                      (pure (some
                                                                                          (C_BNEZ
                                                                                            (((i8 : (BitVec 1)) +++ ((i76 : (BitVec 2)) +++ ((i5 : (BitVec 1)) +++ ((i43 : (BitVec 2)) +++ (i21 : (BitVec 2)))))), rs))))
                                                                                    else (pure none))
                                                                                else (pure none)) with
                                                                              | .some result =>
                                                                                (pure result)
                                                                              | none =>
                                                                                (do
                                                                                  match (← do
                                                                                    let v__495 :=
                                                                                      head_exp_
                                                                                    if (((let mapping30_ : (BitVec 5) :=
                                                                                           (Sail.BitVec.extractLsb
                                                                                             v__495
                                                                                             11 7)
                                                                                         (encdec_reg_backwards_matches
                                                                                           mapping30_)) && (((Sail.BitVec.extractLsb
                                                                                               v__495
                                                                                               15 13) == (0b000#3 : (BitVec 3))) && ((Sail.BitVec.extractLsb
                                                                                               v__495
                                                                                               1 0) == (0b10#2 : (BitVec 2))))) : Bool)
                                                                                    then
                                                                                      (do
                                                                                        let shamt5 : (BitVec 1) :=
                                                                                          (Sail.BitVec.extractLsb
                                                                                            v__495
                                                                                            12 12)
                                                                                        let shamt40 : (BitVec 5) :=
                                                                                          (Sail.BitVec.extractLsb
                                                                                            v__495 6
                                                                                            2)
                                                                                        let mapping30_ : (BitVec 5) :=
                                                                                          (Sail.BitVec.extractLsb
                                                                                            v__495
                                                                                            11 7)
                                                                                        let rsd ← do
                                                                                          (encdec_reg_backwards
                                                                                            mapping30_)
                                                                                        if ((((xlen == 64) || (shamt5 == 0#1)) && (← (currentlyEnabled
                                                                                                 Ext_Zca))) : Bool)
                                                                                        then
                                                                                          (pure (some
                                                                                              (C_SLLI
                                                                                                (((shamt5 : (BitVec 1)) +++ (shamt40 : (BitVec 5))), rsd))))
                                                                                        else
                                                                                          (pure none))
                                                                                    else (pure none)) with
                                                                                  | .some result =>
                                                                                    (pure result)
                                                                                  | none =>
                                                                                    (do
                                                                                      match (← do
                                                                                        let v__492 :=
                                                                                          head_exp_
                                                                                        if (((let mapping31_ : (BitVec 5) :=
                                                                                               (Sail.BitVec.extractLsb
                                                                                                 v__492
                                                                                                 11
                                                                                                 7)
                                                                                             (encdec_reg_backwards_matches
                                                                                               mapping31_)) && (((Sail.BitVec.extractLsb
                                                                                                   v__492
                                                                                                   15
                                                                                                   13) == (0b010#3 : (BitVec 3))) && ((Sail.BitVec.extractLsb
                                                                                                   v__492
                                                                                                   1
                                                                                                   0) == (0b10#2 : (BitVec 2))))) : Bool)
                                                                                        then
                                                                                          (do
                                                                                            let ui76 : (BitVec 2) :=
                                                                                              (Sail.BitVec.extractLsb
                                                                                                v__492
                                                                                                3 2)
                                                                                            let ui5 : (BitVec 1) :=
                                                                                              (Sail.BitVec.extractLsb
                                                                                                v__492
                                                                                                12
                                                                                                12)
                                                                                            let ui42 : (BitVec 3) :=
                                                                                              (Sail.BitVec.extractLsb
                                                                                                v__492
                                                                                                6 4)
                                                                                            let mapping31_ : (BitVec 5) :=
                                                                                              (Sail.BitVec.extractLsb
                                                                                                v__492
                                                                                                11 7)
                                                                                            let rd ← do
                                                                                              (encdec_reg_backwards
                                                                                                mapping31_)
                                                                                            if (((bne
                                                                                                   rd
                                                                                                   zreg) && (← (currentlyEnabled
                                                                                                     Ext_Zca))) : Bool)
                                                                                            then
                                                                                              (pure (some
                                                                                                  (C_LWSP
                                                                                                    (((ui76 : (BitVec 2)) +++ ((ui5 : (BitVec 1)) +++ (ui42 : (BitVec 3)))), rd))))
                                                                                            else
                                                                                              (pure none))
                                                                                        else
                                                                                          (pure none)) with
                                                                                      | .some result =>
                                                                                        (pure result)
                                                                                      | none =>
                                                                                        (do
                                                                                          match (← do
                                                                                            let v__489 :=
                                                                                              head_exp_
                                                                                            if (((let mapping32_ : (BitVec 5) :=
                                                                                                   (Sail.BitVec.extractLsb
                                                                                                     v__489
                                                                                                     11
                                                                                                     7)
                                                                                                 (encdec_reg_backwards_matches
                                                                                                   mapping32_)) && (((Sail.BitVec.extractLsb
                                                                                                       v__489
                                                                                                       15
                                                                                                       13) == (0b011#3 : (BitVec 3))) && ((Sail.BitVec.extractLsb
                                                                                                       v__489
                                                                                                       1
                                                                                                       0) == (0b10#2 : (BitVec 2))))) : Bool)
                                                                                            then
                                                                                              (do
                                                                                                let ui86 : (BitVec 3) :=
                                                                                                  (Sail.BitVec.extractLsb
                                                                                                    v__489
                                                                                                    4
                                                                                                    2)
                                                                                                let ui5 : (BitVec 1) :=
                                                                                                  (Sail.BitVec.extractLsb
                                                                                                    v__489
                                                                                                    12
                                                                                                    12)
                                                                                                let ui43 : (BitVec 2) :=
                                                                                                  (Sail.BitVec.extractLsb
                                                                                                    v__489
                                                                                                    6
                                                                                                    5)
                                                                                                let mapping32_ : (BitVec 5) :=
                                                                                                  (Sail.BitVec.extractLsb
                                                                                                    v__489
                                                                                                    11
                                                                                                    7)
                                                                                                let rd ← do
                                                                                                  (encdec_reg_backwards
                                                                                                    mapping32_)
                                                                                                if (((bne
                                                                                                       rd
                                                                                                       zreg) && ((xlen == 64) && (← (currentlyEnabled
                                                                                                           Ext_Zca)))) : Bool)
                                                                                                then
                                                                                                  (pure (some
                                                                                                      (C_LDSP
                                                                                                        (((ui86 : (BitVec 3)) +++ ((ui5 : (BitVec 1)) +++ (ui43 : (BitVec 2)))), rd))))
                                                                                                else
                                                                                                  (pure none))
                                                                                            else
                                                                                              (pure none)) with
                                                                                          | .some result =>
                                                                                            (pure result)
                                                                                          | none =>
                                                                                            (do
                                                                                              match (← do
                                                                                                let v__486 :=
                                                                                                  head_exp_
                                                                                                if (((let mapping33_ : (BitVec 5) :=
                                                                                                       (Sail.BitVec.extractLsb
                                                                                                         v__486
                                                                                                         6
                                                                                                         2)
                                                                                                     (encdec_reg_backwards_matches
                                                                                                       mapping33_)) && (((Sail.BitVec.extractLsb
                                                                                                           v__486
                                                                                                           15
                                                                                                           13) == (0b110#3 : (BitVec 3))) && ((Sail.BitVec.extractLsb
                                                                                                           v__486
                                                                                                           1
                                                                                                           0) == (0b10#2 : (BitVec 2))))) : Bool)
                                                                                                then
                                                                                                  (do
                                                                                                    let ui76 : (BitVec 2) :=
                                                                                                      (Sail.BitVec.extractLsb
                                                                                                        v__486
                                                                                                        8
                                                                                                        7)
                                                                                                    let ui52 : (BitVec 4) :=
                                                                                                      (Sail.BitVec.extractLsb
                                                                                                        v__486
                                                                                                        12
                                                                                                        9)
                                                                                                    let mapping33_ : (BitVec 5) :=
                                                                                                      (Sail.BitVec.extractLsb
                                                                                                        v__486
                                                                                                        6
                                                                                                        2)
                                                                                                    let rs2 ← do
                                                                                                      (encdec_reg_backwards
                                                                                                        mapping33_)
                                                                                                    if ((← (currentlyEnabled
                                                                                                           Ext_Zca)) : Bool)
                                                                                                    then
                                                                                                      (pure (some
                                                                                                          (C_SWSP
                                                                                                            (((ui76 : (BitVec 2)) +++ (ui52 : (BitVec 4))), rs2))))
                                                                                                    else
                                                                                                      (pure none))
                                                                                                else
                                                                                                  (pure none)) with
                                                                                              | .some result =>
                                                                                                (pure result)
                                                                                              | none =>
                                                                                                (do
                                                                                                  match (← do
                                                                                                    let v__483 :=
                                                                                                      head_exp_
                                                                                                    if (((let mapping34_ : (BitVec 5) :=
                                                                                                           (Sail.BitVec.extractLsb
                                                                                                             v__483
                                                                                                             6
                                                                                                             2)
                                                                                                         (encdec_reg_backwards_matches
                                                                                                           mapping34_)) && (((Sail.BitVec.extractLsb
                                                                                                               v__483
                                                                                                               15
                                                                                                               13) == (0b111#3 : (BitVec 3))) && ((Sail.BitVec.extractLsb
                                                                                                               v__483
                                                                                                               1
                                                                                                               0) == (0b10#2 : (BitVec 2))))) : Bool)
                                                                                                    then
                                                                                                      (do
                                                                                                        let ui86 : (BitVec 3) :=
                                                                                                          (Sail.BitVec.extractLsb
                                                                                                            v__483
                                                                                                            9
                                                                                                            7)
                                                                                                        let ui53 : (BitVec 3) :=
                                                                                                          (Sail.BitVec.extractLsb
                                                                                                            v__483
                                                                                                            12
                                                                                                            10)
                                                                                                        let mapping34_ : (BitVec 5) :=
                                                                                                          (Sail.BitVec.extractLsb
                                                                                                            v__483
                                                                                                            6
                                                                                                            2)
                                                                                                        let rs2 ← do
                                                                                                          (encdec_reg_backwards
                                                                                                            mapping34_)
                                                                                                        if (((xlen == 64) && (← (currentlyEnabled
                                                                                                                 Ext_Zca))) : Bool)
                                                                                                        then
                                                                                                          (pure (some
                                                                                                              (C_SDSP
                                                                                                                (((ui86 : (BitVec 3)) +++ (ui53 : (BitVec 3))), rs2))))
                                                                                                        else
                                                                                                          (pure none))
                                                                                                    else
                                                                                                      (pure none)) with
                                                                                                  | .some result =>
                                                                                                    (pure result)
                                                                                                  | none =>
                                                                                                    (do
                                                                                                      match (← do
                                                                                                        let v__478 :=
                                                                                                          head_exp_
                                                                                                        if (((let mapping35_ : (BitVec 5) :=
                                                                                                               (Sail.BitVec.extractLsb
                                                                                                                 v__478
                                                                                                                 11
                                                                                                                 7)
                                                                                                             (encdec_reg_backwards_matches
                                                                                                               mapping35_)) && (((Sail.BitVec.extractLsb
                                                                                                                   v__478
                                                                                                                   15
                                                                                                                   12) == (0x8#4 : (BitVec 4))) && ((Sail.BitVec.extractLsb
                                                                                                                   v__478
                                                                                                                   6
                                                                                                                   0) == (0b0000010#7 : (BitVec 7))))) : Bool)
                                                                                                        then
                                                                                                          (do
                                                                                                            let mapping35_ : (BitVec 5) :=
                                                                                                              (Sail.BitVec.extractLsb
                                                                                                                v__478
                                                                                                                11
                                                                                                                7)
                                                                                                            let rs1 ← do
                                                                                                              (encdec_reg_backwards
                                                                                                                mapping35_)
                                                                                                            if (((bne
                                                                                                                   rs1
                                                                                                                   zreg) && (← (currentlyEnabled
                                                                                                                     Ext_Zca))) : Bool)
                                                                                                            then
                                                                                                              (pure (some
                                                                                                                  (C_JR
                                                                                                                    rs1)))
                                                                                                            else
                                                                                                              (pure none))
                                                                                                        else
                                                                                                          (pure none)) with
                                                                                                      | .some result =>
                                                                                                        (pure result)
                                                                                                      | none =>
                                                                                                        (do
                                                                                                          match (← do
                                                                                                            let v__473 :=
                                                                                                              head_exp_
                                                                                                            if (((let mapping36_ : (BitVec 5) :=
                                                                                                                   (Sail.BitVec.extractLsb
                                                                                                                     v__473
                                                                                                                     11
                                                                                                                     7)
                                                                                                                 (encdec_reg_backwards_matches
                                                                                                                   mapping36_)) && (((Sail.BitVec.extractLsb
                                                                                                                       v__473
                                                                                                                       15
                                                                                                                       12) == (0x9#4 : (BitVec 4))) && ((Sail.BitVec.extractLsb
                                                                                                                       v__473
                                                                                                                       6
                                                                                                                       0) == (0b0000010#7 : (BitVec 7))))) : Bool)
                                                                                                            then
                                                                                                              (do
                                                                                                                let mapping36_ : (BitVec 5) :=
                                                                                                                  (Sail.BitVec.extractLsb
                                                                                                                    v__473
                                                                                                                    11
                                                                                                                    7)
                                                                                                                let rs1 ← do
                                                                                                                  (encdec_reg_backwards
                                                                                                                    mapping36_)
                                                                                                                if (((bne
                                                                                                                       rs1
                                                                                                                       zreg) && (← (currentlyEnabled
                                                                                                                         Ext_Zca))) : Bool)
                                                                                                                then
                                                                                                                  (pure (some
                                                                                                                      (C_JALR
                                                                                                                        rs1)))
                                                                                                                else
                                                                                                                  (pure none))
                                                                                                            else
                                                                                                              (pure none)) with
                                                                                                          | .some result =>
                                                                                                            (pure result)
                                                                                                          | none =>
                                                                                                            (do
                                                                                                              match (← do
                                                                                                                let v__469 :=
                                                                                                                  head_exp_
                                                                                                                if (((let mapping38_ : (BitVec 5) :=
                                                                                                                       (Sail.BitVec.extractLsb
                                                                                                                         v__469
                                                                                                                         6
                                                                                                                         2)
                                                                                                                     let mapping37_ : (BitVec 5) :=
                                                                                                                       (Sail.BitVec.extractLsb
                                                                                                                         v__469
                                                                                                                         11
                                                                                                                         7)
                                                                                                                     ((encdec_reg_backwards_matches
                                                                                                                         mapping37_) && (encdec_reg_backwards_matches
                                                                                                                         mapping38_))) && (((Sail.BitVec.extractLsb
                                                                                                                           v__469
                                                                                                                           15
                                                                                                                           12) == (0x8#4 : (BitVec 4))) && ((Sail.BitVec.extractLsb
                                                                                                                           v__469
                                                                                                                           1
                                                                                                                           0) == (0b10#2 : (BitVec 2))))) : Bool)
                                                                                                                then
                                                                                                                  (do
                                                                                                                    let mapping38_ : (BitVec 5) :=
                                                                                                                      (Sail.BitVec.extractLsb
                                                                                                                        v__469
                                                                                                                        6
                                                                                                                        2)
                                                                                                                    let mapping37_ : (BitVec 5) :=
                                                                                                                      (Sail.BitVec.extractLsb
                                                                                                                        v__469
                                                                                                                        11
                                                                                                                        7)
                                                                                                                    match ((← (encdec_reg_backwards
                                                                                                                        mapping37_)), (← (encdec_reg_backwards
                                                                                                                        mapping38_))) with
                                                                                                                    | (rd, rs2) =>
                                                                                                                      (do
                                                                                                                        if (((bne
                                                                                                                               rs2
                                                                                                                               zreg) && (← (currentlyEnabled
                                                                                                                                 Ext_Zca))) : Bool)
                                                                                                                        then
                                                                                                                          (pure (some
                                                                                                                              (C_MV
                                                                                                                                (rd, rs2))))
                                                                                                                        else
                                                                                                                          (pure none)))
                                                                                                                else
                                                                                                                  (pure none)) with
                                                                                                              | .some result =>
                                                                                                                (pure result)
                                                                                                              | none =>
                                                                                                                (do
                                                                                                                  match (← do
                                                                                                                    let v__459 :=
                                                                                                                      head_exp_
                                                                                                                    if (((← (currentlyEnabled
                                                                                                                             Ext_Zca)) && (v__459 == (0x9002#16 : (BitVec 16)))) : Bool)
                                                                                                                    then
                                                                                                                      (pure (some
                                                                                                                          (C_EBREAK
                                                                                                                            ())))
                                                                                                                    else
                                                                                                                      (do
                                                                                                                        if (((let mapping40_ : (BitVec 5) :=
                                                                                                                               (Sail.BitVec.extractLsb
                                                                                                                                 v__459
                                                                                                                                 6
                                                                                                                                 2)
                                                                                                                             let mapping39_ : (BitVec 5) :=
                                                                                                                               (Sail.BitVec.extractLsb
                                                                                                                                 v__459
                                                                                                                                 11
                                                                                                                                 7)
                                                                                                                             ((encdec_reg_backwards_matches
                                                                                                                                 mapping39_) && (encdec_reg_backwards_matches
                                                                                                                                 mapping40_))) && (((Sail.BitVec.extractLsb
                                                                                                                                   v__459
                                                                                                                                   15
                                                                                                                                   12) == (0x9#4 : (BitVec 4))) && ((Sail.BitVec.extractLsb
                                                                                                                                   v__459
                                                                                                                                   1
                                                                                                                                   0) == (0b10#2 : (BitVec 2))))) : Bool)
                                                                                                                        then
                                                                                                                          (do
                                                                                                                            let mapping40_ : (BitVec 5) :=
                                                                                                                              (Sail.BitVec.extractLsb
                                                                                                                                v__459
                                                                                                                                6
                                                                                                                                2)
                                                                                                                            let mapping39_ : (BitVec 5) :=
                                                                                                                              (Sail.BitVec.extractLsb
                                                                                                                                v__459
                                                                                                                                11
                                                                                                                                7)
                                                                                                                            match ((← (encdec_reg_backwards
                                                                                                                                mapping39_)), (← (encdec_reg_backwards
                                                                                                                                mapping40_))) with
                                                                                                                            | (rsd, rs2) =>
                                                                                                                              (do
                                                                                                                                if (((bne
                                                                                                                                       rs2
                                                                                                                                       zreg) && (← (currentlyEnabled
                                                                                                                                         Ext_Zca))) : Bool)
                                                                                                                                then
                                                                                                                                  (pure (some
                                                                                                                                      (C_ADD
                                                                                                                                        (rsd, rs2))))
                                                                                                                                else
                                                                                                                                  (pure none)))
                                                                                                                        else
                                                                                                                          (pure none))) with
                                                                                                                  | .some result =>
                                                                                                                    (pure result)
                                                                                                                  | none =>
                                                                                                                    (match head_exp_ with
                                                                                                                    | s =>
                                                                                                                      (pure (C_ILLEGAL
                                                                                                                          s)))))))))))))))))))))))))))))))

def encdec_compressed_forwards_matches (arg_ : instruction) : SailM Bool := do
  match arg_ with
  | .C_NOP v__593 =>
    (do
      if ((← (currentlyEnabled Ext_Zca)) : Bool)
      then (pure true)
      else (pure false))
  | .C_ADDI4SPN (rd, v__594) =>
    (do
      if ((← do
           let nz96 : (BitVec 4) := (Sail.BitVec.extractLsb v__594 7 4)
           let nz96 : (BitVec 4) := (Sail.BitVec.extractLsb v__594 7 4)
           let nz54 : (BitVec 2) := (Sail.BitVec.extractLsb v__594 3 2)
           let nz3 : (BitVec 1) := (Sail.BitVec.extractLsb v__594 1 1)
           let nz2 : (BitVec 1) := (Sail.BitVec.extractLsb v__594 0 0)
           (pure (((nz96 +++ (nz54 +++ (nz3 +++ nz2))) != 0b00000000#8) && (← (currentlyEnabled
                   Ext_Zca))))) : Bool)
      then (pure true)
      else (pure false))
  | .C_LW (v__595, rs1, rd) =>
    (do
      if ((← (currentlyEnabled Ext_Zca)) : Bool)
      then (pure true)
      else (pure false))
  | .C_LD (v__596, rs1, rd) =>
    (do
      if (((xlen == 64) && (← (currentlyEnabled Ext_Zca))) : Bool)
      then (pure true)
      else (pure false))
  | .C_SW (v__597, rs1, rs2) =>
    (do
      if ((← (currentlyEnabled Ext_Zca)) : Bool)
      then (pure true)
      else (pure false))
  | .C_SD (v__598, rs1, rs2) =>
    (do
      if (((xlen == 64) && (← (currentlyEnabled Ext_Zca))) : Bool)
      then (pure true)
      else (pure false))
  | .C_ADDI (v__599, rsd) =>
    (do
      if (((bne rsd zreg) && (← (currentlyEnabled Ext_Zca))) : Bool)
      then (pure true)
      else (pure false))
  | .C_JAL v__600 =>
    (do
      if (((xlen == 32) && (← (currentlyEnabled Ext_Zca))) : Bool)
      then (pure true)
      else (pure false))
  | .C_ADDIW (v__601, rsd) =>
    (do
      if (((bne rsd zreg) && ((xlen == 64) && (← (currentlyEnabled Ext_Zca)))) : Bool)
      then (pure true)
      else (pure false))
  | .C_LI (v__602, rd) =>
    (do
      if ((← (currentlyEnabled Ext_Zca)) : Bool)
      then (pure true)
      else (pure false))
  | .C_ADDI16SP v__603 =>
    (do
      if ((← do
           let nzi9 : (BitVec 1) := (Sail.BitVec.extractLsb v__603 5 5)
           let nzi9 : (BitVec 1) := (Sail.BitVec.extractLsb v__603 5 5)
           let nzi87 : (BitVec 2) := (Sail.BitVec.extractLsb v__603 4 3)
           let nzi6 : (BitVec 1) := (Sail.BitVec.extractLsb v__603 2 2)
           let nzi5 : (BitVec 1) := (Sail.BitVec.extractLsb v__603 1 1)
           let nzi4 : (BitVec 1) := (Sail.BitVec.extractLsb v__603 0 0)
           (pure (((nzi9 +++ (nzi87 +++ (nzi6 +++ (nzi5 +++ nzi4)))) != 0b000000#6) && (← (currentlyEnabled
                   Ext_Zca))))) : Bool)
      then (pure true)
      else (pure false))
  | .C_LUI (v__604, rd) =>
    (do
      if ((← do
           let imm17 : (BitVec 1) := (Sail.BitVec.extractLsb v__604 5 5)
           let imm17 : (BitVec 1) := (Sail.BitVec.extractLsb v__604 5 5)
           let imm1612 : (BitVec 5) := (Sail.BitVec.extractLsb v__604 4 0)
           (pure ((bne rd sp) && (((imm17 +++ imm1612) != 0b000000#6) && (← (currentlyEnabled
                     Ext_Zca)))))) : Bool)
      then (pure true)
      else (pure false))
  | .C_SRLI (v__605, rsd) =>
    (do
      if ((← do
           let shamt5 : (BitVec 1) := (Sail.BitVec.extractLsb v__605 5 5)
           let shamt5 : (BitVec 1) := (Sail.BitVec.extractLsb v__605 5 5)
           (pure (((xlen == 64) || (shamt5 == 0#1)) && (← (currentlyEnabled Ext_Zca))))) : Bool)
      then (pure true)
      else (pure false))
  | .C_SRAI (v__606, rsd) =>
    (do
      if ((← do
           let shamt5 : (BitVec 1) := (Sail.BitVec.extractLsb v__606 5 5)
           let shamt5 : (BitVec 1) := (Sail.BitVec.extractLsb v__606 5 5)
           (pure (((xlen == 64) || (shamt5 == 0#1)) && (← (currentlyEnabled Ext_Zca))))) : Bool)
      then (pure true)
      else (pure false))
  | .C_ANDI (v__607, rsd) =>
    (do
      if ((← (currentlyEnabled Ext_Zca)) : Bool)
      then (pure true)
      else (pure false))
  | .C_SUB (rsd, rs2) =>
    (do
      if ((← (currentlyEnabled Ext_Zca)) : Bool)
      then (pure true)
      else (pure false))
  | .C_XOR (rsd, rs2) =>
    (do
      if ((← (currentlyEnabled Ext_Zca)) : Bool)
      then (pure true)
      else (pure false))
  | .C_OR (rsd, rs2) =>
    (do
      if ((← (currentlyEnabled Ext_Zca)) : Bool)
      then (pure true)
      else (pure false))
  | .C_AND (rsd, rs2) =>
    (do
      if ((← (currentlyEnabled Ext_Zca)) : Bool)
      then (pure true)
      else (pure false))
  | .C_SUBW (rsd, rs2) =>
    (do
      if (((xlen == 64) && (← (currentlyEnabled Ext_Zca))) : Bool)
      then (pure true)
      else (pure false))
  | .C_ADDW (rsd, rs2) =>
    (do
      if (((xlen == 64) && (← (currentlyEnabled Ext_Zca))) : Bool)
      then (pure true)
      else (pure false))
  | .C_J v__608 =>
    (do
      if ((← (currentlyEnabled Ext_Zca)) : Bool)
      then (pure true)
      else (pure false))
  | .C_BEQZ (v__609, rs) =>
    (do
      if ((← (currentlyEnabled Ext_Zca)) : Bool)
      then (pure true)
      else (pure false))
  | .C_BNEZ (v__610, rs) =>
    (do
      if ((← (currentlyEnabled Ext_Zca)) : Bool)
      then (pure true)
      else (pure false))
  | .C_SLLI (v__611, rsd) =>
    (do
      if ((← do
           let shamt5 : (BitVec 1) := (Sail.BitVec.extractLsb v__611 5 5)
           let shamt5 : (BitVec 1) := (Sail.BitVec.extractLsb v__611 5 5)
           (pure (((xlen == 64) || (shamt5 == 0#1)) && (← (currentlyEnabled Ext_Zca))))) : Bool)
      then (pure true)
      else (pure false))
  | .C_LWSP (v__612, rd) =>
    (do
      if (((bne rd zreg) && (← (currentlyEnabled Ext_Zca))) : Bool)
      then (pure true)
      else (pure false))
  | .C_LDSP (v__613, rd) =>
    (do
      if (((bne rd zreg) && ((xlen == 64) && (← (currentlyEnabled Ext_Zca)))) : Bool)
      then (pure true)
      else (pure false))
  | .C_SWSP (v__614, rs2) =>
    (do
      if ((← (currentlyEnabled Ext_Zca)) : Bool)
      then (pure true)
      else (pure false))
  | .C_SDSP (v__615, rs2) =>
    (do
      if (((xlen == 64) && (← (currentlyEnabled Ext_Zca))) : Bool)
      then (pure true)
      else (pure false))
  | .C_JR rs1 =>
    (do
      if (((bne rs1 zreg) && (← (currentlyEnabled Ext_Zca))) : Bool)
      then (pure true)
      else (pure false))
  | .C_JALR rs1 =>
    (do
      if (((bne rs1 zreg) && (← (currentlyEnabled Ext_Zca))) : Bool)
      then (pure true)
      else (pure false))
  | .C_MV (rd, rs2) =>
    (do
      if (((bne rs2 zreg) && (← (currentlyEnabled Ext_Zca))) : Bool)
      then (pure true)
      else (pure false))
  | .C_EBREAK () =>
    (do
      if ((← (currentlyEnabled Ext_Zca)) : Bool)
      then (pure true)
      else (pure false))
  | .C_ADD (rsd, rs2) =>
    (do
      if (((bne rs2 zreg) && (← (currentlyEnabled Ext_Zca))) : Bool)
      then (pure true)
      else (pure false))
  | .C_ILLEGAL s => (pure true)
  | _ => (pure false)

def encdec_compressed_backwards_matches (arg_ : (BitVec 16)) : SailM Bool := do
  let head_exp_ := arg_
  match (← do
    let v__743 := head_exp_
    if (((← (currentlyEnabled Ext_Zca)) && (((Sail.BitVec.extractLsb v__743 15 13) == (0b000#3 : (BitVec 3))) && (((Sail.BitVec.extractLsb
                 v__743 11 7) == (0b00000#5 : (BitVec 5))) && ((Sail.BitVec.extractLsb v__743 1 0) == (0b01#2 : (BitVec 2)))))) : Bool)
    then (pure (some true))
    else
      (do
        if (((let mapping0_ : (BitVec 3) := (Sail.BitVec.extractLsb v__743 4 2)
             (encdec_creg_backwards_matches mapping0_)) && (((Sail.BitVec.extractLsb v__743 15 13) == (0b000#3 : (BitVec 3))) && ((Sail.BitVec.extractLsb
                   v__743 1 0) == (0b00#2 : (BitVec 2))))) : Bool)
        then
          (do
            let nz96 : (BitVec 4) := (Sail.BitVec.extractLsb v__743 10 7)
            let nz54 : (BitVec 2) := (Sail.BitVec.extractLsb v__743 12 11)
            let nz3 : (BitVec 1) := (Sail.BitVec.extractLsb v__743 5 5)
            let nz2 : (BitVec 1) := (Sail.BitVec.extractLsb v__743 6 6)
            let mapping0_ : (BitVec 3) := (Sail.BitVec.extractLsb v__743 4 2)
            let rd := (encdec_creg_backwards mapping0_)
            if ((((nz96 +++ (nz54 +++ (nz3 +++ nz2))) != 0b00000000#8) && (← (currentlyEnabled
                     Ext_Zca))) : Bool)
            then (pure (some true))
            else (pure none))
        else (pure none))) with
  | .some result => (pure result)
  | none =>
    (do
      match (← do
        let v__740 := head_exp_
        if (((let mapping2_ : (BitVec 3) := (Sail.BitVec.extractLsb v__740 4 2)
             let mapping1_ : (BitVec 3) := (Sail.BitVec.extractLsb v__740 9 7)
             ((encdec_creg_backwards_matches mapping1_) && (encdec_creg_backwards_matches mapping2_))) && (((Sail.BitVec.extractLsb
                   v__740 15 13) == (0b010#3 : (BitVec 3))) && ((Sail.BitVec.extractLsb v__740 1 0) == (0b00#2 : (BitVec 2))))) : Bool)
        then
          (do
            let mapping2_ : (BitVec 3) := (Sail.BitVec.extractLsb v__740 4 2)
            let mapping1_ : (BitVec 3) := (Sail.BitVec.extractLsb v__740 9 7)
            match ((encdec_creg_backwards mapping1_), (encdec_creg_backwards mapping2_)) with
            | (rs1, rd) =>
              (do
                if ((← (currentlyEnabled Ext_Zca)) : Bool)
                then (pure (some true))
                else (pure none)))
        else (pure none)) with
      | .some result => (pure result)
      | none =>
        (do
          match (← do
            let v__737 := head_exp_
            if (((let mapping4_ : (BitVec 3) := (Sail.BitVec.extractLsb v__737 4 2)
                 let mapping3_ : (BitVec 3) := (Sail.BitVec.extractLsb v__737 9 7)
                 ((encdec_creg_backwards_matches mapping3_) && (encdec_creg_backwards_matches
                     mapping4_))) && (((Sail.BitVec.extractLsb v__737 15 13) == (0b011#3 : (BitVec 3))) && ((Sail.BitVec.extractLsb
                       v__737 1 0) == (0b00#2 : (BitVec 2))))) : Bool)
            then
              (do
                let mapping4_ : (BitVec 3) := (Sail.BitVec.extractLsb v__737 4 2)
                let mapping3_ : (BitVec 3) := (Sail.BitVec.extractLsb v__737 9 7)
                match ((encdec_creg_backwards mapping3_), (encdec_creg_backwards mapping4_)) with
                | (rs1, rd) =>
                  (do
                    if (((xlen == 64) && (← (currentlyEnabled Ext_Zca))) : Bool)
                    then (pure (some true))
                    else (pure none)))
            else (pure none)) with
          | .some result => (pure result)
          | none =>
            (do
              match (← do
                let v__734 := head_exp_
                if (((let mapping6_ : (BitVec 3) := (Sail.BitVec.extractLsb v__734 4 2)
                     let mapping5_ : (BitVec 3) := (Sail.BitVec.extractLsb v__734 9 7)
                     ((encdec_creg_backwards_matches mapping5_) && (encdec_creg_backwards_matches
                         mapping6_))) && (((Sail.BitVec.extractLsb v__734 15 13) == (0b110#3 : (BitVec 3))) && ((Sail.BitVec.extractLsb
                           v__734 1 0) == (0b00#2 : (BitVec 2))))) : Bool)
                then
                  (do
                    let mapping6_ : (BitVec 3) := (Sail.BitVec.extractLsb v__734 4 2)
                    let mapping5_ : (BitVec 3) := (Sail.BitVec.extractLsb v__734 9 7)
                    match ((encdec_creg_backwards mapping5_), (encdec_creg_backwards mapping6_)) with
                    | (rs1, rs2) =>
                      (do
                        if ((← (currentlyEnabled Ext_Zca)) : Bool)
                        then (pure (some true))
                        else (pure none)))
                else (pure none)) with
              | .some result => (pure result)
              | none =>
                (do
                  match (← do
                    let v__731 := head_exp_
                    if (((let mapping8_ : (BitVec 3) := (Sail.BitVec.extractLsb v__731 4 2)
                         let mapping7_ : (BitVec 3) := (Sail.BitVec.extractLsb v__731 9 7)
                         ((encdec_creg_backwards_matches mapping7_) && (encdec_creg_backwards_matches
                             mapping8_))) && (((Sail.BitVec.extractLsb v__731 15 13) == (0b111#3 : (BitVec 3))) && ((Sail.BitVec.extractLsb
                               v__731 1 0) == (0b00#2 : (BitVec 2))))) : Bool)
                    then
                      (do
                        let mapping8_ : (BitVec 3) := (Sail.BitVec.extractLsb v__731 4 2)
                        let mapping7_ : (BitVec 3) := (Sail.BitVec.extractLsb v__731 9 7)
                        match ((encdec_creg_backwards mapping7_), (encdec_creg_backwards mapping8_)) with
                        | (rs1, rs2) =>
                          (do
                            if (((xlen == 64) && (← (currentlyEnabled Ext_Zca))) : Bool)
                            then (pure (some true))
                            else (pure none)))
                    else (pure none)) with
                  | .some result => (pure result)
                  | none =>
                    (do
                      match (← do
                        let v__728 := head_exp_
                        if (((let mapping9_ : (BitVec 5) := (Sail.BitVec.extractLsb v__728 11 7)
                             (encdec_reg_backwards_matches mapping9_)) && (((Sail.BitVec.extractLsb
                                   v__728 15 13) == (0b000#3 : (BitVec 3))) && ((Sail.BitVec.extractLsb
                                   v__728 1 0) == (0b01#2 : (BitVec 2))))) : Bool)
                        then
                          (do
                            let mapping9_ : (BitVec 5) := (Sail.BitVec.extractLsb v__728 11 7)
                            let rsd ← do (encdec_reg_backwards mapping9_)
                            if (((bne rsd zreg) && (← (currentlyEnabled Ext_Zca))) : Bool)
                            then (pure (some true))
                            else (pure none))
                        else (pure none)) with
                      | .some result => (pure result)
                      | none =>
                        (do
                          match (← do
                            let v__722 := head_exp_
                            if ((((xlen == 32) && (← (currentlyEnabled Ext_Zca))) && (((Sail.BitVec.extractLsb
                                       v__722 15 13) == (0b001#3 : (BitVec 3))) && ((Sail.BitVec.extractLsb
                                       v__722 1 0) == (0b01#2 : (BitVec 2))))) : Bool)
                            then (pure (some true))
                            else
                              (do
                                if (((let mapping10_ : (BitVec 5) :=
                                       (Sail.BitVec.extractLsb v__722 11 7)
                                     (encdec_reg_backwards_matches mapping10_)) && (((Sail.BitVec.extractLsb
                                           v__722 15 13) == (0b001#3 : (BitVec 3))) && ((Sail.BitVec.extractLsb
                                           v__722 1 0) == (0b01#2 : (BitVec 2))))) : Bool)
                                then
                                  (do
                                    let mapping10_ : (BitVec 5) :=
                                      (Sail.BitVec.extractLsb v__722 11 7)
                                    let rsd ← do (encdec_reg_backwards mapping10_)
                                    if (((bne rsd zreg) && ((xlen == 64) && (← (currentlyEnabled
                                               Ext_Zca)))) : Bool)
                                    then (pure (some true))
                                    else (pure none))
                                else (pure none))) with
                          | .some result => (pure result)
                          | none =>
                            (do
                              match (← do
                                let v__719 := head_exp_
                                if (((let mapping11_ : (BitVec 5) :=
                                       (Sail.BitVec.extractLsb v__719 11 7)
                                     (encdec_reg_backwards_matches mapping11_)) && (((Sail.BitVec.extractLsb
                                           v__719 15 13) == (0b010#3 : (BitVec 3))) && ((Sail.BitVec.extractLsb
                                           v__719 1 0) == (0b01#2 : (BitVec 2))))) : Bool)
                                then
                                  (do
                                    let mapping11_ : (BitVec 5) :=
                                      (Sail.BitVec.extractLsb v__719 11 7)
                                    let rd ← do (encdec_reg_backwards mapping11_)
                                    if ((← (currentlyEnabled Ext_Zca)) : Bool)
                                    then (pure (some true))
                                    else (pure none))
                                else (pure none)) with
                              | .some result => (pure result)
                              | none =>
                                (do
                                  match (← do
                                    let v__712 := head_exp_
                                    if (((← do
                                           let nzi9 : (BitVec 1) :=
                                             (Sail.BitVec.extractLsb v__712 12 12)
                                           let nzi87 : (BitVec 2) :=
                                             (Sail.BitVec.extractLsb v__712 4 3)
                                           let nzi6 : (BitVec 1) :=
                                             (Sail.BitVec.extractLsb v__712 5 5)
                                           let nzi5 : (BitVec 1) :=
                                             (Sail.BitVec.extractLsb v__712 2 2)
                                           let nzi4 : (BitVec 1) :=
                                             (Sail.BitVec.extractLsb v__712 6 6)
                                           (pure (((nzi9 +++ (nzi87 +++ (nzi6 +++ (nzi5 +++ nzi4)))) != 0b000000#6) && (← (currentlyEnabled
                                                   Ext_Zca))))) && (((Sail.BitVec.extractLsb v__712
                                               15 13) == (0b011#3 : (BitVec 3))) && (((Sail.BitVec.extractLsb
                                                 v__712 11 7) == (0b00010#5 : (BitVec 5))) && ((Sail.BitVec.extractLsb
                                                 v__712 1 0) == (0b01#2 : (BitVec 2)))))) : Bool)
                                    then (pure (some true))
                                    else
                                      (do
                                        if (((let mapping12_ : (BitVec 5) :=
                                               (Sail.BitVec.extractLsb v__712 11 7)
                                             (encdec_reg_backwards_matches mapping12_)) && (((Sail.BitVec.extractLsb
                                                   v__712 15 13) == (0b011#3 : (BitVec 3))) && ((Sail.BitVec.extractLsb
                                                   v__712 1 0) == (0b01#2 : (BitVec 2))))) : Bool)
                                        then
                                          (do
                                            let mapping12_ : (BitVec 5) :=
                                              (Sail.BitVec.extractLsb v__712 11 7)
                                            let imm17 : (BitVec 1) :=
                                              (Sail.BitVec.extractLsb v__712 12 12)
                                            let imm1612 : (BitVec 5) :=
                                              (Sail.BitVec.extractLsb v__712 6 2)
                                            let rd ← do (encdec_reg_backwards mapping12_)
                                            if (((bne rd sp) && (((imm17 +++ imm1612) != 0b000000#6) && (← (currentlyEnabled
                                                       Ext_Zca)))) : Bool)
                                            then (pure (some true))
                                            else (pure none))
                                        else (pure none))) with
                                  | .some result => (pure result)
                                  | none =>
                                    (do
                                      match (← do
                                        let v__708 := head_exp_
                                        if (((let mapping13_ : (BitVec 3) :=
                                               (Sail.BitVec.extractLsb v__708 9 7)
                                             (encdec_creg_backwards_matches mapping13_)) && (((Sail.BitVec.extractLsb
                                                   v__708 15 13) == (0b100#3 : (BitVec 3))) && (((Sail.BitVec.extractLsb
                                                     v__708 11 10) == (0b00#2 : (BitVec 2))) && ((Sail.BitVec.extractLsb
                                                     v__708 1 0) == (0b01#2 : (BitVec 2)))))) : Bool)
                                        then
                                          (do
                                            let shamt5 : (BitVec 1) :=
                                              (Sail.BitVec.extractLsb v__708 12 12)
                                            let mapping13_ : (BitVec 3) :=
                                              (Sail.BitVec.extractLsb v__708 9 7)
                                            let rsd := (encdec_creg_backwards mapping13_)
                                            if ((((xlen == 64) || (shamt5 == 0#1)) && (← (currentlyEnabled
                                                     Ext_Zca))) : Bool)
                                            then (pure (some true))
                                            else (pure none))
                                        else (pure none)) with
                                      | .some result => (pure result)
                                      | none =>
                                        (do
                                          match (← do
                                            let v__704 := head_exp_
                                            if (((let mapping14_ : (BitVec 3) :=
                                                   (Sail.BitVec.extractLsb v__704 9 7)
                                                 (encdec_creg_backwards_matches mapping14_)) && (((Sail.BitVec.extractLsb
                                                       v__704 15 13) == (0b100#3 : (BitVec 3))) && (((Sail.BitVec.extractLsb
                                                         v__704 11 10) == (0b01#2 : (BitVec 2))) && ((Sail.BitVec.extractLsb
                                                         v__704 1 0) == (0b01#2 : (BitVec 2)))))) : Bool)
                                            then
                                              (do
                                                let shamt5 : (BitVec 1) :=
                                                  (Sail.BitVec.extractLsb v__704 12 12)
                                                let mapping14_ : (BitVec 3) :=
                                                  (Sail.BitVec.extractLsb v__704 9 7)
                                                let rsd := (encdec_creg_backwards mapping14_)
                                                if ((((xlen == 64) || (shamt5 == 0#1)) && (← (currentlyEnabled
                                                         Ext_Zca))) : Bool)
                                                then (pure (some true))
                                                else (pure none))
                                            else (pure none)) with
                                          | .some result => (pure result)
                                          | none =>
                                            (do
                                              match (← do
                                                let v__700 := head_exp_
                                                if (((let mapping15_ : (BitVec 3) :=
                                                       (Sail.BitVec.extractLsb v__700 9 7)
                                                     (encdec_creg_backwards_matches mapping15_)) && (((Sail.BitVec.extractLsb
                                                           v__700 15 13) == (0b100#3 : (BitVec 3))) && (((Sail.BitVec.extractLsb
                                                             v__700 11 10) == (0b10#2 : (BitVec 2))) && ((Sail.BitVec.extractLsb
                                                             v__700 1 0) == (0b01#2 : (BitVec 2)))))) : Bool)
                                                then
                                                  (do
                                                    let mapping15_ : (BitVec 3) :=
                                                      (Sail.BitVec.extractLsb v__700 9 7)
                                                    let rsd := (encdec_creg_backwards mapping15_)
                                                    if ((← (currentlyEnabled Ext_Zca)) : Bool)
                                                    then (pure (some true))
                                                    else (pure none))
                                                else (pure none)) with
                                              | .some result => (pure result)
                                              | none =>
                                                (do
                                                  match (← do
                                                    let v__694 := head_exp_
                                                    if (((let mapping17_ : (BitVec 3) :=
                                                           (Sail.BitVec.extractLsb v__694 4 2)
                                                         let mapping16_ : (BitVec 3) :=
                                                           (Sail.BitVec.extractLsb v__694 9 7)
                                                         ((encdec_creg_backwards_matches mapping16_) && (encdec_creg_backwards_matches
                                                             mapping17_))) && (((Sail.BitVec.extractLsb
                                                               v__694 15 10) == (0b100011#6 : (BitVec 6))) && (((Sail.BitVec.extractLsb
                                                                 v__694 6 5) == (0b00#2 : (BitVec 2))) && ((Sail.BitVec.extractLsb
                                                                 v__694 1 0) == (0b01#2 : (BitVec 2)))))) : Bool)
                                                    then
                                                      (do
                                                        let mapping17_ : (BitVec 3) :=
                                                          (Sail.BitVec.extractLsb v__694 4 2)
                                                        let mapping16_ : (BitVec 3) :=
                                                          (Sail.BitVec.extractLsb v__694 9 7)
                                                        match ((encdec_creg_backwards mapping16_), (encdec_creg_backwards
                                                          mapping17_)) with
                                                        | (rsd, rs2) =>
                                                          (do
                                                            if ((← (currentlyEnabled Ext_Zca)) : Bool)
                                                            then (pure (some true))
                                                            else (pure none)))
                                                    else (pure none)) with
                                                  | .some result => (pure result)
                                                  | none =>
                                                    (do
                                                      match (← do
                                                        let v__688 := head_exp_
                                                        if (((let mapping19_ : (BitVec 3) :=
                                                               (Sail.BitVec.extractLsb v__688 4 2)
                                                             let mapping18_ : (BitVec 3) :=
                                                               (Sail.BitVec.extractLsb v__688 9 7)
                                                             ((encdec_creg_backwards_matches
                                                                 mapping18_) && (encdec_creg_backwards_matches
                                                                 mapping19_))) && (((Sail.BitVec.extractLsb
                                                                   v__688 15 10) == (0b100011#6 : (BitVec 6))) && (((Sail.BitVec.extractLsb
                                                                     v__688 6 5) == (0b01#2 : (BitVec 2))) && ((Sail.BitVec.extractLsb
                                                                     v__688 1 0) == (0b01#2 : (BitVec 2)))))) : Bool)
                                                        then
                                                          (do
                                                            let mapping19_ : (BitVec 3) :=
                                                              (Sail.BitVec.extractLsb v__688 4 2)
                                                            let mapping18_ : (BitVec 3) :=
                                                              (Sail.BitVec.extractLsb v__688 9 7)
                                                            match ((encdec_creg_backwards mapping18_), (encdec_creg_backwards
                                                              mapping19_)) with
                                                            | (rsd, rs2) =>
                                                              (do
                                                                if ((← (currentlyEnabled Ext_Zca)) : Bool)
                                                                then (pure (some true))
                                                                else (pure none)))
                                                        else (pure none)) with
                                                      | .some result => (pure result)
                                                      | none =>
                                                        (do
                                                          match (← do
                                                            let v__682 := head_exp_
                                                            if (((let mapping21_ : (BitVec 3) :=
                                                                   (Sail.BitVec.extractLsb v__682 4
                                                                     2)
                                                                 let mapping20_ : (BitVec 3) :=
                                                                   (Sail.BitVec.extractLsb v__682 9
                                                                     7)
                                                                 ((encdec_creg_backwards_matches
                                                                     mapping20_) && (encdec_creg_backwards_matches
                                                                     mapping21_))) && (((Sail.BitVec.extractLsb
                                                                       v__682 15 10) == (0b100011#6 : (BitVec 6))) && (((Sail.BitVec.extractLsb
                                                                         v__682 6 5) == (0b10#2 : (BitVec 2))) && ((Sail.BitVec.extractLsb
                                                                         v__682 1 0) == (0b01#2 : (BitVec 2)))))) : Bool)
                                                            then
                                                              (do
                                                                let mapping21_ : (BitVec 3) :=
                                                                  (Sail.BitVec.extractLsb v__682 4 2)
                                                                let mapping20_ : (BitVec 3) :=
                                                                  (Sail.BitVec.extractLsb v__682 9 7)
                                                                match ((encdec_creg_backwards
                                                                  mapping20_), (encdec_creg_backwards
                                                                  mapping21_)) with
                                                                | (rsd, rs2) =>
                                                                  (do
                                                                    if ((← (currentlyEnabled
                                                                           Ext_Zca)) : Bool)
                                                                    then (pure (some true))
                                                                    else (pure none)))
                                                            else (pure none)) with
                                                          | .some result => (pure result)
                                                          | none =>
                                                            (do
                                                              match (← do
                                                                let v__676 := head_exp_
                                                                if (((let mapping23_ : (BitVec 3) :=
                                                                       (Sail.BitVec.extractLsb
                                                                         v__676 4 2)
                                                                     let mapping22_ : (BitVec 3) :=
                                                                       (Sail.BitVec.extractLsb
                                                                         v__676 9 7)
                                                                     ((encdec_creg_backwards_matches
                                                                         mapping22_) && (encdec_creg_backwards_matches
                                                                         mapping23_))) && (((Sail.BitVec.extractLsb
                                                                           v__676 15 10) == (0b100011#6 : (BitVec 6))) && (((Sail.BitVec.extractLsb
                                                                             v__676 6 5) == (0b11#2 : (BitVec 2))) && ((Sail.BitVec.extractLsb
                                                                             v__676 1 0) == (0b01#2 : (BitVec 2)))))) : Bool)
                                                                then
                                                                  (do
                                                                    let mapping23_ : (BitVec 3) :=
                                                                      (Sail.BitVec.extractLsb v__676
                                                                        4 2)
                                                                    let mapping22_ : (BitVec 3) :=
                                                                      (Sail.BitVec.extractLsb v__676
                                                                        9 7)
                                                                    match ((encdec_creg_backwards
                                                                      mapping22_), (encdec_creg_backwards
                                                                      mapping23_)) with
                                                                    | (rsd, rs2) =>
                                                                      (do
                                                                        if ((← (currentlyEnabled
                                                                               Ext_Zca)) : Bool)
                                                                        then (pure (some true))
                                                                        else (pure none)))
                                                                else (pure none)) with
                                                              | .some result => (pure result)
                                                              | none =>
                                                                (do
                                                                  match (← do
                                                                    let v__670 := head_exp_
                                                                    if (((let mapping25_ : (BitVec 3) :=
                                                                           (Sail.BitVec.extractLsb
                                                                             v__670 4 2)
                                                                         let mapping24_ : (BitVec 3) :=
                                                                           (Sail.BitVec.extractLsb
                                                                             v__670 9 7)
                                                                         ((encdec_creg_backwards_matches
                                                                             mapping24_) && (encdec_creg_backwards_matches
                                                                             mapping25_))) && (((Sail.BitVec.extractLsb
                                                                               v__670 15 10) == (0b100111#6 : (BitVec 6))) && (((Sail.BitVec.extractLsb
                                                                                 v__670 6 5) == (0b00#2 : (BitVec 2))) && ((Sail.BitVec.extractLsb
                                                                                 v__670 1 0) == (0b01#2 : (BitVec 2)))))) : Bool)
                                                                    then
                                                                      (do
                                                                        let mapping25_ : (BitVec 3) :=
                                                                          (Sail.BitVec.extractLsb
                                                                            v__670 4 2)
                                                                        let mapping24_ : (BitVec 3) :=
                                                                          (Sail.BitVec.extractLsb
                                                                            v__670 9 7)
                                                                        match ((encdec_creg_backwards
                                                                          mapping24_), (encdec_creg_backwards
                                                                          mapping25_)) with
                                                                        | (rsd, rs2) =>
                                                                          (do
                                                                            if (((xlen == 64) && (← (currentlyEnabled
                                                                                     Ext_Zca))) : Bool)
                                                                            then (pure (some true))
                                                                            else (pure none)))
                                                                    else (pure none)) with
                                                                  | .some result => (pure result)
                                                                  | none =>
                                                                    (do
                                                                      match (← do
                                                                        let v__664 := head_exp_
                                                                        if (((let mapping27_ : (BitVec 3) :=
                                                                               (Sail.BitVec.extractLsb
                                                                                 v__664 4 2)
                                                                             let mapping26_ : (BitVec 3) :=
                                                                               (Sail.BitVec.extractLsb
                                                                                 v__664 9 7)
                                                                             ((encdec_creg_backwards_matches
                                                                                 mapping26_) && (encdec_creg_backwards_matches
                                                                                 mapping27_))) && (((Sail.BitVec.extractLsb
                                                                                   v__664 15 10) == (0b100111#6 : (BitVec 6))) && (((Sail.BitVec.extractLsb
                                                                                     v__664 6 5) == (0b01#2 : (BitVec 2))) && ((Sail.BitVec.extractLsb
                                                                                     v__664 1 0) == (0b01#2 : (BitVec 2)))))) : Bool)
                                                                        then
                                                                          (do
                                                                            let mapping27_ : (BitVec 3) :=
                                                                              (Sail.BitVec.extractLsb
                                                                                v__664 4 2)
                                                                            let mapping26_ : (BitVec 3) :=
                                                                              (Sail.BitVec.extractLsb
                                                                                v__664 9 7)
                                                                            match ((encdec_creg_backwards
                                                                              mapping26_), (encdec_creg_backwards
                                                                              mapping27_)) with
                                                                            | (rsd, rs2) =>
                                                                              (do
                                                                                if (((xlen == 64) && (← (currentlyEnabled
                                                                                         Ext_Zca))) : Bool)
                                                                                then
                                                                                  (pure (some true))
                                                                                else (pure none)))
                                                                        else (pure none)) with
                                                                      | .some result =>
                                                                        (pure result)
                                                                      | none =>
                                                                        (do
                                                                          match (← do
                                                                            let v__658 := head_exp_
                                                                            if (((← (currentlyEnabled
                                                                                     Ext_Zca)) && (((Sail.BitVec.extractLsb
                                                                                       v__658 15 13) == (0b101#3 : (BitVec 3))) && ((Sail.BitVec.extractLsb
                                                                                       v__658 1 0) == (0b01#2 : (BitVec 2))))) : Bool)
                                                                            then (pure (some true))
                                                                            else
                                                                              (do
                                                                                if (((let mapping28_ : (BitVec 3) :=
                                                                                       (Sail.BitVec.extractLsb
                                                                                         v__658 9 7)
                                                                                     (encdec_creg_backwards_matches
                                                                                       mapping28_)) && (((Sail.BitVec.extractLsb
                                                                                           v__658 15
                                                                                           13) == (0b110#3 : (BitVec 3))) && ((Sail.BitVec.extractLsb
                                                                                           v__658 1
                                                                                           0) == (0b01#2 : (BitVec 2))))) : Bool)
                                                                                then
                                                                                  (do
                                                                                    let mapping28_ : (BitVec 3) :=
                                                                                      (Sail.BitVec.extractLsb
                                                                                        v__658 9 7)
                                                                                    let rs :=
                                                                                      (encdec_creg_backwards
                                                                                        mapping28_)
                                                                                    if ((← (currentlyEnabled
                                                                                           Ext_Zca)) : Bool)
                                                                                    then
                                                                                      (pure (some
                                                                                          true))
                                                                                    else (pure none))
                                                                                else (pure none))) with
                                                                          | .some result =>
                                                                            (pure result)
                                                                          | none =>
                                                                            (do
                                                                              match (← do
                                                                                let v__655 :=
                                                                                  head_exp_
                                                                                if (((let mapping29_ : (BitVec 3) :=
                                                                                       (Sail.BitVec.extractLsb
                                                                                         v__655 9 7)
                                                                                     (encdec_creg_backwards_matches
                                                                                       mapping29_)) && (((Sail.BitVec.extractLsb
                                                                                           v__655 15
                                                                                           13) == (0b111#3 : (BitVec 3))) && ((Sail.BitVec.extractLsb
                                                                                           v__655 1
                                                                                           0) == (0b01#2 : (BitVec 2))))) : Bool)
                                                                                then
                                                                                  (do
                                                                                    let mapping29_ : (BitVec 3) :=
                                                                                      (Sail.BitVec.extractLsb
                                                                                        v__655 9 7)
                                                                                    let rs :=
                                                                                      (encdec_creg_backwards
                                                                                        mapping29_)
                                                                                    if ((← (currentlyEnabled
                                                                                           Ext_Zca)) : Bool)
                                                                                    then
                                                                                      (pure (some
                                                                                          true))
                                                                                    else (pure none))
                                                                                else (pure none)) with
                                                                              | .some result =>
                                                                                (pure result)
                                                                              | none =>
                                                                                (do
                                                                                  match (← do
                                                                                    let v__652 :=
                                                                                      head_exp_
                                                                                    if (((let mapping30_ : (BitVec 5) :=
                                                                                           (Sail.BitVec.extractLsb
                                                                                             v__652
                                                                                             11 7)
                                                                                         (encdec_reg_backwards_matches
                                                                                           mapping30_)) && (((Sail.BitVec.extractLsb
                                                                                               v__652
                                                                                               15 13) == (0b000#3 : (BitVec 3))) && ((Sail.BitVec.extractLsb
                                                                                               v__652
                                                                                               1 0) == (0b10#2 : (BitVec 2))))) : Bool)
                                                                                    then
                                                                                      (do
                                                                                        let shamt5 : (BitVec 1) :=
                                                                                          (Sail.BitVec.extractLsb
                                                                                            v__652
                                                                                            12 12)
                                                                                        let mapping30_ : (BitVec 5) :=
                                                                                          (Sail.BitVec.extractLsb
                                                                                            v__652
                                                                                            11 7)
                                                                                        let rsd ← do
                                                                                          (encdec_reg_backwards
                                                                                            mapping30_)
                                                                                        if ((((xlen == 64) || (shamt5 == 0#1)) && (← (currentlyEnabled
                                                                                                 Ext_Zca))) : Bool)
                                                                                        then
                                                                                          (pure (some
                                                                                              true))
                                                                                        else
                                                                                          (pure none))
                                                                                    else (pure none)) with
                                                                                  | .some result =>
                                                                                    (pure result)
                                                                                  | none =>
                                                                                    (do
                                                                                      match (← do
                                                                                        let v__649 :=
                                                                                          head_exp_
                                                                                        if (((let mapping31_ : (BitVec 5) :=
                                                                                               (Sail.BitVec.extractLsb
                                                                                                 v__649
                                                                                                 11
                                                                                                 7)
                                                                                             (encdec_reg_backwards_matches
                                                                                               mapping31_)) && (((Sail.BitVec.extractLsb
                                                                                                   v__649
                                                                                                   15
                                                                                                   13) == (0b010#3 : (BitVec 3))) && ((Sail.BitVec.extractLsb
                                                                                                   v__649
                                                                                                   1
                                                                                                   0) == (0b10#2 : (BitVec 2))))) : Bool)
                                                                                        then
                                                                                          (do
                                                                                            let mapping31_ : (BitVec 5) :=
                                                                                              (Sail.BitVec.extractLsb
                                                                                                v__649
                                                                                                11 7)
                                                                                            let rd ← do
                                                                                              (encdec_reg_backwards
                                                                                                mapping31_)
                                                                                            if (((bne
                                                                                                   rd
                                                                                                   zreg) && (← (currentlyEnabled
                                                                                                     Ext_Zca))) : Bool)
                                                                                            then
                                                                                              (pure (some
                                                                                                  true))
                                                                                            else
                                                                                              (pure none))
                                                                                        else
                                                                                          (pure none)) with
                                                                                      | .some result =>
                                                                                        (pure result)
                                                                                      | none =>
                                                                                        (do
                                                                                          match (← do
                                                                                            let v__646 :=
                                                                                              head_exp_
                                                                                            if (((let mapping32_ : (BitVec 5) :=
                                                                                                   (Sail.BitVec.extractLsb
                                                                                                     v__646
                                                                                                     11
                                                                                                     7)
                                                                                                 (encdec_reg_backwards_matches
                                                                                                   mapping32_)) && (((Sail.BitVec.extractLsb
                                                                                                       v__646
                                                                                                       15
                                                                                                       13) == (0b011#3 : (BitVec 3))) && ((Sail.BitVec.extractLsb
                                                                                                       v__646
                                                                                                       1
                                                                                                       0) == (0b10#2 : (BitVec 2))))) : Bool)
                                                                                            then
                                                                                              (do
                                                                                                let mapping32_ : (BitVec 5) :=
                                                                                                  (Sail.BitVec.extractLsb
                                                                                                    v__646
                                                                                                    11
                                                                                                    7)
                                                                                                let rd ← do
                                                                                                  (encdec_reg_backwards
                                                                                                    mapping32_)
                                                                                                if (((bne
                                                                                                       rd
                                                                                                       zreg) && ((xlen == 64) && (← (currentlyEnabled
                                                                                                           Ext_Zca)))) : Bool)
                                                                                                then
                                                                                                  (pure (some
                                                                                                      true))
                                                                                                else
                                                                                                  (pure none))
                                                                                            else
                                                                                              (pure none)) with
                                                                                          | .some result =>
                                                                                            (pure result)
                                                                                          | none =>
                                                                                            (do
                                                                                              match (← do
                                                                                                let v__643 :=
                                                                                                  head_exp_
                                                                                                if (((let mapping33_ : (BitVec 5) :=
                                                                                                       (Sail.BitVec.extractLsb
                                                                                                         v__643
                                                                                                         6
                                                                                                         2)
                                                                                                     (encdec_reg_backwards_matches
                                                                                                       mapping33_)) && (((Sail.BitVec.extractLsb
                                                                                                           v__643
                                                                                                           15
                                                                                                           13) == (0b110#3 : (BitVec 3))) && ((Sail.BitVec.extractLsb
                                                                                                           v__643
                                                                                                           1
                                                                                                           0) == (0b10#2 : (BitVec 2))))) : Bool)
                                                                                                then
                                                                                                  (do
                                                                                                    let mapping33_ : (BitVec 5) :=
                                                                                                      (Sail.BitVec.extractLsb
                                                                                                        v__643
                                                                                                        6
                                                                                                        2)
                                                                                                    let rs2 ← do
                                                                                                      (encdec_reg_backwards
                                                                                                        mapping33_)
                                                                                                    if ((← (currentlyEnabled
                                                                                                           Ext_Zca)) : Bool)
                                                                                                    then
                                                                                                      (pure (some
                                                                                                          true))
                                                                                                    else
                                                                                                      (pure none))
                                                                                                else
                                                                                                  (pure none)) with
                                                                                              | .some result =>
                                                                                                (pure result)
                                                                                              | none =>
                                                                                                (do
                                                                                                  match (← do
                                                                                                    let v__640 :=
                                                                                                      head_exp_
                                                                                                    if (((let mapping34_ : (BitVec 5) :=
                                                                                                           (Sail.BitVec.extractLsb
                                                                                                             v__640
                                                                                                             6
                                                                                                             2)
                                                                                                         (encdec_reg_backwards_matches
                                                                                                           mapping34_)) && (((Sail.BitVec.extractLsb
                                                                                                               v__640
                                                                                                               15
                                                                                                               13) == (0b111#3 : (BitVec 3))) && ((Sail.BitVec.extractLsb
                                                                                                               v__640
                                                                                                               1
                                                                                                               0) == (0b10#2 : (BitVec 2))))) : Bool)
                                                                                                    then
                                                                                                      (do
                                                                                                        let mapping34_ : (BitVec 5) :=
                                                                                                          (Sail.BitVec.extractLsb
                                                                                                            v__640
                                                                                                            6
                                                                                                            2)
                                                                                                        let rs2 ← do
                                                                                                          (encdec_reg_backwards
                                                                                                            mapping34_)
                                                                                                        if (((xlen == 64) && (← (currentlyEnabled
                                                                                                                 Ext_Zca))) : Bool)
                                                                                                        then
                                                                                                          (pure (some
                                                                                                              true))
                                                                                                        else
                                                                                                          (pure none))
                                                                                                    else
                                                                                                      (pure none)) with
                                                                                                  | .some result =>
                                                                                                    (pure result)
                                                                                                  | none =>
                                                                                                    (do
                                                                                                      match (← do
                                                                                                        let v__635 :=
                                                                                                          head_exp_
                                                                                                        if (((let mapping35_ : (BitVec 5) :=
                                                                                                               (Sail.BitVec.extractLsb
                                                                                                                 v__635
                                                                                                                 11
                                                                                                                 7)
                                                                                                             (encdec_reg_backwards_matches
                                                                                                               mapping35_)) && (((Sail.BitVec.extractLsb
                                                                                                                   v__635
                                                                                                                   15
                                                                                                                   12) == (0x8#4 : (BitVec 4))) && ((Sail.BitVec.extractLsb
                                                                                                                   v__635
                                                                                                                   6
                                                                                                                   0) == (0b0000010#7 : (BitVec 7))))) : Bool)
                                                                                                        then
                                                                                                          (do
                                                                                                            let mapping35_ : (BitVec 5) :=
                                                                                                              (Sail.BitVec.extractLsb
                                                                                                                v__635
                                                                                                                11
                                                                                                                7)
                                                                                                            let rs1 ← do
                                                                                                              (encdec_reg_backwards
                                                                                                                mapping35_)
                                                                                                            if (((bne
                                                                                                                   rs1
                                                                                                                   zreg) && (← (currentlyEnabled
                                                                                                                     Ext_Zca))) : Bool)
                                                                                                            then
                                                                                                              (pure (some
                                                                                                                  true))
                                                                                                            else
                                                                                                              (pure none))
                                                                                                        else
                                                                                                          (pure none)) with
                                                                                                      | .some result =>
                                                                                                        (pure result)
                                                                                                      | none =>
                                                                                                        (do
                                                                                                          match (← do
                                                                                                            let v__630 :=
                                                                                                              head_exp_
                                                                                                            if (((let mapping36_ : (BitVec 5) :=
                                                                                                                   (Sail.BitVec.extractLsb
                                                                                                                     v__630
                                                                                                                     11
                                                                                                                     7)
                                                                                                                 (encdec_reg_backwards_matches
                                                                                                                   mapping36_)) && (((Sail.BitVec.extractLsb
                                                                                                                       v__630
                                                                                                                       15
                                                                                                                       12) == (0x9#4 : (BitVec 4))) && ((Sail.BitVec.extractLsb
                                                                                                                       v__630
                                                                                                                       6
                                                                                                                       0) == (0b0000010#7 : (BitVec 7))))) : Bool)
                                                                                                            then
                                                                                                              (do
                                                                                                                let mapping36_ : (BitVec 5) :=
                                                                                                                  (Sail.BitVec.extractLsb
                                                                                                                    v__630
                                                                                                                    11
                                                                                                                    7)
                                                                                                                let rs1 ← do
                                                                                                                  (encdec_reg_backwards
                                                                                                                    mapping36_)
                                                                                                                if (((bne
                                                                                                                       rs1
                                                                                                                       zreg) && (← (currentlyEnabled
                                                                                                                         Ext_Zca))) : Bool)
                                                                                                                then
                                                                                                                  (pure (some
                                                                                                                      true))
                                                                                                                else
                                                                                                                  (pure none))
                                                                                                            else
                                                                                                              (pure none)) with
                                                                                                          | .some result =>
                                                                                                            (pure result)
                                                                                                          | none =>
                                                                                                            (do
                                                                                                              match (← do
                                                                                                                let v__626 :=
                                                                                                                  head_exp_
                                                                                                                if (((let mapping38_ : (BitVec 5) :=
                                                                                                                       (Sail.BitVec.extractLsb
                                                                                                                         v__626
                                                                                                                         6
                                                                                                                         2)
                                                                                                                     let mapping37_ : (BitVec 5) :=
                                                                                                                       (Sail.BitVec.extractLsb
                                                                                                                         v__626
                                                                                                                         11
                                                                                                                         7)
                                                                                                                     ((encdec_reg_backwards_matches
                                                                                                                         mapping37_) && (encdec_reg_backwards_matches
                                                                                                                         mapping38_))) && (((Sail.BitVec.extractLsb
                                                                                                                           v__626
                                                                                                                           15
                                                                                                                           12) == (0x8#4 : (BitVec 4))) && ((Sail.BitVec.extractLsb
                                                                                                                           v__626
                                                                                                                           1
                                                                                                                           0) == (0b10#2 : (BitVec 2))))) : Bool)
                                                                                                                then
                                                                                                                  (do
                                                                                                                    let mapping38_ : (BitVec 5) :=
                                                                                                                      (Sail.BitVec.extractLsb
                                                                                                                        v__626
                                                                                                                        6
                                                                                                                        2)
                                                                                                                    let mapping37_ : (BitVec 5) :=
                                                                                                                      (Sail.BitVec.extractLsb
                                                                                                                        v__626
                                                                                                                        11
                                                                                                                        7)
                                                                                                                    match ((← (encdec_reg_backwards
                                                                                                                        mapping37_)), (← (encdec_reg_backwards
                                                                                                                        mapping38_))) with
                                                                                                                    | (rd, rs2) =>
                                                                                                                      (do
                                                                                                                        if (((bne
                                                                                                                               rs2
                                                                                                                               zreg) && (← (currentlyEnabled
                                                                                                                                 Ext_Zca))) : Bool)
                                                                                                                        then
                                                                                                                          (pure (some
                                                                                                                              true))
                                                                                                                        else
                                                                                                                          (pure none)))
                                                                                                                else
                                                                                                                  (pure none)) with
                                                                                                              | .some result =>
                                                                                                                (pure result)
                                                                                                              | none =>
                                                                                                                (do
                                                                                                                  match (← do
                                                                                                                    let v__616 :=
                                                                                                                      head_exp_
                                                                                                                    if (((← (currentlyEnabled
                                                                                                                             Ext_Zca)) && (v__616 == (0x9002#16 : (BitVec 16)))) : Bool)
                                                                                                                    then
                                                                                                                      (pure (some
                                                                                                                          true))
                                                                                                                    else
                                                                                                                      (do
                                                                                                                        if (((let mapping40_ : (BitVec 5) :=
                                                                                                                               (Sail.BitVec.extractLsb
                                                                                                                                 v__616
                                                                                                                                 6
                                                                                                                                 2)
                                                                                                                             let mapping39_ : (BitVec 5) :=
                                                                                                                               (Sail.BitVec.extractLsb
                                                                                                                                 v__616
                                                                                                                                 11
                                                                                                                                 7)
                                                                                                                             ((encdec_reg_backwards_matches
                                                                                                                                 mapping39_) && (encdec_reg_backwards_matches
                                                                                                                                 mapping40_))) && (((Sail.BitVec.extractLsb
                                                                                                                                   v__616
                                                                                                                                   15
                                                                                                                                   12) == (0x9#4 : (BitVec 4))) && ((Sail.BitVec.extractLsb
                                                                                                                                   v__616
                                                                                                                                   1
                                                                                                                                   0) == (0b10#2 : (BitVec 2))))) : Bool)
                                                                                                                        then
                                                                                                                          (do
                                                                                                                            let mapping40_ : (BitVec 5) :=
                                                                                                                              (Sail.BitVec.extractLsb
                                                                                                                                v__616
                                                                                                                                6
                                                                                                                                2)
                                                                                                                            let mapping39_ : (BitVec 5) :=
                                                                                                                              (Sail.BitVec.extractLsb
                                                                                                                                v__616
                                                                                                                                11
                                                                                                                                7)
                                                                                                                            match ((← (encdec_reg_backwards
                                                                                                                                mapping39_)), (← (encdec_reg_backwards
                                                                                                                                mapping40_))) with
                                                                                                                            | (rsd, rs2) =>
                                                                                                                              (do
                                                                                                                                if (((bne
                                                                                                                                       rs2
                                                                                                                                       zreg) && (← (currentlyEnabled
                                                                                                                                         Ext_Zca))) : Bool)
                                                                                                                                then
                                                                                                                                  (pure (some
                                                                                                                                      true))
                                                                                                                                else
                                                                                                                                  (pure none)))
                                                                                                                        else
                                                                                                                          (pure none))) with
                                                                                                                  | .some result =>
                                                                                                                    (pure result)
                                                                                                                  | none =>
                                                                                                                    (match head_exp_ with
                                                                                                                    | s =>
                                                                                                                      (pure true))))))))))))))))))))))))))))))

def execute_WFI (_ : Unit) : SailM ExecutionResult := do
  match (← readReg cur_privilege) with
  | .Machine => (pure (Enter_Wait WAIT_WFI))
  | .Supervisor =>
    (do
      if (((_get_Mstatus_TW (← readReg mstatus)) == 1#1) : Bool)
      then (pure (Illegal_Instruction ()))
      else (pure (Enter_Wait WAIT_WFI)))
  | .User => (pure (Illegal_Instruction ()))
  | .VirtualUser =>
    (internal_error "extensions/I/base_insts.sail" 604 "Hypervisor extension not supported")
  | .VirtualSupervisor =>
    (internal_error "extensions/I/base_insts.sail" 605 "Hypervisor extension not supported")

def execute_UTYPE (imm : (BitVec 20)) (rd : regidx) (op : uop) : SailM ExecutionResult := do
  let off : xlenbits := (sign_extend (m := 64) (imm +++ 0x000#12))
  (wX_bits rd
    (← do
      match op with
      | .LUI => (pure off)
      | .AUIPC => (pure ((← (get_arch_pc ())) + off))))
  (pure RETIRE_SUCCESS)

/-- Type quantifiers: width : Nat, k_ex162687_ : Bool, k_ex162686_ : Bool, width ∈ {1, 2, 4, 8} -/
def execute_STORECON (aq : Bool) (rl : Bool) (rs2 : regidx) (rs1 : regidx) (width : Nat) (rd : regidx) : SailM ExecutionResult := do
  (PreSail.assert (width ≤b xlen_bytes) "extensions/A/zalrsc_insts.sail:64.28-64.29" : SailM Unit)
  let data ← do (pure (Sail.BitVec.extractLsb (← (rX_bits rs2)) ((width *i 8) -i 1) 0))
  match (← (vmem_write rs1 (zeros (n := 64)) width data (Write Data) (aq && rl) rl true)) with
  | .Ok b =>
    (do
      (wX_bits rd (zero_extend (m := 64) (bool_bits_forwards (! b))))
      (cancel_reservation ())
      (pure RETIRE_SUCCESS))
  | .Err e => (pure e)

/-- Type quantifiers: width : Nat, width ∈ {1, 2, 4, 8} -/
def execute_STORE (imm : (BitVec 12)) (rs2 : regidx) (rs1 : regidx) (width : Nat) : SailM ExecutionResult := do
  let offset : xlenbits := (sign_extend (m := 64) imm)
  (PreSail.assert (width ≤b xlen_bytes) "extensions/I/base_insts.sail:317.28-317.29" : SailM Unit)
  let data ← do (pure (Sail.BitVec.extractLsb (← (rX_bits rs2)) ((width *i 8) -i 1) 0))
  match (← (vmem_write rs1 offset width data (Write Data) false false false)) with
  | .Ok _ => (pure RETIRE_SUCCESS)
  | .Err e => (pure e)

def execute_SRET (_ : Unit) : SailM ExecutionResult := do
  let sret_illegal ← (( do
    match (← readReg cur_privilege) with
    | .User => (pure true)
    | .Supervisor =>
      (pure ((not (← (currentlyEnabled Ext_S))) || ((_get_Mstatus_TSR (← readReg mstatus)) == 1#1)))
    | .Machine => (pure (not (← (currentlyEnabled Ext_S))))
    | .VirtualUser =>
      (internal_error "extensions/I/base_insts.sail" 565 "Hypervisor extension not supported")
    | .VirtualSupervisor =>
      (internal_error "extensions/I/base_insts.sail" 566 "Hypervisor extension not supported") ) :
    SailM Bool )
  if (sret_illegal : Bool)
  then (pure (Illegal_Instruction ()))
  else
    (do
      if ((not (ext_check_xret_priv Supervisor)) : Bool)
      then (pure (Ext_XRET_Priv_Failure ()))
      else
        (do
          (set_next_pc
            (← (exception_handler (← readReg cur_privilege) (CTL_SRET ()) (← readReg PC))))
          (pure RETIRE_SUCCESS)))

def execute_SHIFTIWOP (shamt : (BitVec 5)) (rs1 : regidx) (rd : regidx) (op : sopw) : SailM ExecutionResult := do
  let rs1_val ← do (pure (Sail.BitVec.extractLsb (← (rX_bits rs1)) 31 0))
  let result : (BitVec 32) :=
    match op with
    | .SLLIW => (shift_bits_left rs1_val shamt)
    | .SRLIW => (shift_bits_right rs1_val shamt)
    | .SRAIW => (shift_bits_right_arith rs1_val shamt)
  (wX_bits rd (sign_extend (m := 64) result))
  (pure RETIRE_SUCCESS)

def execute_SHIFTIOP (shamt : (BitVec 6)) (rs1 : regidx) (rd : regidx) (op : sop) : SailM ExecutionResult := do
  let shamt := (Sail.BitVec.extractLsb shamt (log2_xlen -i 1) 0)
  (wX_bits rd
    (← do
      match op with
      | .SLLI => (pure (shift_bits_left (← (rX_bits rs1)) shamt))
      | .SRLI => (pure (shift_bits_right (← (rX_bits rs1)) shamt))
      | .SRAI => (pure (shift_bits_right_arith (← (rX_bits rs1)) shamt))))
  (pure RETIRE_SUCCESS)

def execute_SFENCE_VMA (rs1 : regidx) (rs2 : regidx) : SailM ExecutionResult := do
  let addr ← do
    if ((bne rs1 zreg) : Bool)
    then (pure (some (← (rX_bits rs1))))
    else (pure none)
  let asid ← do
    if ((bne rs2 zreg) : Bool)
    then (pure (some (Sail.BitVec.extractLsb (← (rX_bits rs2)) (asidlen -i 1) 0)))
    else (pure none)
  match (← readReg cur_privilege) with
  | .User => (pure (Illegal_Instruction ()))
  | .Supervisor =>
    (do
      match (_get_Mstatus_TVM (← readReg mstatus)) with
      | 1 => (pure (Illegal_Instruction ()))
      | _ =>
        (do
          (flush_TLB asid addr)
          (pure RETIRE_SUCCESS)))
  | .Machine =>
    (do
      (flush_TLB asid addr)
      (pure RETIRE_SUCCESS))
  | .VirtualUser =>
    (internal_error "extensions/I/base_insts.sail" 630 "Hypervisor extension not supported")
  | .VirtualSupervisor =>
    (internal_error "extensions/I/base_insts.sail" 631 "Hypervisor extension not supported")

def execute_RTYPEW (rs2 : regidx) (rs1 : regidx) (rd : regidx) (op : ropw) : SailM ExecutionResult := do
  let rs1_val ← do (pure (Sail.BitVec.extractLsb (← (rX_bits rs1)) 31 0))
  let rs2_val ← do (pure (Sail.BitVec.extractLsb (← (rX_bits rs2)) 31 0))
  let result : (BitVec 32) :=
    match op with
    | .ADDW => (rs1_val + rs2_val)
    | .SUBW => (rs1_val - rs2_val)
    | .SLLW => (shift_bits_left rs1_val (Sail.BitVec.extractLsb rs2_val 4 0))
    | .SRLW => (shift_bits_right rs1_val (Sail.BitVec.extractLsb rs2_val 4 0))
    | .SRAW => (shift_bits_right_arith rs1_val (Sail.BitVec.extractLsb rs2_val 4 0))
  (wX_bits rd (sign_extend (m := 64) result))
  (pure RETIRE_SUCCESS)

def execute_RTYPE (rs2 : regidx) (rs1 : regidx) (rd : regidx) (op : rop) : SailM ExecutionResult := do
  (wX_bits rd
    (← do
      match op with
      | .ADD => (pure ((← (rX_bits rs1)) + (← (rX_bits rs2))))
      | .SLT =>
        (pure (zero_extend (m := 64)
            (bool_to_bits (zopz0zI_s (← (rX_bits rs1)) (← (rX_bits rs2))))))
      | .SLTU =>
        (pure (zero_extend (m := 64)
            (bool_to_bits (zopz0zI_u (← (rX_bits rs1)) (← (rX_bits rs2))))))
      | .AND => (pure ((← (rX_bits rs1)) &&& (← (rX_bits rs2))))
      | .OR => (pure ((← (rX_bits rs1)) ||| (← (rX_bits rs2))))
      | .XOR => (pure ((← (rX_bits rs1)) ^^^ (← (rX_bits rs2))))
      | .SLL =>
        (pure (shift_bits_left (← (rX_bits rs1))
            (Sail.BitVec.extractLsb (← (rX_bits rs2)) (log2_xlen -i 1) 0)))
      | .SRL =>
        (pure (shift_bits_right (← (rX_bits rs1))
            (Sail.BitVec.extractLsb (← (rX_bits rs2)) (log2_xlen -i 1) 0)))
      | .SUB => (pure ((← (rX_bits rs1)) - (← (rX_bits rs2))))
      | .SRA =>
        (pure (shift_bits_right_arith (← (rX_bits rs1))
            (Sail.BitVec.extractLsb (← (rX_bits rs2)) (log2_xlen -i 1) 0)))))
  (pure RETIRE_SUCCESS)

/-- Type quantifiers: k_ex162771_ : Bool -/
def execute_REMW (rs2 : regidx) (rs1 : regidx) (rd : regidx) (is_unsigned : Bool) : SailM ExecutionResult := do
  let rs1_bits ← do (pure (Sail.BitVec.extractLsb (← (rX_bits rs1)) 31 0))
  let rs2_bits ← do (pure (Sail.BitVec.extractLsb (← (rX_bits rs2)) 31 0))
  let rs1_int :=
    if (is_unsigned : Bool)
    then (BitVec.toNatInt rs1_bits)
    else (BitVec.toInt rs1_bits)
  let rs2_int :=
    if (is_unsigned : Bool)
    then (BitVec.toNatInt rs2_bits)
    else (BitVec.toInt rs2_bits)
  let remainder :=
    if ((rs2_int == 0) : Bool)
    then rs1_int
    else (Int.tmod rs1_int rs2_int)
  (wX_bits rd (sign_extend (m := 64) (to_bits_truncate (l := 32) remainder)))
  (pure RETIRE_SUCCESS)

/-- Type quantifiers: k_ex162780_ : Bool -/
def execute_REM (rs2 : regidx) (rs1 : regidx) (rd : regidx) (is_unsigned : Bool) : SailM ExecutionResult := do
  let rs1_bits ← do (rX_bits rs1)
  let rs2_bits ← do (rX_bits rs2)
  let rs1_int :=
    if (is_unsigned : Bool)
    then (BitVec.toNatInt rs1_bits)
    else (BitVec.toInt rs1_bits)
  let rs2_int :=
    if (is_unsigned : Bool)
    then (BitVec.toNatInt rs2_bits)
    else (BitVec.toInt rs2_bits)
  let remainder :=
    if ((rs2_int == 0) : Bool)
    then rs1_int
    else (Int.tmod rs1_int rs2_int)
  (wX_bits rd (to_bits_truncate (l := 64) remainder))
  (pure RETIRE_SUCCESS)

def execute_MULW (rs2 : regidx) (rs1 : regidx) (rd : regidx) : SailM ExecutionResult := do
  let rs1_bits ← do (pure (Sail.BitVec.extractLsb (← (rX_bits rs1)) 31 0))
  let rs2_bits ← do (pure (Sail.BitVec.extractLsb (← (rX_bits rs2)) 31 0))
  let rs1_int := (BitVec.toInt rs1_bits)
  let rs2_int := (BitVec.toInt rs2_bits)
  let result32 : (BitVec 32) := (to_bits_truncate (l := 32) (rs1_int *i rs2_int))
  (wX_bits rd (sign_extend (m := 64) result32))
  (pure RETIRE_SUCCESS)

def execute_MUL (rs2 : regidx) (rs1 : regidx) (rd : regidx) (mul_op : mul_op) : SailM ExecutionResult := do
  let rs1_bits ← do (rX_bits rs1)
  let rs2_bits ← do (rX_bits rs2)
  let rs1_int :=
    if (mul_op.signed_rs1 : Bool)
    then (BitVec.toInt rs1_bits)
    else (BitVec.toNatInt rs1_bits)
  let rs2_int :=
    if (mul_op.signed_rs2 : Bool)
    then (BitVec.toInt rs2_bits)
    else (BitVec.toNatInt rs2_bits)
  let result_wide := (to_bits_truncate (l := (2 *i xlen)) (rs1_int *i rs2_int))
  (wX_bits rd
    (if (mul_op.high : Bool)
    then (Sail.BitVec.extractLsb result_wide ((2 *i xlen) -i 1) xlen)
    else (Sail.BitVec.extractLsb result_wide (xlen -i 1) 0)))
  (pure RETIRE_SUCCESS)

def execute_MRET (_ : Unit) : SailM ExecutionResult := do
  if ((bne (← readReg cur_privilege) Machine) : Bool)
  then (pure (Illegal_Instruction ()))
  else
    (do
      if ((not (ext_check_xret_priv Machine)) : Bool)
      then (pure (Ext_XRET_Priv_Failure ()))
      else
        (do
          (set_next_pc
            (← (exception_handler (← readReg cur_privilege) (CTL_MRET ()) (← readReg PC))))
          (pure RETIRE_SUCCESS)))

def execute_LPAD (lpl : (BitVec 20)) : SailM ExecutionResult := do
  if ((← (is_landing_pad_expected ())) : Bool)
  then
    (do
      let unaligned_pc ← do (pure ((Sail.BitVec.extractLsb (← (get_arch_pc ())) 1 0) != 0b00#2))
      let label_mismatch ← do
        (pure (((Sail.BitVec.extractLsb (← (rX (Regno 7))) 31 12) != lpl) && (lpl != (zeros
                (n := 20)))))
      if ((unaligned_pc || label_mismatch) : Bool)
      then
        (pure (Trap
            ((← readReg cur_privilege), (CTL_TRAP (make_landing_pad_exception ())), (← readReg PC))))
      else
        (do
          (reset_elp ())
          (pure RETIRE_SUCCESS)))
  else (pure RETIRE_SUCCESS)

/-- Type quantifiers: width : Nat, k_ex162818_ : Bool, k_ex162817_ : Bool, width ∈ {1, 2, 4, 8} -/
def execute_LOADRES (aq : Bool) (rl : Bool) (rs1 : regidx) (width : Nat) (rd : regidx) : SailM ExecutionResult := do
  (PreSail.assert (width ≤b xlen_bytes) "extensions/A/zalrsc_insts.sail:39.28-39.29" : SailM Unit)
  match (← (vmem_read rs1 (zeros (n := 64)) width (Read Data) aq (aq && rl) true)) with
  | .Ok data =>
    (do
      (wX_bits rd (sign_extend (m := 64) data))
      (pure RETIRE_SUCCESS))
  | .Err e => (pure e)

/-- Type quantifiers: width : Nat, k_ex162822_ : Bool, width ∈ {1, 2, 4, 8} -/
def execute_LOAD (imm : (BitVec 12)) (rs1 : regidx) (rd : regidx) (is_unsigned : Bool) (width : Nat) : SailM ExecutionResult := do
  let offset : xlenbits := (sign_extend (m := 64) imm)
  (PreSail.assert (width ≤b xlen_bytes) "extensions/I/base_insts.sail:287.28-287.29" : SailM Unit)
  match (← (vmem_read rs1 offset width (Read Data) false false false)) with
  | .Ok data =>
    (do
      (wX_bits rd (extend_value is_unsigned data))
      (pure RETIRE_SUCCESS))
  | .Err e => (pure e)

def execute_JALR (imm : (BitVec 12)) (rs1 : regidx) (rd : regidx) : SailM ExecutionResult := do
  (update_elp_state rs1)
  let link_address ← do (get_next_pc ())
  let target ← do (pure ((← (rX_bits rs1)) + (sign_extend (m := 64) imm)))
  match (← (jump_to (BitVec.update target 0 0#1))) with
  | .Retire_Success () =>
    (do
      (wX_bits rd link_address)
      (pure (Retire_Success ())))
  | failure => (pure failure)

def execute_JAL (imm : (BitVec 21)) (rd : regidx) : SailM ExecutionResult := do
  let link_address ← do (get_next_pc ())
  match (← (jump_to ((← readReg PC) + (sign_extend (m := 64) imm)))) with
  | .Retire_Success () =>
    (do
      (wX_bits rd link_address)
      (pure (Retire_Success ())))
  | failure => (pure failure)

def execute_ITYPE (imm : (BitVec 12)) (rs1 : regidx) (rd : regidx) (op : iop) : SailM ExecutionResult := do
  let immext : xlenbits := (sign_extend (m := 64) imm)
  (wX_bits rd
    (← do
      match op with
      | .ADDI => (pure ((← (rX_bits rs1)) + immext))
      | .SLTI =>
        (pure (zero_extend (m := 64) (bool_to_bits (zopz0zI_s (← (rX_bits rs1)) immext))))
      | .SLTIU =>
        (pure (zero_extend (m := 64) (bool_to_bits (zopz0zI_u (← (rX_bits rs1)) immext))))
      | .ANDI => (pure ((← (rX_bits rs1)) &&& immext))
      | .ORI => (pure ((← (rX_bits rs1)) ||| immext))
      | .XORI => (pure ((← (rX_bits rs1)) ^^^ immext))))
  (pure RETIRE_SUCCESS)

def execute_ILLEGAL (s : (BitVec 32)) : ExecutionResult :=
  (Illegal_Instruction ())

def execute_FENCE_TSO (_ : Unit) : SailM ExecutionResult := do
  (sail_barrier Barrier_RISCV_tso)
  (pure RETIRE_SUCCESS)

def execute_FENCE_RESERVED (fm : (BitVec 4)) (pred : (BitVec 4)) (succ : (BitVec 4)) (rs : regidx) (rd : regidx) : ExecutionResult :=
  RETIRE_SUCCESS

def execute_FENCEI_RESERVED (imm : (BitVec 12)) (rs : regidx) (rd : regidx) : ExecutionResult :=
  RETIRE_SUCCESS

def execute_FENCEI (_ : Unit) : ExecutionResult :=
  RETIRE_SUCCESS

def execute_FENCE (pred : (BitVec 4)) (succ : (BitVec 4)) : SailM ExecutionResult := do
  let fiom ← do (is_fiom_active ())
  let pred := (effective_fence_set pred fiom)
  let succ := (effective_fence_set succ fiom)
  match (pred, succ) with
  | (v__750, v__751) =>
    (do
      if ((((Sail.BitVec.extractLsb v__750 1 0) == (0b11#2 : (BitVec 2))) && ((Sail.BitVec.extractLsb
               v__751 1 0) == (0b11#2 : (BitVec 2)))) : Bool)
      then (sail_barrier Barrier_RISCV_rw_rw)
      else
        (do
          if ((((Sail.BitVec.extractLsb v__750 1 0) == (0b10#2 : (BitVec 2))) && ((Sail.BitVec.extractLsb
                   v__751 1 0) == (0b11#2 : (BitVec 2)))) : Bool)
          then (sail_barrier Barrier_RISCV_r_rw)
          else
            (do
              if ((((Sail.BitVec.extractLsb v__750 1 0) == (0b10#2 : (BitVec 2))) && ((Sail.BitVec.extractLsb
                       v__751 1 0) == (0b10#2 : (BitVec 2)))) : Bool)
              then (sail_barrier Barrier_RISCV_r_r)
              else
                (do
                  if ((((Sail.BitVec.extractLsb v__750 1 0) == (0b11#2 : (BitVec 2))) && ((Sail.BitVec.extractLsb
                           v__751 1 0) == (0b01#2 : (BitVec 2)))) : Bool)
                  then (sail_barrier Barrier_RISCV_rw_w)
                  else
                    (do
                      if ((((Sail.BitVec.extractLsb v__750 1 0) == (0b01#2 : (BitVec 2))) && ((Sail.BitVec.extractLsb
                               v__751 1 0) == (0b01#2 : (BitVec 2)))) : Bool)
                      then (sail_barrier Barrier_RISCV_w_w)
                      else
                        (do
                          if ((((Sail.BitVec.extractLsb v__750 1 0) == (0b01#2 : (BitVec 2))) && ((Sail.BitVec.extractLsb
                                   v__751 1 0) == (0b11#2 : (BitVec 2)))) : Bool)
                          then (sail_barrier Barrier_RISCV_w_rw)
                          else
                            (do
                              if ((((Sail.BitVec.extractLsb v__750 1 0) == (0b11#2 : (BitVec 2))) && ((Sail.BitVec.extractLsb
                                       v__751 1 0) == (0b10#2 : (BitVec 2)))) : Bool)
                              then (sail_barrier Barrier_RISCV_rw_r)
                              else
                                (do
                                  if ((((Sail.BitVec.extractLsb v__750 1 0) == (0b10#2 : (BitVec 2))) && ((Sail.BitVec.extractLsb
                                           v__751 1 0) == (0b01#2 : (BitVec 2)))) : Bool)
                                  then (sail_barrier Barrier_RISCV_r_w)
                                  else
                                    (do
                                      if ((((Sail.BitVec.extractLsb v__750 1 0) == (0b01#2 : (BitVec 2))) && ((Sail.BitVec.extractLsb
                                               v__751 1 0) == (0b10#2 : (BitVec 2)))) : Bool)
                                      then (sail_barrier Barrier_RISCV_w_r)
                                      else
                                        (if (((Sail.BitVec.extractLsb v__751 1 0) == (0b00#2 : (BitVec 2))) : Bool)
                                        then (pure ())
                                        else
                                          (if (((Sail.BitVec.extractLsb v__750 1 0) == (0b00#2 : (BitVec 2))) : Bool)
                                          then (pure ())
                                          else
                                            (let _ : Unit := (print "FIXME: unsupported fence")
                                            (pure ())))))))))))))
  (pure RETIRE_SUCCESS)

def execute_ECALL (_ : Unit) : SailM ExecutionResult := do
  let trap ← (( do
    match (← readReg cur_privilege) with
    | .User => (pure (E_U_EnvCall ()))
    | .Supervisor => (pure (E_S_EnvCall ()))
    | .Machine => (pure (E_M_EnvCall ()))
    | .VirtualUser =>
      (internal_error "extensions/I/base_insts.sail" 522 "Hypervisor extension not supported")
    | .VirtualSupervisor =>
      (internal_error "extensions/I/base_insts.sail" 523 "Hypervisor extension not supported") ) :
    SailM ExceptionType )
  let t : sync_exception :=
    { trap := trap
      excinfo := (none : (Option xlenbits))
      ext := none }
  (pure (Trap ((← readReg cur_privilege), (CTL_TRAP t), (← readReg PC))))

def execute_EBREAK (_ : Unit) : SailM ExecutionResult := do
  (pure (Memory_Exception ((Virtaddr (← readReg PC)), (E_Breakpoint ()))))

/-- Type quantifiers: k_ex162867_ : Bool -/
def execute_DIVW (rs2 : regidx) (rs1 : regidx) (rd : regidx) (is_unsigned : Bool) : SailM ExecutionResult := do
  let rs1_bits ← do (pure (Sail.BitVec.extractLsb (← (rX_bits rs1)) 31 0))
  let rs2_bits ← do (pure (Sail.BitVec.extractLsb (← (rX_bits rs2)) 31 0))
  let rs1_int :=
    if (is_unsigned : Bool)
    then (BitVec.toNatInt rs1_bits)
    else (BitVec.toInt rs1_bits)
  let rs2_int :=
    if (is_unsigned : Bool)
    then (BitVec.toNatInt rs2_bits)
    else (BitVec.toInt rs2_bits)
  let quotient :=
    if ((rs2_int == 0) : Bool)
    then (Neg.neg 1)
    else (Int.tdiv rs1_int rs2_int)
  let quotient :=
    if (((not is_unsigned) && (quotient ≥b (2 ^i 31))) : Bool)
    then (Neg.neg (2 ^i 31))
    else quotient
  (wX_bits rd (sign_extend (m := 64) (to_bits_truncate (l := 32) quotient)))
  (pure RETIRE_SUCCESS)

/-- Type quantifiers: k_ex162876_ : Bool -/
def execute_DIV (rs2 : regidx) (rs1 : regidx) (rd : regidx) (is_unsigned : Bool) : SailM ExecutionResult := do
  let rs1_bits ← do (rX_bits rs1)
  let rs2_bits ← do (rX_bits rs2)
  let rs1_int :=
    if (is_unsigned : Bool)
    then (BitVec.toNatInt rs1_bits)
    else (BitVec.toInt rs1_bits)
  let rs2_int :=
    if (is_unsigned : Bool)
    then (BitVec.toNatInt rs2_bits)
    else (BitVec.toInt rs2_bits)
  let quotient :=
    if ((rs2_int == 0) : Bool)
    then (Neg.neg 1)
    else (Int.tdiv rs1_int rs2_int)
  let quotient :=
    if (((not is_unsigned) && (quotient ≥b (2 ^i (xlen -i 1)))) : Bool)
    then (Neg.neg (2 ^i (xlen -i 1)))
    else quotient
  (wX_bits rd (to_bits_truncate (l := 64) quotient))
  (pure RETIRE_SUCCESS)

def execute_C_XOR (rsd : cregidx) (rs2 : cregidx) : SailM ExecutionResult := do
  let rsd := (creg2reg_idx rsd)
  let rs2 := (creg2reg_idx rs2)
  (execute_RTYPE rs2 rsd rsd XOR)

def execute_C_SWSP (uimm : (BitVec 6)) (rs2 : regidx) : SailM ExecutionResult := do
  let imm : (BitVec 12) := (zero_extend (m := 12) (uimm +++ 0b00#2))
  (execute_STORE imm rs2 sp 4)

def execute_C_SW (uimm : (BitVec 5)) (rsc1 : cregidx) (rsc2 : cregidx) : SailM ExecutionResult := do
  let imm : (BitVec 12) := (zero_extend (m := 12) (uimm +++ 0b00#2))
  let rs1 := (creg2reg_idx rsc1)
  let rs2 := (creg2reg_idx rsc2)
  (execute_STORE imm rs2 rs1 4)

def execute_C_SUBW (rsd : cregidx) (rs2 : cregidx) : SailM ExecutionResult := do
  let rsd := (creg2reg_idx rsd)
  let rs2 := (creg2reg_idx rs2)
  (execute_RTYPEW rs2 rsd rsd SUBW)

def execute_C_SUB (rsd : cregidx) (rs2 : cregidx) : SailM ExecutionResult := do
  let rsd := (creg2reg_idx rsd)
  let rs2 := (creg2reg_idx rs2)
  (execute_RTYPE rs2 rsd rsd SUB)

def execute_C_SRLI (shamt : (BitVec 6)) (rsd : cregidx) : SailM ExecutionResult := do
  let rsd := (creg2reg_idx rsd)
  (execute_SHIFTIOP shamt rsd rsd SRLI)

def execute_C_SRAI (shamt : (BitVec 6)) (rsd : cregidx) : SailM ExecutionResult := do
  let rsd := (creg2reg_idx rsd)
  (execute_SHIFTIOP shamt rsd rsd SRAI)

def execute_C_SLLI (shamt : (BitVec 6)) (rsd : regidx) : SailM ExecutionResult := do
  (execute_SHIFTIOP shamt rsd rsd SLLI)

def execute_C_SDSP (uimm : (BitVec 6)) (rs2 : regidx) : SailM ExecutionResult := do
  let imm : (BitVec 12) := (zero_extend (m := 12) (uimm +++ 0b000#3))
  (execute_STORE imm rs2 sp 8)

def execute_C_SD (uimm : (BitVec 5)) (rsc1 : cregidx) (rsc2 : cregidx) : SailM ExecutionResult := do
  let imm : (BitVec 12) := (zero_extend (m := 12) (uimm +++ 0b000#3))
  let rs1 := (creg2reg_idx rsc1)
  let rs2 := (creg2reg_idx rsc2)
  (execute_STORE imm rs2 rs1 8)

def execute_C_OR (rsd : cregidx) (rs2 : cregidx) : SailM ExecutionResult := do
  let rsd := (creg2reg_idx rsd)
  let rs2 := (creg2reg_idx rs2)
  (execute_RTYPE rs2 rsd rsd OR)

def execute_C_NOP (g__117 : (BitVec 6)) : ExecutionResult :=
  RETIRE_SUCCESS

def execute_C_MV (rd : regidx) (rs2 : regidx) : SailM ExecutionResult := do
  (execute_RTYPE rs2 zreg rd ADD)

def execute_C_LWSP (uimm : (BitVec 6)) (rd : regidx) : SailM ExecutionResult := do
  let imm : (BitVec 12) := (zero_extend (m := 12) (uimm +++ 0b00#2))
  (execute_LOAD imm sp rd false 4)

def execute_C_LW (uimm : (BitVec 5)) (rsc : cregidx) (rdc : cregidx) : SailM ExecutionResult := do
  let imm : (BitVec 12) := (zero_extend (m := 12) (uimm +++ 0b00#2))
  let rd := (creg2reg_idx rdc)
  let rs := (creg2reg_idx rsc)
  (execute_LOAD imm rs rd false 4)

def execute_C_LUI (imm : (BitVec 6)) (rd : regidx) : SailM ExecutionResult := do
  let res : (BitVec 20) := (sign_extend (m := 20) imm)
  (execute_UTYPE res rd LUI)

def execute_C_LI (imm : (BitVec 6)) (rd : regidx) : SailM ExecutionResult := do
  let imm : (BitVec 12) := (sign_extend (m := 12) imm)
  (execute_ITYPE imm zreg rd ADDI)

def execute_C_LDSP (uimm : (BitVec 6)) (rd : regidx) : SailM ExecutionResult := do
  let imm : (BitVec 12) := (zero_extend (m := 12) (uimm +++ 0b000#3))
  (execute_LOAD imm sp rd false 8)

def execute_C_LD (uimm : (BitVec 5)) (rsc : cregidx) (rdc : cregidx) : SailM ExecutionResult := do
  let imm : (BitVec 12) := (zero_extend (m := 12) (uimm +++ 0b000#3))
  let rd := (creg2reg_idx rdc)
  let rs := (creg2reg_idx rsc)
  (execute_LOAD imm rs rd false 8)

def execute_C_JR (rs1 : regidx) : SailM ExecutionResult := do
  (execute_JALR (zeros (n := 12)) rs1 zreg)

def execute_C_JALR (rs1 : regidx) : SailM ExecutionResult := do
  (execute_JALR (zeros (n := 12)) rs1 ra)

def execute_C_JAL (imm : (BitVec 11)) : SailM ExecutionResult := do
  (execute_JAL (sign_extend (m := 21) (imm +++ 0#1)) ra)

def execute_C_J (imm : (BitVec 11)) : SailM ExecutionResult := do
  (execute_JAL (sign_extend (m := 21) (imm +++ 0#1)) zreg)

def execute_C_ILLEGAL (s : (BitVec 16)) : ExecutionResult :=
  (Illegal_Instruction ())

def execute_C_EBREAK (_ : Unit) : SailM ExecutionResult := do
  (execute_EBREAK ())

def execute_BTYPE (imm : (BitVec 13)) (rs2 : regidx) (rs1 : regidx) (op : bop) : SailM ExecutionResult := do
  let taken ← (( do
    match op with
    | .BEQ => (pure ((← (rX_bits rs1)) == (← (rX_bits rs2))))
    | .BNE => (pure ((← (rX_bits rs1)) != (← (rX_bits rs2))))
    | .BLT => (pure (zopz0zI_s (← (rX_bits rs1)) (← (rX_bits rs2))))
    | .BGE => (pure (zopz0zKzJ_s (← (rX_bits rs1)) (← (rX_bits rs2))))
    | .BLTU => (pure (zopz0zI_u (← (rX_bits rs1)) (← (rX_bits rs2))))
    | .BGEU => (pure (zopz0zKzJ_u (← (rX_bits rs1)) (← (rX_bits rs2)))) ) : SailM Bool )
  if (taken : Bool)
  then (jump_to ((← readReg PC) + (sign_extend (m := 64) imm)))
  else (pure RETIRE_SUCCESS)

def execute_C_BNEZ (imm : (BitVec 8)) (rs : cregidx) : SailM ExecutionResult := do
  (execute_BTYPE (sign_extend (m := 13) (imm +++ 0#1)) zreg (creg2reg_idx rs) BNE)

def execute_C_BEQZ (imm : (BitVec 8)) (rs : cregidx) : SailM ExecutionResult := do
  (execute_BTYPE (sign_extend (m := 13) (imm +++ 0#1)) zreg (creg2reg_idx rs) BEQ)

def execute_C_ANDI (imm : (BitVec 6)) (rsd : cregidx) : SailM ExecutionResult := do
  let rsd := (creg2reg_idx rsd)
  (execute_ITYPE (sign_extend (m := 12) imm) rsd rsd ANDI)

def execute_C_AND (rsd : cregidx) (rs2 : cregidx) : SailM ExecutionResult := do
  let rsd := (creg2reg_idx rsd)
  let rs2 := (creg2reg_idx rs2)
  (execute_RTYPE rs2 rsd rsd AND)

def execute_C_ADDW (rsd : cregidx) (rs2 : cregidx) : SailM ExecutionResult := do
  let rsd := (creg2reg_idx rsd)
  let rs2 := (creg2reg_idx rs2)
  (execute_RTYPEW rs2 rsd rsd ADDW)

def execute_ADDIW (imm : (BitVec 12)) (rs1 : regidx) (rd : regidx) : SailM ExecutionResult := do
  let result ← do (pure ((← (rX_bits rs1)) + (sign_extend (m := 64) imm)))
  (wX_bits rd (sign_extend (m := 64) (Sail.BitVec.extractLsb result 31 0)))
  (pure RETIRE_SUCCESS)

def execute_C_ADDIW (imm : (BitVec 6)) (rsd : regidx) : SailM ExecutionResult := do
  (execute_ADDIW (sign_extend (m := 12) imm) rsd rsd)

def execute_C_ADDI4SPN (rdc : cregidx) (nzimm : (BitVec 8)) : SailM ExecutionResult := do
  let imm : (BitVec 12) := (0b00#2 +++ (nzimm +++ 0b00#2))
  let rd := (creg2reg_idx rdc)
  (execute_ITYPE imm sp rd ADDI)

def execute_C_ADDI16SP (imm : (BitVec 6)) : SailM ExecutionResult := do
  let imm : (BitVec 12) := (sign_extend (m := 12) (imm +++ 0x0#4))
  (execute_ITYPE imm sp sp ADDI)

def execute_C_ADDI (imm : (BitVec 6)) (rsd : regidx) : SailM ExecutionResult := do
  let imm : (BitVec 12) := (sign_extend (m := 12) imm)
  (execute_ITYPE imm rsd rsd ADDI)

def execute_C_ADD (rsd : regidx) (rs2 : regidx) : SailM ExecutionResult := do
  (execute_RTYPE rs2 rsd rsd ADD)

def execute_CSRReg (csr : (BitVec 12)) (rs1 : regidx) (rd : regidx) (op : csrop) : SailM ExecutionResult := do
  (doCSR csr (← (rX_bits rs1)) rd op ((op == CSRRW) || (bne rs1 zreg)))

def execute_CSRImm (csr : (BitVec 12)) (imm : (BitVec 5)) (rd : regidx) (op : csrop) : SailM ExecutionResult := do
  (doCSR csr (zero_extend (m := 64) imm) rd op ((op == CSRRW) || (imm != (zeros (n := 5)))))

/-- Type quantifiers: width : Nat, k_ex163045_ : Bool, k_ex163044_ : Bool, width ∈
  {1, 2, 4, 8, 16} -/
def execute_AMO (op : amoop) (aq : Bool) (rl : Bool) (rs2 : regidx) (rs1 : regidx) (width : Nat) (rd : regidx) : SailM ExecutionResult := do
  let width := width
  (PreSail.assert (width ≤b (xlen_bytes *i 2)) "extensions/A/zaamo_insts.sail:62.32-62.33" : SailM Unit)
  match (← (ext_data_get_addr rs1 (zeros (n := 64)) (ReadWrite (Data, Data)) width)) with
  | .Ext_DataAddr_Error e => (pure (Ext_DataAddr_Check_Failure e))
  | .Ext_DataAddr_OK vaddr =>
    (do
      if ((not (is_aligned_vaddr vaddr width)) : Bool)
      then (pure (Memory_Exception (vaddr, (E_SAMO_Addr_Align ()))))
      else
        (do
          match (← (translateAddr vaddr (ReadWrite (Data, Data)))) with
          | .Err (e, _) => (pure (Memory_Exception (vaddr, e)))
          | .Ok (addr, _) =>
            (do
              let rs2_val ← (( do
                if ((width ≤b xlen_bytes) : Bool)
                then (pure (trunc (m := (width *i 8)) (← (rX_bits rs2))))
                else (pure (trunc (m := (width *i 8)) (← (rX_pair_bits rs2)))) ) : SailM
                (BitVec (width * 8)) )
              match (← (mem_write_ea addr width (aq && rl) rl true)) with
              | .Err e => (pure (Memory_Exception (vaddr, e)))
              | .Ok _ =>
                (do
                  match (← (mem_read (ReadWrite (Data, Data)) addr width aq (aq && rl) true)) with
                  | .Err e => (pure (Memory_Exception (vaddr, e)))
                  | .Ok loaded =>
                    (do
                      let result : (BitVec (width * 8)) :=
                        match op with
                        | .AMOSWAP => rs2_val
                        | .AMOADD => (rs2_val + loaded)
                        | .AMOXOR => (rs2_val ^^^ loaded)
                        | .AMOAND => (rs2_val &&& loaded)
                        | .AMOOR => (rs2_val ||| loaded)
                        | .AMOMIN =>
                          (if ((zopz0zI_s rs2_val loaded) : Bool)
                          then rs2_val
                          else loaded)
                        | .AMOMAX =>
                          (if ((zopz0zK_s rs2_val loaded) : Bool)
                          then rs2_val
                          else loaded)
                        | .AMOMINU =>
                          (if ((zopz0zI_u rs2_val loaded) : Bool)
                          then rs2_val
                          else loaded)
                        | .AMOMAXU =>
                          (if ((zopz0zK_u rs2_val loaded) : Bool)
                          then rs2_val
                          else loaded)
                        | .AMOCAS => rs2_val
                      if (((op == AMOCAS) && (loaded != (← do
                               if ((width ≤b xlen_bytes) : Bool)
                               then (pure (trunc (m := (8 *i width)) (← (rX_bits rd))))
                               else (pure (trunc (m := (8 *i width)) (← (rX_pair_bits rd))))))) : Bool)
                      then
                        (do
                          if ((width ≤b xlen_bytes) : Bool)
                          then (wX_bits rd (sign_extend (m := 64) loaded))
                          else (wX_pair_bits rd (sign_extend (m := (64 *i 2)) loaded))
                          (pure RETIRE_SUCCESS))
                      else
                        (do
                          match (← (mem_write_value addr width
                              (sign_extend (m := (8 *i width)) result) (aq && rl) rl true)) with
                          | .Ok true =>
                            (do
                              if ((width ≤b xlen_bytes) : Bool)
                              then (wX_bits rd (sign_extend (m := 64) loaded))
                              else (wX_pair_bits rd (sign_extend (m := (64 *i 2)) loaded))
                              (pure RETIRE_SUCCESS))
                          | .Ok false =>
                            (internal_error "extensions/A/zaamo_insts.sail" 114
                              "AMO got false from mem_write_value")
                          | .Err e => (pure (Memory_Exception (vaddr, e)))))))))

def execute (merge_var : instruction) : SailM ExecutionResult := do
  match merge_var with
  | .LPAD lpl => (execute_LPAD lpl)
  | .UTYPE (imm, rd, op) => (execute_UTYPE imm rd op)
  | .JAL (imm, rd) => (execute_JAL imm rd)
  | .BTYPE (imm, rs2, rs1, op) => (execute_BTYPE imm rs2 rs1 op)
  | .ITYPE (imm, rs1, rd, op) => (execute_ITYPE imm rs1 rd op)
  | .SHIFTIOP (shamt, rs1, rd, op) => (execute_SHIFTIOP shamt rs1 rd op)
  | .RTYPE (rs2, rs1, rd, op) => (execute_RTYPE rs2 rs1 rd op)
  | .LOAD (imm, rs1, rd, is_unsigned, width) => (execute_LOAD imm rs1 rd is_unsigned width)
  | .STORE (imm, rs2, rs1, width) => (execute_STORE imm rs2 rs1 width)
  | .ADDIW (imm, rs1, rd) => (execute_ADDIW imm rs1 rd)
  | .RTYPEW (rs2, rs1, rd, op) => (execute_RTYPEW rs2 rs1 rd op)
  | .SHIFTIWOP (shamt, rs1, rd, op) => (execute_SHIFTIWOP shamt rs1 rd op)
  | .FENCE (pred, succ) => (execute_FENCE pred succ)
  | .FENCE_TSO arg0 => (execute_FENCE_TSO arg0)
  | .ECALL arg0 => (execute_ECALL arg0)
  | .MRET arg0 => (execute_MRET arg0)
  | .SRET arg0 => (execute_SRET arg0)
  | .EBREAK arg0 => (execute_EBREAK arg0)
  | .WFI arg0 => (execute_WFI arg0)
  | .SFENCE_VMA (rs1, rs2) => (execute_SFENCE_VMA rs1 rs2)
  | .FENCE_RESERVED (fm, pred, succ, rs, rd) => (pure (execute_FENCE_RESERVED fm pred succ rs rd))
  | .FENCEI_RESERVED (imm, rs, rd) => (pure (execute_FENCEI_RESERVED imm rs rd))
  | .JALR (imm, rs1, rd) => (execute_JALR imm rs1 rd)
  | .AMO (op, aq, rl, rs2, rs1, width, rd) => (execute_AMO op aq rl rs2 rs1 width rd)
  | .LOADRES (aq, rl, rs1, width, rd) => (execute_LOADRES aq rl rs1 width rd)
  | .STORECON (aq, rl, rs2, rs1, width, rd) => (execute_STORECON aq rl rs2 rs1 width rd)
  | .MUL (rs2, rs1, rd, mul_op) => (execute_MUL rs2 rs1 rd mul_op)
  | .DIV (rs2, rs1, rd, is_unsigned) => (execute_DIV rs2 rs1 rd is_unsigned)
  | .REM (rs2, rs1, rd, is_unsigned) => (execute_REM rs2 rs1 rd is_unsigned)
  | .MULW (rs2, rs1, rd) => (execute_MULW rs2 rs1 rd)
  | .DIVW (rs2, rs1, rd, is_unsigned) => (execute_DIVW rs2 rs1 rd is_unsigned)
  | .REMW (rs2, rs1, rd, is_unsigned) => (execute_REMW rs2 rs1 rd is_unsigned)
  | .C_NOP g__117 => (pure (execute_C_NOP g__117))
  | .C_ADDI4SPN (rdc, nzimm) => (execute_C_ADDI4SPN rdc nzimm)
  | .C_LW (uimm, rsc, rdc) => (execute_C_LW uimm rsc rdc)
  | .C_LD (uimm, rsc, rdc) => (execute_C_LD uimm rsc rdc)
  | .C_SW (uimm, rsc1, rsc2) => (execute_C_SW uimm rsc1 rsc2)
  | .C_SD (uimm, rsc1, rsc2) => (execute_C_SD uimm rsc1 rsc2)
  | .C_ADDI (imm, rsd) => (execute_C_ADDI imm rsd)
  | .C_JAL imm => (execute_C_JAL imm)
  | .C_ADDIW (imm, rsd) => (execute_C_ADDIW imm rsd)
  | .C_LI (imm, rd) => (execute_C_LI imm rd)
  | .C_ADDI16SP imm => (execute_C_ADDI16SP imm)
  | .C_LUI (imm, rd) => (execute_C_LUI imm rd)
  | .C_SRLI (shamt, rsd) => (execute_C_SRLI shamt rsd)
  | .C_SRAI (shamt, rsd) => (execute_C_SRAI shamt rsd)
  | .C_ANDI (imm, rsd) => (execute_C_ANDI imm rsd)
  | .C_SUB (rsd, rs2) => (execute_C_SUB rsd rs2)
  | .C_XOR (rsd, rs2) => (execute_C_XOR rsd rs2)
  | .C_OR (rsd, rs2) => (execute_C_OR rsd rs2)
  | .C_AND (rsd, rs2) => (execute_C_AND rsd rs2)
  | .C_SUBW (rsd, rs2) => (execute_C_SUBW rsd rs2)
  | .C_ADDW (rsd, rs2) => (execute_C_ADDW rsd rs2)
  | .C_J imm => (execute_C_J imm)
  | .C_BEQZ (imm, rs) => (execute_C_BEQZ imm rs)
  | .C_BNEZ (imm, rs) => (execute_C_BNEZ imm rs)
  | .C_SLLI (shamt, rsd) => (execute_C_SLLI shamt rsd)
  | .C_LWSP (uimm, rd) => (execute_C_LWSP uimm rd)
  | .C_LDSP (uimm, rd) => (execute_C_LDSP uimm rd)
  | .C_SWSP (uimm, rs2) => (execute_C_SWSP uimm rs2)
  | .C_SDSP (uimm, rs2) => (execute_C_SDSP uimm rs2)
  | .C_JR rs1 => (execute_C_JR rs1)
  | .C_JALR rs1 => (execute_C_JALR rs1)
  | .C_MV (rd, rs2) => (execute_C_MV rd rs2)
  | .C_EBREAK arg0 => (execute_C_EBREAK arg0)
  | .C_ADD (rsd, rs2) => (execute_C_ADD rsd rs2)
  | .CSRReg (csr, rs1, rd, op) => (execute_CSRReg csr rs1 rd op)
  | .CSRImm (csr, imm, rd, op) => (execute_CSRImm csr imm rd op)
  | .FENCEI arg0 => (pure (execute_FENCEI arg0))
  | .ILLEGAL s => (pure (execute_ILLEGAL s))
  | .C_ILLEGAL s => (pure (execute_C_ILLEGAL s))

def assembly_backwards (arg_ : String) : SailM instruction := do
  match arg_ with
  | _ => throw Error.Exit

def assembly_forwards_matches (arg_ : instruction) : Bool :=
  match arg_ with
  | .LPAD lpl => true
  | .UTYPE (imm, rd, op) => true
  | .JAL (imm, rd) => true
  | .JALR (imm, rs1, rd) => true
  | .BTYPE (imm, rs2, rs1, op) => true
  | .ITYPE (imm, rs1, rd, op) => true
  | .SHIFTIOP (shamt, rs1, rd, op) => true
  | .RTYPE (rs2, rs1, rd, op) => true
  | .LOAD (imm, rs1, rd, is_unsigned, width) => true
  | .STORE (imm, rs2, rs1, width) => true
  | .ADDIW (imm, rs1, rd) => true
  | .RTYPEW (rs2, rs1, rd, op) => true
  | .SHIFTIWOP (shamt, rs1, rd, op) => true
  | .FENCE (pred, succ) => true
  | .FENCE_TSO () => true
  | .ECALL () => true
  | .MRET () => true
  | .SRET () => true
  | .EBREAK () => true
  | .WFI () => true
  | .SFENCE_VMA (rs1, rs2) => true
  | .FENCE_RESERVED (fm, pred, succ, rs, rd) =>
    (if ((((fm != 0b0000#4) && (fm != 0b1000#4)) || ((bne rs zreg) || (bne rd zreg))) : Bool)
    then true
    else false)
  | .FENCEI_RESERVED (imm, rs, rd) =>
    (if (((imm != 0b000000000000#12) || ((bne rs zreg) || (bne rd zreg))) : Bool)
    then true
    else false)
  | .AMO (op, aq, rl, rs2, rs1, width, rd) => true
  | .LOADRES (aq, rl, rs1, width, rd) => true
  | .STORECON (aq, rl, rs2, rs1, width, rd) => true
  | .MUL (rs2, rs1, rd, mul_op) => true
  | .DIV (rs2, rs1, rd, is_unsigned) => true
  | .REM (rs2, rs1, rd, is_unsigned) => true
  | .MULW (rs2, rs1, rd) => true
  | .DIVW (rs2, rs1, rd, is_unsigned) => true
  | .REMW (rs2, rs1, rd, is_unsigned) => true
  | .C_NOP 0b000000 => true
  | .C_NOP imm =>
    (if ((imm != (zeros (n := 6))) : Bool)
    then true
    else false)
  | .C_ADDI4SPN (rdc, nzimm) =>
    (if ((nzimm != 0b00000000#8) : Bool)
    then true
    else false)
  | .C_LW (uimm, rsc, rdc) => true
  | .C_LD (uimm, rsc, rdc) => true
  | .C_SW (uimm, rsc1, rsc2) => true
  | .C_SD (uimm, rsc1, rsc2) => true
  | .C_ADDI (imm, rsd) =>
    (if ((bne rsd zreg) : Bool)
    then true
    else false)
  | .C_JAL imm =>
    (if ((xlen == 32) : Bool)
    then true
    else false)
  | .C_ADDIW (imm, rsd) => true
  | .C_LI (imm, rd) => true
  | .C_ADDI16SP imm =>
    (if ((imm != 0b000000#6) : Bool)
    then true
    else false)
  | .C_LUI (imm, rd) =>
    (if (((bne rd sp) && (imm != 0b000000#6)) : Bool)
    then true
    else false)
  | .C_SRLI (shamt, rsd) => true
  | .C_SRAI (shamt, rsd) => true
  | .C_ANDI (imm, rsd) => true
  | .C_SUB (rsd, rs2) => true
  | .C_XOR (rsd, rs2) => true
  | .C_OR (rsd, rs2) => true
  | .C_AND (rsd, rs2) => true
  | .C_SUBW (rsd, rs2) => true
  | .C_ADDW (rsd, rs2) => true
  | .C_J imm => true
  | .C_BEQZ (imm, rs) => true
  | .C_BNEZ (imm, rs) => true
  | .C_SLLI (shamt, rsd) => true
  | .C_LWSP (uimm, rd) =>
    (if ((bne rd zreg) : Bool)
    then true
    else false)
  | .C_LDSP (uimm, rd) =>
    (if (((bne rd zreg) && (xlen == 64)) : Bool)
    then true
    else false)
  | .C_SWSP (uimm, rs2) => true
  | .C_SDSP (uimm, rs2) => true
  | .C_JR rs1 =>
    (if ((bne rs1 zreg) : Bool)
    then true
    else false)
  | .C_JALR rs1 =>
    (if ((bne rs1 zreg) : Bool)
    then true
    else false)
  | .C_MV (rd, rs2) =>
    (if ((bne rs2 zreg) : Bool)
    then true
    else false)
  | .C_EBREAK () => true
  | .C_ADD (rsd, rs2) =>
    (if ((bne rs2 zreg) : Bool)
    then true
    else false)
  | .CSRImm (csr, imm, rd, op) => true
  | .CSRReg (csr, rs1, rd, op) => true
  | .FENCEI () => true
  | .ILLEGAL s => true
  | .C_ILLEGAL s => true

def assembly_backwards_matches (arg_ : String) : SailM Bool := do
  match arg_ with
  | _ => throw Error.Exit

