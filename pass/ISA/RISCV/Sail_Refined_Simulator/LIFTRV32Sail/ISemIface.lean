/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# LIFT route 1: `RV32_Arch_Model`'s machine as an `ISem` state

`ISem` (`pass/ISA/Shared/LIFT/ISem.lean`) runs a term on any state given by an interface. This
module gives `RV32_Arch_Model`'s machine that interface, so that an `ISem` term can be compared with `RV32_Arch_Model`'s
own `execute`:
- the pc is `PC`, the fall-through pc is Sail's `nextPC`, a pc update is `set_next_pc`;
- registers are `rX_bits` and `wX_bits` (`x0` reads 0 and ignores writes there);
- a memory read is a data read (`mem_read`, `Read`) at the address zero-extended to 34 bits, and a
  write is `mem_write_value`. Both go through `RV32_Arch_Model`'s memory map: RAM, ROM, the CLINT, HTIF, or an
  access fault. Translation is always Bare in this configuration (`translateAddr_eq`);
- CSRs are `read_CSR` and `write_CSR`;
- the privilege is `privLevel_to_bits` (User 0, Supervisor 1, Machine 3), the CSR access check is
  `check_CSR` at the machine's privilege, the return from a trap handler is MRET's `exception_handler …
  CTL_MRET` (milestone M4);
- a trap with cause `e` and value `v` is Sail's `Memory_Exception v e`, which `try_step` handles
  as a trap with cause `e` and `mtval = v` (`toResult`); an illegal instruction is `Illegal_Instruction`,
  a wait `Enter_Wait WAIT_WFI`, a trap with no value (ECALL) Sail's `Trap` from the privilege its cause
  names (`trapPriv`).

It also holds the lemmas about `RV32_Arch_Model`'s own helpers that the reifier rewrites with: each says
that a helper is one of `ISem`'s operators. The lemmas about Sail's operator spellings that do not
depend on RISC-V are in `LIFT/ISemOps.lean`. Since milestone G5a the instruction terms are read off
Sail's own `execute_*` (`Sail_Bridge/ISemSailRead.lean`, with these lemmas and Sail's spellings) into the
generated module `ISemTerms.lean`; `archReify` (below) is the configuration of G1's proof that the
hand-written bodies of M2.1 (`RV32_Arch_Model/Exec_Hand.lean`, the cross-check) are those terms
(`RV32_Arch_Model/Exec.lean`), and its simp set is the base of the reading's.
-/
import LIFT.ISemOps
import LIFT.ISemReify
import LIFTRV.ISem
import LIFTRV32Sail.RV32_Arch_Model.Exec_Hand

namespace LIFTRV32Sail.ISem

open LIFT.ISem LIFTRV32Sail.RV32_Arch_Model LIFTRV

/-- `RV32_Arch_Model`'s machine, seen through `ISem`'s interface. -/
def archIface : Iface isemSig ExceptionType Machine where
  pc m := m.pc
  npc m := m.nextPC
  setPc := set_next_pc
  rdReg := rX_bits
  wrReg := wX_bits
  rdMem m n a := match mem_read m .Read (a.setWidth 34) n with
    | .Ok v => .ok v
    | .Err e => .error e
  wrMem m n a v := match mem_write_value m (a.setWidth 34) n v with
    | (.Ok _, m') => (none, m')
    | (.Err e, m') => (some e, m')
  rdCsr := read_CSR
  wrCsr m c v := (write_CSR m c v).2
  priv m := (privLevel_to_bits m.priv).setWidth 32
  csrOK m c w := check_CSR m c m.priv w
  xret m := exception_handler m m.priv .CTL_MRET m.pc

/-- The privilege an environment call's cause names: the privilege ECALL traps from (the only trap
with no value here). -/
def trapPriv : ExceptionType → Priv
  | .E_U_EnvCall => .user
  | .E_S_EnvCall => .supervisor
  | _ => .machine

/-- An `ISem` outcome as Sail's `ExecutionResult`: retiring is `Retire_Success`; a trap with cause
`e` and value `v` is `Memory_Exception v e`; an illegal instruction is `Illegal_Instruction`; a wait is
`Enter_Wait WAIT_WFI`; a trap with cause `e` and no value at `pc` is `Trap` from `trapPriv e`, with no
`excinfo`. -/
def toResult : Outcome ExceptionType 32 → ExecutionResult
  | .retire => .Retire_Success
  | .trap e v => .Memory_Exception v e
  | .illegal => .Illegal_Instruction
  | .wait => .Enter_Wait .WAIT_WFI
  | .trapAt e pc => .Trap (trapPriv e) (.CTL_TRAP { trap := e, excinfo := none }) pc

/-- An `ISem` term run on `RV32_Arch_Model`'s machine, in the form of `RV32_Arch_Model.execute`'s result. -/
def archRun {Γ : List Ty} (t : Stmt isemSig ExceptionType Γ) (env : Env Γ) (m : Machine) :
    ExecutionResult × Machine :=
  let r := t.run archIface env m
  (toResult r.1, r.2)

/-! ## `RV32_Arch_Model`'s helpers as `ISem` operators -/

/-- Translation is Bare in this configuration: the physical address is the virtual one,
zero-extended. -/
theorem translateAddr_eq (m : Machine) (v : BitVec 32) (ac : AccessType) :
    translateAddr m v ac = .Ok (v.setWidth 34) := by
  unfold translateAddr; split <;> rfl

/-- Sail's `BitVec.access`: one bit, as a one-bit vector. -/
theorem access_eq {w : Nat} (x : BitVec w) (i : Nat) : access x i = BitVec.ofBool (x.getLsbD i) := by
  unfold access; rw [getElem!_eq_getLsbD']

/-- Sail's `bool_to_bits` is `BitVec.ofBool`. -/
theorem bool_to_bits_eq (b : Bool) : bool_to_bits b = BitVec.ofBool b := by
  cases b <;> rfl

/-- Sail's `shift_right_arith` is `sshiftRight`. -/
theorem shift_right_arith_eq {n : Nat} (x : BitVec n) (s : Nat) : shift_right_arith x s = x.sshiftRight s :=
  sail_shift_right_arith x s

/-- Sail's unsigned division (`execute_DIV` with `is_unsigned`): by zero, all ones; otherwise
`udiv`. -/
theorem sail_divu {w : Nat} (a b : BitVec w) :
    BitVec.ofInt w (if ((b.toNat : Int) == 0) = true then -1 else Int.tdiv (a.toNat : Int) (b.toNat : Int)) =
      if (b == 0#w) = true then BitVec.allOnes w else a / b := by
  by_cases hb : b = 0#w
  · subst hb
    simp only [BitVec.toNat_ofNat, Nat.zero_mod, Int.natCast_zero, beq_self_eq_true, ite_true]
    exact LIFT.ISem.ofInt_neg_one w
  · have h1 : ((b.toNat : Int) == 0) = false := by
      simp only [beq_eq_false_iff_ne, ne_eq]; intro h; apply hb; apply BitVec.eq_of_toNat_eq; simp; omega
    have h2 : (b == 0#w) = false := by simpa using hb
    simp only [h1, h2, Bool.false_eq_true, ite_false]
    rw [← Int.ofNat_tdiv, BitVec.ofInt_natCast]
    apply BitVec.eq_of_toNat_eq; simp only [BitVec.toNat_ofNat, BitVec.toNat_udiv]
    exact Nat.mod_eq_of_lt (Nat.lt_of_le_of_lt (Nat.div_le_self _ _) a.isLt)

/-- Sail's unsigned remainder: by zero, the dividend; otherwise `umod` (which gives the dividend
by zero too). -/
theorem sail_remu {w : Nat} (a b : BitVec w) :
    BitVec.ofInt w (if ((b.toNat : Int) == 0) = true then (a.toNat : Int) else Int.tmod (a.toNat : Int) (b.toNat : Int)) =
      a % b := by
  have : (if ((b.toNat : Int) == 0) = true then (a.toNat : Int) else Int.tmod (a.toNat : Int) (b.toNat : Int)) =
      Int.tmod (a.toNat : Int) (b.toNat : Int) := by
    split
    · rename_i h; simp only [beq_iff_eq] at h; rw [h, Int.tmod_zero]
    · rfl
  rw [this, ← Int.ofNat_tmod, BitVec.ofInt_natCast]
  apply BitVec.eq_of_toNat_eq; simp only [BitVec.toNat_ofNat, BitVec.toNat_umod]
  exact Nat.mod_eq_of_lt (Nat.lt_of_le_of_lt (Nat.mod_le _ _) a.isLt)

/-- Sail's signed remainder: `srem` (by zero, the dividend). -/
theorem sail_rem {w : Nat} (a b : BitVec w) :
    BitVec.ofInt w (if (b.toInt == 0) = true then a.toInt else a.toInt.tmod b.toInt) = a.srem b := by
  have : (if (b.toInt == 0) = true then a.toInt else a.toInt.tmod b.toInt) = a.toInt.tmod b.toInt := by
    split
    · rename_i h; simp only [beq_iff_eq] at h; rw [h, Int.tmod_zero]
    · rfl
  rw [this, ← BitVec.toInt_srem, BitVec.ofInt_toInt]

/-- Sail's signed division on RV32: by zero, all ones; the overflow `-2^31 / -1` gives `-2^31`
(Sail clamps the quotient `2^31`); otherwise `sdiv`, which gives the same in every case but the
division by zero. -/
theorem sail_div32 (a b : BitVec 32) :
    BitVec.ofInt 32 (if decide ((if (b.toInt == 0) = true then -1 else a.toInt.tdiv b.toInt) ≥ 2147483648) = true
      then -2147483648 else if (b.toInt == 0) = true then -1 else a.toInt.tdiv b.toInt) =
      if (b == 0#32) = true then BitVec.allOnes 32 else a.sdiv b := by
  by_cases hb : b = 0#32
  · subst hb
    have h0 : (0#32 : BitVec 32).toInt = 0 := rfl
    simp only [h0, beq_self_eq_true, ite_true]
    decide
  · have h1 : (b.toInt == 0) = false := by
      simp only [beq_eq_false_iff_ne, ne_eq]; intro h; apply hb; apply BitVec.eq_of_toInt_eq; rw [h]; rfl
    have h2 : (b == 0#32) = false := by simpa using hb
    simp only [h1, h2, Bool.false_eq_true, ite_false]
    apply BitVec.eq_of_toInt_eq
    rw [BitVec.toInt_sdiv]
    have hab := Int.natAbs_tdiv_le_natAbs a.toInt b.toInt
    have h3 := BitVec.le_toInt a
    have h4 := @BitVec.toInt_lt 32 a
    split
    · rename_i hge
      have hge' : a.toInt.tdiv b.toInt ≥ 2147483648 := of_decide_eq_true hge
      have : a.toInt.tdiv b.toInt = 2147483648 := by simp at h3 h4; omega
      rw [this]; decide
    · rename_i hlt
      have hlt' : ¬ a.toInt.tdiv b.toInt ≥ 2147483648 := fun h => hlt (decide_eq_true h)
      rw [BitVec.toInt_ofInt]

/-- The CSR instructions compare their operation with CSRRW (Sail's `doCSR`). -/
theorem csrop_CSRRW_beq : (csrop.CSRRW == csrop.CSRRW) = true := rfl
theorem csrop_CSRRS_beq : (csrop.CSRRS == csrop.CSRRW) = false := rfl
theorem csrop_CSRRC_beq : (csrop.CSRRC == csrop.CSRRW) = false := rfl

/-- MRET compares the privilege with Machine; on a known privilege the comparison is a constant. -/
theorem priv_user_beq_machine : (Priv.user == Priv.machine) = false := rfl
theorem priv_supervisor_beq_machine : (Priv.supervisor == Priv.machine) = false := rfl
theorem priv_machine_beq_machine : (Priv.machine == Priv.machine) = true := rfl

/-- WFI's `mstatus.TW` (bit 21) is a bit of the low word of `mstatus`, the CSR read `read_CSR m 0x300`. -/
theorem get_Mstatus_TW_eq (m : Machine) :
    _get_Mstatus_TW m.csr.mstatus = (read_CSR m 0x300#12).extractLsb' 21 1 := by
  apply BitVec.eq_of_getLsbD_eq
  intro i hi
  have : i = 0 := by omega
  subst this
  simp [_get_Mstatus_TW, read_CSR]

/-! ## The reifier's configuration for `RV32_Arch_Model` -/

/-- What `isem_reify` needs to know about `RV32_Arch_Model`'s hand-written bodies (`LIFT/ISemReify.lean`): its
widths, causes, interface and run function; the helpers to unfold and the lemmas to rewrite with; and the
names of its register and pc writes and of its memory calls. Since milestone G5a it is the configuration of
the cross-check (`isem_prove archReify`, `RV32_Arch_Model/Exec.lean`), and its simp set is the base of the reading
of Sail's `execute` (`Sail_Bridge/ISemSailReify.lean`, `ISemSailReadCfg.lean`). -/
def archReify : LIFT.ISemReify.Config where
  sig := ``LIFTRV.isemSig
  cause := ``ExceptionType
  instr := ``Instr
  iface := ``archIface
  run := ``archRun
  simp := #[
    -- `RV32_Arch_Model`'s hand-written instructions and the helpers they call
    ``execute_hand, ``execute_UTYPE, ``execute_JAL, ``execute_JALR, ``execute_BTYPE, ``execute_ITYPE,
    ``execute_SHIFTIOP, ``execute_RTYPE, ``execute_LOAD, ``execute_STORE, ``execute_FENCE, ``execute_MUL,
    ``execute_DIV, ``execute_REM, ``RETIRE_SUCCESS, ``jump_to, ``currentlyEnabled, ``hartSupports,
    -- the CSR and system instructions (milestone M4)
    ``execute_FENCE_TSO, ``execute_FENCE_RESERVED, ``execute_FENCEI_RESERVED, ``execute_FENCEI, ``execute_ECALL,
    ``execute_MRET, ``execute_SRET, ``execute_EBREAK, ``execute_WFI, ``doCSR, ``execute_CSRReg, ``execute_CSRImm,
    ``csrop_CSRRW_beq, ``csrop_CSRRS_beq, ``csrop_CSRRC_beq, ``get_Mstatus_TW_eq, ``priv_user_beq_machine,
    ``priv_supervisor_beq_machine, ``priv_machine_beq_machine,
    ``_get_Misa_C, ``extend_value, ``shift_bits_right_arith, ``to_bits_truncate, ``vmem_read, ``vmem_write,
    ``vmem_write_addr, ``ext_data_get_addr, ``check_misaligned, ``is_aligned_vaddr,
    ``plat_enable_misaligned_access, ``updateSubrange, ``BitVec.zeroExtend, ``BitVec.extractLsb, ``bne,
    -- `RV32_Arch_Model`'s helpers as `ISem` operators (this module)
    ``translateAddr_eq, ``access_eq, ``bool_to_bits_eq, ``shift_right_arith_eq, ``sail_divu, ``sail_remu,
    ``sail_rem, ``sail_div32,
    -- Sail's spellings as `ISem` operators (`LIFT/ISemOps.lean`)
    ``LIFT.ISem.ofBool_beq_one, ``LIFT.ISem.extractLsb'_beq_one, ``LIFT.ISem.decide_toInt_lt,
    ``LIFT.ISem.decide_toInt_ge, ``LIFT.ISem.decide_toNat_lt, ``LIFT.ISem.decide_toNat_ge,
    ``LIFT.ISem.toNat_mod_beq_zero, ``LIFT.ISem.ofInt_mul_toInt_lo, ``LIFT.ISem.ofInt_mul_toInt_hi,
    ``LIFT.ISem.ofInt_mul_toInt_toNat_hi, ``LIFT.ISem.ofInt_mul_toNat_hi,
    -- Booleans
    ``Bool.false_eq_true, ``Bool.true_and, ``Bool.and_true, ``Bool.false_and, ``Bool.and_false,
    ``Bool.not_true, ``Bool.not_false, ``Bool.or_false, ``Bool.false_or, ``Bool.true_or, ``Bool.or_true,
    ``Bool.not_not, ``Bool.true_eq_false, ``BitVec.or_zero, ``Nat.mod_one, ``eq_self_iff_true, ``ite_true, ``ite_false]
  proofSimp := #[``archIface, ``toResult, ``read_CSR, ``trapPriv, ``privLevel_to_bits]
  regRead := ``rX_bits
  regWrite := ``wX_bits
  pcWrite := ``set_next_pc
  -- misa (the jumps' C), then mstatus (WFI's TW); misa first, so the 46 old terms read it as before
  csrs := #[0x301, 0x300]
  memRead := ``mem_read
  memReadArgs := (0, 2, 3)
  memWrite := ``mem_write_value
  memWriteArgs := (0, 1, 2, 3)
  resultOk := ``Result.Ok
  retire := ``ExecutionResult.Retire_Success
  trap := ``ExecutionResult.Memory_Exception
  -- the system part (milestone M4)
  privRead := ``LIFTRV.State.priv
  privCases := #[(``LIFTRV.Priv.user, 0), (``LIFTRV.Priv.supervisor, 1), (``LIFTRV.Priv.machine, 3)]
  csrCheck := ``check_CSR
  csrRead := ``read_CSR
  csrReadArgs := (0, 1)
  csrWrite := ``write_CSR
  csrWriteArgs := (0, 1, 2)
  xretCall := ``exception_handler
  xretState := 0
  toResult := ``toResult

end LIFTRV32Sail.ISem
