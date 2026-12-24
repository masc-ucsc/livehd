/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# LIFT route 1, the bridge through `ISem` (milestone G2): the reifier's configuration for Sail

G1's reifier proves each `ISem` term equal to `RV32_Arch_Model.execute` (`LIFTRV32Sail/ISemTerms.lean`). The
bridge tactic `isem_bridge` (`pass/ISA/Shared/LIFT/ISemBridge.lean`) proves the same terms equal to
Sail's own `execute`, run on Sail's state through `sailIface` (`ISemSail.lean`). This module gives it
what it needs about Sail (`sailBridge`):
- **Sail's monad, by rewriting.** A `bind` applied to a state is a `match` on the first action's
  result (`sail_bind_apply`), `pure` is `ok`, `assert true` is `pure ()`. These are proved once; the
  generated proofs rewrite with them and never unfold `bind` or `EStateM.bind` (the kernel then
  checks rewrites and computes no hash-map operation, `Reset.lean`'s lesson).
- **Sail's actions under `Rel`**, each as its value and its state: `rX_bits` (`Rel.rX_bits`), the pc
  and `nextPC` reads, `update_elp_state` (Zicfilp is off), `jump_to` on an even target
  (`Rel.jump_to`), `is_fiom_active`, and `vmem_read`/`vmem_write` on an access `MemOK` accepts
  (`Rel.vmem_read`, `Rel.vmem_write`); and `sailIface`'s reads under `Rel` (`ISemSail.lean`). Their
  first explicit arguments are hypotheses: the tactic applies them to the goal's `Rel a s` and side
  condition.
- **Sail's spellings**, where they differ from `RV32_Arch_Model`'s: its shifts, its arithmetic shift right (a
  sign extension and an extract on `Int` widths, `sail_shift_right_arith32`), its integer power
  (`^i`), its unsigned compares (`toNatInt`), `to_bits_truncate` (`to_bits_truncate_eq`).
- `RV32_Arch_Model`'s own simp set (`archReify.simp`), so that both sides end in the form G1's proofs end in.

Built by lake only: it imports the Sail model.
-/
import LIFT.ISemBridge
import LIFTRV32Sail.Sail_Bridge.ISemSail

set_option linter.unusedSimpArgs false

namespace LIFTRV32Sail.Sail_Bridge

open PreSail LeanRV32IMC.Functions
open LIFT.ISem
open LIFTRV32Sail.ISem (toResult archReify)

/-! ## Sail's monad, by rewriting -/

/-- A `bind` applied to a state is a `match` on the first action's result. Proved once; the
proofs below rewrite with it and never unfold the monad. -/
theorem sail_bind_apply {α β : Type} (x : SailM α) (f : α → SailM β) (s : St) :
    (x >>= f) s = match x s with
      | .ok a s' => f a s'
      | .error e s' => .error e s' := by
  show EStateM.bind x f s = _
  cases h : x s <;> simp only [EStateM.bind, h]

theorem sail_pure_apply {α : Type} (a : α) (s : St) : (pure a : SailM α) s = .ok a s := rfl

theorem assert_true (m : String) : (PreSail.assert true m : SailM Unit) = pure () := rfl

/-! ## Sail's spellings -/

/-- Sail's power on integers (`^i`) takes the exponent's `toNat`. -/
theorem sail_int_pow (x n : Int) : x ^ n = x ^ n.toNat := rfl

/-- Sail's arithmetic shift right (its prelude's `shift_right_arith`, at 32 bits) is `sshiftRight`. -/
theorem sail_shift_right_arith32 (x : BitVec 32) (k : Nat) :
    LeanRV32IMC.Functions.shift_right_arith x k = x.sshiftRight k := by
  have h1 : (((32 : Nat) : Int) + (k : Int)).toNat = 32 + k := by omega
  have h2 : (((32 : Nat) : Int) - 1 + (k : Int)).toNat = 32 - 1 + k := by omega
  simp only [LeanRV32IMC.Functions.shift_right_arith, Sail.BitVec.length, sign_extend, Sail.BitVec.signExtend,
    Sail.BitVec.extractLsb, h1, h2]
  exact LIFT.ISem.sail_shift_right_arith x k

/-- Sail's `shift_bits_right_arith` at 32 bits is `sshiftRight` by the amount's value. -/
theorem sail_shift_bits_right_arith32 {m : Nat} (x : BitVec 32) (sh : BitVec m) :
    LeanRV32IMC.Functions.shift_bits_right_arith x sh = x.sshiftRight sh.toNat := by
  simp only [LeanRV32IMC.Functions.shift_bits_right_arith, Sail.BitVec.toNatInt, Int.ofNat_eq_natCast, Int.toNat_natCast]
  exact sail_shift_right_arith32 x sh.toNat

/-- Bit 0 of a word with bit 0 cleared (JALR's target) is 0. -/
theorem and_mask_bit0 (t : BitVec 32) : (t &&& 4294967294#32)[0] = false := by
  simp

/-! ## Sail's actions under `Rel`, as values and states -/

variable {a : RV32_Arch_Model.Machine} {s : St}

theorem Rel.readReg_PC (h : Rel a s) : (Sail.readReg Register.PC : SailM (BitVec 32)) s = .ok a.pc s :=
  h.readReg .PC a.pc rfl

theorem Rel.get_arch_pc (h : Rel a s) : LeanRV32IMC.Functions.get_arch_pc () s = .ok a.pc s := h.readReg .PC a.pc rfl

theorem Rel.get_next_pc (h : Rel a s) : LeanRV32IMC.Functions.get_next_pc () s = .ok a.nextPC s := h.readReg .nextPC a.nextPC rfl

/-- Zicfilp is off (`Rel.cE_Zicfilp`): JALR's landing-pad update does nothing. -/
theorem Rel.update_elp_state (h : Rel a s) (r : regidx) : LeanRV32IMC.Functions.update_elp_state r s = .ok () s := by
  unfold LeanRV32IMC.Functions.update_elp_state
  rw [sail_bind_apply, h.cE_Zicfilp]
  rfl

/-- A load accepted by `MemOK` (`Rel.vmem_read`). -/
theorem Rel.vmem_read_ok {rs : BitVec 5} {off : BitVec 32} {w : Nat} (h : Rel a s)
    (hm : MemOK a (RV32_Arch_Model.rX_bits a rs + off) w) :
    LeanRV32IMC.Functions.vmem_read (regidx.Regidx rs) off w (AccessType.Read Data) false false false s =
      EStateM.Result.ok (Sail.Result.Ok (RV32_Arch_Model.readBytes a.mem w (RV32_Arch_Model.rX_bits a rs + off).toNat)) s :=
  h.vmem_read rs off _ rfl w hm.width hm.aligned hm.mmio_r hm.ram

/-- A store accepted by `MemOK` (`Rel.vmem_write`). -/
theorem Rel.vmem_write_ok {rs : BitVec 5} {off : BitVec 32} {w : Nat} (h : Rel a s)
    (hm : MemOK a (RV32_Arch_Model.rX_bits a rs + off) w) (data : BitVec (8 * w)) :
    LeanRV32IMC.Functions.vmem_write (regidx.Regidx rs) off w data (AccessType.Write Data) false false false s =
      EStateM.Result.ok (Sail.Result.Ok true)
        (sailWrite s (RV32_Arch_Model.rX_bits a rs + off).toNat w (fun i => data.extractLsb' (8 * i) 8)) :=
  h.vmem_write rs off _ rfl w hm.width hm.aligned hm.mmio_w hm.ram data

/-- An access `MemOK` accepts is aligned, in the form the terms test it (`ISemOps.toNat_mod_beq_zero`):
the branch to the misaligned trap is not taken. -/
theorem MemOK.urem_beq {v : BitVec 32} {w : Nat} (hm : MemOK a v w) : (v % BitVec.ofNat 32 w == 0#32) = true := by
  have hw : w < 2 ^ 32 := by rcases hm.width with rfl | rfl | rfl <;> decide
  rw [← LIFT.ISem.toNat_mod_beq_zero v w hw, hm.aligned]
  rfl

/-! ## The reifier's configuration for Sail -/

/-- What the bridge proof (`isem_bridge`, `LIFT/ISemBridge.lean`) needs to know about Sail: the
interface and run function (`sailIface`, `sailRun`); `RV32_Arch_Model`'s simp set (both sides then end in the
form G1's proofs end in) with Sail's instructions, Sail's spellings and the monad's rewriting
lemmas; the side condition to unfold (`ExecSide`); and the lemmas that, under `Rel` and the side
condition, give each Sail action's value and state. -/
def sailBridge : LIFT.ISemReify.BridgeConfig where
  sig := ``LIFTRV.isemSig
  cause := ``LIFTRV32Sail.RV32_Arch_Model.ExceptionType
  instr := ``LIFTRV32Sail.RV32_Arch_Model.Instr
  iface := ``sailIface
  run := ``sailRun
  simp := archReify.simp ++ #[
    -- Sail's instructions and the helpers they call
    ``Instr.toSail, ``uopToSail, ``bopToSail, ``iopToSail, ``sopToSail, ``ropToSail, ``mulopToSail,
    ``LeanRV32IMC.Functions.execute, ``execute_UTYPE, ``execute_JAL, ``execute_JALR, ``execute_BTYPE,
    ``execute_ITYPE, ``execute_SHIFTIOP, ``execute_RTYPE, ``execute_LOAD, ``execute_STORE, ``execute_FENCE,
    ``execute_MUL, ``execute_DIV, ``execute_REM, ``LeanRV32IMC.Functions.RETIRE_SUCCESS,
    ``LeanRV32IMC.Functions.extend_value, ``effective_fence_set,
    ``Sail.ConcurrencyInterfaceV1.sail_barrier, ``PreSail.ConcurrencyInterfaceV1.sail_barrier,
    -- the monad, by rewriting
    ``sail_bind_apply, ``sail_pure_apply, ``assert_true, ``wX_bits_eq,
    -- Sail's spellings
    ``sign_extend, ``zero_extend, ``Sail.BitVec.signExtend, ``Sail.BitVec.zeroExtend, ``Sail.BitVec.extractLsb,
    ``zopz0zI_s, ``zopz0zKzJ_s, ``zopz0zI_u_eq, ``zopz0zKzJ_u_eq, ``LIFTRV32Sail.Sail_Bridge.bool_to_bits_eq,
    ``Sail.shift_bits_left, ``Sail.shift_bits_right, ``sail_shift_bits_right_arith32, ``to_bits_truncate_eq,
    ``Sail.BitVec.toNatInt, ``Int.ofNat_eq_natCast, ``LeanRV32IMC.Functions.not, ``sail_int_pow, ``decide_true,
    ``update0_eq, ``and_mask_bit0,
    ``LeanRV32IMC.Functions.log2_xlen, ``LeanRV32IMC.Functions.xlen, ``LeanRV32IMC.Functions.xlen_bytes]
  proofSimp := #[``toResult, ``resToSail, ``excToSail, ``sailIface_setPc, ``sailIface_wrReg]
  -- what a reading of terms would use (`isem_reify`); the bridge only proves
  regRead := ``rX_bits
  regWrite := ``wX_bits
  pcWrite := ``set_next_pc
  csrs := #[0x301]
  memRead := ``LeanRV32IMC.Functions.mem_read
  memReadArgs := (6, 1, 2)
  memWrite := ``LeanRV32IMC.Functions.mem_write_value
  memWriteArgs := (6, 0, 1, 2)
  resultOk := ``EStateM.Result.ok
  retire := ``ExecutionResult.Retire_Success
  trap := ``ExecutionResult.Memory_Exception
  hypUnfold := #[``ExecSide]
  hypLemmas := #[``Rel.rX_bits, ``Rel.readReg_PC, ``Rel.get_arch_pc, ``Rel.get_next_pc, ``Rel.update_elp_state,
    ``Rel.jump_to, ``Rel.is_fiom_active, ``Rel.vmem_read_ok, ``Rel.vmem_write_ok, ``Rel.sail_pc,
    ``Rel.sail_npc, ``Rel.sail_rdReg, ``Rel.sail_rdCsr_misa, ``Rel.sail_rdMem, ``Rel.sail_wrMem,
    ``MemOK.urem_beq]

end LIFTRV32Sail.Sail_Bridge
