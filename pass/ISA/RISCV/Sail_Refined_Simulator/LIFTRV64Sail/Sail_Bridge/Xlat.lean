/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# LIFT route 1 on RV64, the bridge: the Sv39 page walk under `Rel`

Sail's Sv39 page walk (`sys/vmem.sail`'s `pt_walk`, generic in the mode's width, here at 39 bits: 9-bit page-number
parts, 8-byte PTEs) equals `Arch_Model`'s (`Arch_Model/Vmem.lean`'s `pt_walk`) under `Rel`, at every level the walk
starts from or reaches (2, 1, 0), when every PTE it reads is 8 bytes in RAM outside the CLINT and the HTIF window
(`WalkOK`, a predicate on `Arch_Model`'s machine alone):
- the pieces: the PTE read (`Rel.read_pte`: `mem_read_priv` at Supervisor), the PTE's validity (`Rel.pte_is_invalid`;
  Svnapot, Svpbmt and Svrsw60t59b are off) and its permission check (`check_PTE_permission_eq`, every access type and
  User or Supervisor privilege);
- `Rel.pt_walk0`, `Rel.pt_walk1`, `Rel.pt_walk2`, one per level (each level's literal arithmetic evaluated, the
  superpage's misalignment test and its page number spelled as `Arch_Model`'s: `mis9_eq`, `ppn9_eq`, ...), and
  `Rel.pt_walk` for every level up to 2.

Not here yet: Sail's TLB (`sys/vmem_tlb.sail`'s `lookup_TLB`, `add_to_TLB`), `translate_TLB_hit`,
`translate_TLB_miss`, `translate` and `translateAddr`'s Sv39 branch (`sys/vmem.sail`) under `Rel`, which with this walk
give `Arch_Model.translateAddr` = Sail's.

Built by lake only: it imports the Sail model.
-/
import LIFTRV64Sail.Sail_Bridge.Sim

set_option linter.unusedSimpArgs false
set_option linter.unusedVariables false
set_option maxHeartbeats 4000000

namespace LIFTRV64Sail.Sail_Bridge

open PreSail LeanRV64IMAC.Functions

variable {a : Arch_Model.Machine} {s : St}

/-- `Arch_Model`'s access type as Sail's. -/
def accToSail : Arch_Model.AccessType → AccessType Unit
  | .Read => .Read Data | .Write => .Write Data | .ReadWrite => .ReadWrite (Data, Data)
  | .InstructionFetch => .InstructionFetch ()

/-- Sail's `bool_bits` read of a bit. -/
theorem bool_bits_bw (b : BitVec 1) : bool_bits_backwards b = (b == 1#1) := by revert b; decide

/-- **Sail's PTE permission check is `Arch_Model`'s**, for every access type, in User and Supervisor mode. -/
theorem check_PTE_permission_eq (ac : Arch_Model.AccessType) (p : LIFTRV.Priv) (hp : p ≠ .machine) (mxr sum : Bool)
    (f : BitVec 8) (e : BitVec 10) (s : St) :
    LeanRV64IMAC.Functions.check_PTE_permission (accToSail ac) (privToSail p) mxr sum f e () s =
      .ok (if Arch_Model.check_PTE_permission ac p mxr sum f then .PTE_Check_Success ()
        else .PTE_Check_Failure ((), ())) s := by
  cases p
  all_goals first | exact absurd rfl hp | skip
  all_goals (cases ac <;> simp only [LeanRV64IMAC.Functions.check_PTE_permission, Arch_Model.check_PTE_permission,
      accToSail, privToSail, bits_to_bool, bool_bits_bw, _get_PTE_Flags_U, Arch_Model._get_PTE_Flags_U,
      _get_PTE_Flags_R, Arch_Model._get_PTE_Flags_R, _get_PTE_Flags_W, Arch_Model._get_PTE_Flags_W, _get_PTE_Flags_X,
      Arch_Model._get_PTE_Flags_X, Sail.BitVec.extractLsb, is_load_store, Arch_Model.is_load_store,
      LeanRV64IMAC.Functions.not, pure, EStateM.pure, bind, EStateM.bind, Bool.and_true, Bool.and_false] <;> split <;> rename_i hc <;>
    simp [hc, EStateM.pure])

theorem Rel.cE_Svrsw (h : Rel a s) : currentlyEnabled .Ext_Svrsw60t59b s = .ok false s := by ce_simp h

/-- **Sail's PTE validity test is `Arch_Model`'s** (Svnapot, Svpbmt and Svrsw60t59b off in both). -/
theorem Rel.pte_is_invalid (h : Rel a s) (f : BitVec 8) (e : BitVec 10) :
    LeanRV64IMAC.Functions.pte_is_invalid f e s = .ok (Arch_Model.pte_is_invalid a f e) s := by
  sail_simp64 [LeanRV64IMAC.Functions.pte_is_invalid, Arch_Model.pte_is_invalid, h.cE_Svnapot, h.cE_Svpbmt,
    h.cE_Svrsw]
  simp [Arch_Model.currentlyEnabled, Arch_Model.hartSupports, zeros, _get_PTE_Flags_V, Arch_Model._get_PTE_Flags_V, _get_PTE_Flags_W,
    Arch_Model._get_PTE_Flags_W, _get_PTE_Flags_R, Arch_Model._get_PTE_Flags_R, _get_PTE_Ext_N, Arch_Model._get_PTE_Ext_N,
    _get_PTE_Ext_PBMT, Arch_Model._get_PTE_Ext_PBMT, _get_PTE_Ext_RSW_60t59b, Arch_Model._get_PTE_Ext_RSW_60t59b,
    _get_PTE_Ext_reserved, Arch_Model._get_PTE_Ext_reserved, Sail.BitVec.extractLsb]


/-- **Sail's PTE read** of 8 bytes in RAM outside the windows: `Arch_Model`'s bytes, the state unchanged. -/
theorem Rel.read_pte (h : Rel a s) (pa : BitVec 64) (hm : MemOK a pa 8) :
    read_pte (.Physaddr pa) 8 s = .ok (.Ok (Arch_Model.readBytes a.mem 8 pa.toNat)) s := by
  have hr := readBytes_eq s a.mem 8 pa.toNat (fun k hk => h.mem _ (hm.ram k hk))
  have hw : LeanRV64IMAC.Functions.within_phys_mem (physaddr.Physaddr pa) 8 s = .ok true s := by
    have := h.within_phys_mem pa 8
    rw [hm.phys] at this
    exact this
  have hr' : readBytes 8 pa.toNat s = .ok (Arch_Model.readBytes a.mem 8 pa.toNat, none) s := hr
  sail_simp64 [LeanRV64IMAC.Functions.read_pte, mem_read_priv, mem_read_priv_meta, checked_mem_read, phys_access_check,
    LeanRV64IMAC.Functions.sys_pmp_count, h.within_mmio_readable, hm.mmio_r, hw, phys_mem_read, read_kind_of_flags,
    LeanRV64IMAC.Functions.read_ram, Sail.ConcurrencyInterfaceV1.sail_mem_read,
    PreSail.ConcurrencyInterfaceV1.sail_mem_read, hr, hr', MemoryOpResult_drop_meta, default_meta, mem_read_callback,
    mem_exception_callback]

/-- `Arch_Model`'s data read in RAM outside the windows: its bytes. -/
theorem arch_mem_read_ram {p : BitVec 64} {n : Nat} (hm : MemOK a p n) :
    Arch_Model.mem_read a .Read p n = .Ok (Arch_Model.readBytes a.mem n p.toNat) := by
  simp only [Arch_Model.mem_read, Arch_Model.checked_mem_read, hm.mmio_r, hm.phys, Arch_Model.phys_mem_read,
    Arch_Model.read_ram, Bool.false_eq_true, ite_false, ite_true]

/-- `Arch_Model`'s walk error as Sail's. -/
def ptwErrToSail : Arch_Model.PTW_Error → PTW_Error
  | .PTW_Invalid_Addr => .PTW_Invalid_Addr () | .PTW_Access => .PTW_Access ()
  | .PTW_Invalid_PTE => .PTW_Invalid_PTE () | .PTW_No_Permission => .PTW_No_Permission ()
  | .PTW_Misaligned => .PTW_Misaligned () | .PTW_PTE_Update => .PTW_PTE_Update ()

/-- `Arch_Model`'s walk result as Sail's (`PTW_Output` at 39 bits). -/
def walkToSail : Arch_Model.Result Arch_Model.PTW_Output Arch_Model.PTW_Error →
    Sail.Result (PTW_Output 39 × Unit) (PTW_Error × Unit)
  | .Ok o => .Ok ({ ppn := o.ppn, pte := o.pte, pteAddr := .Physaddr o.pteAddr, level := o.level, global := o.global }, ())
  | .Err e => .Err (ptwErrToSail e, ())

/-- The PTE address a walk reads at `level` from the table `base`. -/
def pteAddr (vpn : BitVec 27) (base : BitVec 44) (level : Nat) : BitVec 64 :=
  ((base ++ vpn.extractLsb' (level * 9) 9) ++ 0#3).zeroExtend 64

/-- **A walk the bridge covers**: every PTE the Sv39 walk reads is 8 bytes in RAM outside the windows. -/
def WalkOK (a : Arch_Model.Machine) (vpn : BitVec 27) : BitVec 44 → Nat → Prop
  | base, 0 => MemOK a (pteAddr vpn base 0) 8
  | base, l + 1 => MemOK a (pteAddr vpn base (l + 1)) 8 ∧
      let pte := Arch_Model.readBytes a.mem 8 (pteAddr vpn base (l + 1)).toNat
      let pte : BitVec 64 := pte.cast (by decide)
      WalkOK a vpn (Arch_Model.PPN_of_PTE pte) l

/-! ## Sail's literal tests at Sv39, by definition -/

theorem ite_ff {α : Sort _} (x y : α) : (if false = true then x else y) = y := rfl
theorem ite_dec39 {α : Sort _} (x y : α) : (if decide (39 = 32) = true then x else y) = y := rfl
theorem gtb00 : decide ((0 : Nat) > 0) = false := rfl
theorem gtb10 : decide ((1 : Nat) > 0) = true := rfl
theorem gtb20 : decide ((2 : Nat) > 0) = true := rfl
theorem pow23 : ((2 : Int) ^ (3 : Int)).toNat = 8 := rfl
theorem pow23' : ((2 : Int) ^ ((3 : Nat) : Int)).toNat = 8 := rfl


theorem setWidth_zeros {w : Nat} (n : Nat) : BitVec.setWidth n (zeros : BitVec w) = 0#n := by
  simp [zeros]

/-! ## A PTE's fields in Sail's spelling and in `Arch_Model`'s -/

section pte
variable (pte : BitVec (8 * 8)) (h88 : 8 * 8 = 64)
theorem inv_eq (a : Arch_Model.Machine) : Arch_Model.pte_is_invalid a (Mk_PTE_Flags (Sail.BitVec.extractLsb pte 7 0))
    (ext_bits_of_PTE pte) = Arch_Model.pte_is_invalid a (BitVec.extractLsb 7 0 (BitVec.cast h88 pte))
      (Arch_Model.ext_bits_of_PTE (BitVec.cast h88 pte)) := rfl
theorem leaf_eq : pte_is_non_leaf (Mk_PTE_Flags (Sail.BitVec.extractLsb pte 7 0)) =
    Arch_Model.pte_is_non_leaf (BitVec.extractLsb 7 0 (BitVec.cast h88 pte)) := rfl
theorem chk_eq (ac : Arch_Model.AccessType) (p : LIFTRV.Priv) (mxr sum : Bool) :
    Arch_Model.check_PTE_permission ac p mxr sum (Mk_PTE_Flags (Sail.BitVec.extractLsb pte 7 0)) =
      Arch_Model.check_PTE_permission ac p mxr sum (BitVec.extractLsb 7 0 (BitVec.cast h88 pte)) := rfl
theorem glob_eq (g : Bool) : (g || _get_PTE_Flags_G (Mk_PTE_Flags (Sail.BitVec.extractLsb pte 7 0)) == 1#1) =
    (g || Arch_Model._get_PTE_Flags_G (BitVec.extractLsb 7 0 (BitVec.cast h88 pte)) == 1#1) := rfl
theorem pte_eq : BitVec.setWidth 64 pte = BitVec.cast h88 pte := by
  apply BitVec.eq_of_toNat_eq; simp
theorem ppn0_eq : BitVec.setWidth 44 (BitVec.setWidth ((↑(Sail.BitVec.length (PPN_of_PTE pte)) - 1 : Int).toNat - 0 + 1 + 1)
    (PPN_of_PTE pte)) = Arch_Model.PPN_of_PTE (BitVec.cast h88 pte) := by
  apply BitVec.eq_of_toNat_eq
  simp [PPN_of_PTE, Arch_Model.PPN_of_PTE, Sail.BitVec.extractLsb, Sail.BitVec.length, BitVec.toNat_setWidth]
theorem ppnB_eq : BitVec.setWidth 44 (PPN_of_PTE pte) = Arch_Model.PPN_of_PTE (BitVec.cast h88 pte) := by
  apply BitVec.eq_of_toNat_eq
  simp only [PPN_of_PTE]
  rw [ite_eq_right (show ¬ (Sail.BitVec.length pte == 32) = true by simp [Sail.BitVec.length])]
  simp [Arch_Model.PPN_of_PTE, Sail.BitVec.extractLsb, BitVec.toNat_setWidth]
theorem len_ppn : Sail.BitVec.length (PPN_of_PTE pte) = 44 := rfl
theorem ppn_bit (j : Nat) : (PPN_of_PTE pte).getLsbD j = (Arch_Model.PPN_of_PTE (BitVec.cast h88 pte)).getLsbD j := rfl
theorem mis9_eq : (Sail.BitVec.extractLsb (PPN_of_PTE pte) 8 0 != 0#9) =
    (true && BitVec.extractLsb' 0 9 (Arch_Model.PPN_of_PTE (BitVec.cast h88 pte)) != 0#9) := rfl
theorem mis18_eq : (Sail.BitVec.extractLsb (PPN_of_PTE pte) 17 0 != 0#18) =
    (true && BitVec.extractLsb' 0 18 (Arch_Model.PPN_of_PTE (BitVec.cast h88 pte)) != 0#18) := rfl
theorem ppn9_eq (vpn : BitVec 27) :
    BitVec.setWidth 44 (Sail.BitVec.extractLsb (PPN_of_PTE pte) ((↑(Sail.BitVec.length (PPN_of_PTE pte)) - 1 : Int).toNat) 9 +++
      Sail.BitVec.extractLsb vpn 8 0) =
    (if 1 > 0 then Arch_Model.PPN_of_PTE (BitVec.cast h88 pte) >>> 9 <<< 9 |||
      BitVec.zeroExtend 44 vpn &&& 1#44 <<< 9 - 1#44 else Arch_Model.PPN_of_PTE (BitVec.cast h88 pte)) := by
  rw [ite_eq_left (show (1:Nat) > 0 by decide)]
  have hm : (1#44 <<< 9) - 1#44 = BitVec.ofNat 44 (2 ^ 9 - 1) := by decide
  simp only [hm]
  apply BitVec.eq_of_getLsbD_eq
  intro i hi
  simp only [Sail.BitVec.extractLsb, BitVec.getLsbD_setWidth, BitVec.getLsbD_append, BitVec.getLsbD_extractLsb,
    BitVec.getLsbD_or, BitVec.getLsbD_shiftLeft, BitVec.getLsbD_ushiftRight, BitVec.getLsbD_and, BitVec.getLsbD_ofNat,
    Nat.testBit_two_pow_sub_one, len_ppn, ppn_bit pte h88, hi, decide_true, Bool.true_and]
  by_cases h9 : i < 9 <;> simp [h9] <;> (try constructor) <;> (try omega) <;>
    (try (congr 1; omega))
theorem ppn18_eq (vpn : BitVec 27) :
    BitVec.setWidth 44 (Sail.BitVec.extractLsb (PPN_of_PTE pte) ((↑(Sail.BitVec.length (PPN_of_PTE pte)) - 1 : Int).toNat) 18 +++
      Sail.BitVec.extractLsb vpn 17 0) =
    (if 2 > 0 then Arch_Model.PPN_of_PTE (BitVec.cast h88 pte) >>> 18 <<< 18 |||
      BitVec.zeroExtend 44 vpn &&& 1#44 <<< 18 - 1#44 else Arch_Model.PPN_of_PTE (BitVec.cast h88 pte)) := by
  rw [ite_eq_left (show (2:Nat) > 0 by decide)]
  have hm : (1#44 <<< 18) - 1#44 = BitVec.ofNat 44 (2 ^ 18 - 1) := by decide
  simp only [hm]
  apply BitVec.eq_of_getLsbD_eq
  intro i hi
  simp only [Sail.BitVec.extractLsb, BitVec.getLsbD_setWidth, BitVec.getLsbD_append, BitVec.getLsbD_extractLsb,
    BitVec.getLsbD_or, BitVec.getLsbD_shiftLeft, BitVec.getLsbD_ushiftRight, BitVec.getLsbD_and, BitVec.getLsbD_ofNat,
    Nat.testBit_two_pow_sub_one, len_ppn, ppn_bit pte h88, hi, decide_true, Bool.true_and]
  by_cases h9 : i < 18 <;> simp [h9] <;> (try constructor) <;> (try omega) <;>
    (try (congr 1; omega))
end pte

/-! ## The walk, level by level -/

/-- **Sail's walk at level 0 is `Arch_Model`'s.** -/
theorem Rel.pt_walk0 (h : Rel a s) (vpn : BitVec 27) (ac : Arch_Model.AccessType) (p : LIFTRV.Priv)
    (hp : p ≠ .machine) (mxr sum : Bool) (base : BitVec 44) (global : Bool) (hw : WalkOK a vpn base 0) :
    LeanRV64IMAC.Functions.pt_walk 39 vpn (accToSail ac) (privToSail p) mxr sum base 0 global () s =
      .ok (walkToSail (Arch_Model.pt_walk a vpn ac p mxr sum base 0 global)) s := by
  rw [LeanRV64IMAC.Functions.pt_walk, Arch_Model.pt_walk]
  have hr := h.read_pte _ hw
  dsimp only [Nat.reduceBEq, Nat.reduceEqDiff, decide_false, decide_true, ite_ff, ite_dec39, gtb00, pow23, pow23',
    Bool.false_or, Int.reduceAdd, Int.reduceMul, Int.reduceSub, Int.reducePow, Int.reduceToNat, Int.cast_ofNat_Int,
    Int.reduceGT, Nat.reduceMul, Nat.reduceAdd, Nat.reduceSub]
  have e1 : (zero_extend (base +++ (Sail.BitVec.extractLsb vpn 8 0 +++ (zeros : BitVec 3))) : BitVec 64) =
      pteAddr vpn base 0 := by
    simp only [pteAddr, BitVec.append_assoc, BitVec.setWidth_cast]
    rfl
  dev_rw [LeanRV64IMAC.Functions.xlen, Bool.false_or, Nat.reduceBEq, assert_true, e1, hr, h.pte_is_invalid,
    check_PTE_permission_eq _ _ hp]
  have hpa : (((base ++ vpn.extractLsb' (0 * 9) 9) ++ 0#3).zeroExtend 64 : BitVec 64) = pteAddr vpn base 0 := rfl
  simp only [hpa, arch_mem_read_ram (show MemOK a (pteAddr vpn base 0) 8 from hw)]
  generalize Arch_Model.readBytes a.mem 8 (pteAddr vpn base 0).toNat = pte
  simp only [inv_eq pte Arch_Model.pt_walk._proof_1 a, leaf_eq pte Arch_Model.pt_walk._proof_1, chk_eq pte Arch_Model.pt_walk._proof_1, glob_eq pte Arch_Model.pt_walk._proof_1, pte_eq pte Arch_Model.pt_walk._proof_1, ppn0_eq pte Arch_Model.pt_walk._proof_1]
  cases hi : Arch_Model.pte_is_invalid a (BitVec.extractLsb 7 0 (BitVec.cast Arch_Model.pt_walk._proof_1 pte))
      (Arch_Model.ext_bits_of_PTE (BitVec.cast Arch_Model.pt_walk._proof_1 pte)) <;>
    simp only [ite_true, ite_false, Bool.false_eq_true, walkToSail, ptwErrToSail, Bool.false_and]
  cases hl : Arch_Model.pte_is_non_leaf (BitVec.extractLsb 7 0 (BitVec.cast Arch_Model.pt_walk._proof_1 pte)) <;>
    simp only [ite_true, ite_false, Bool.false_eq_true, walkToSail, ptwErrToSail]
  rcases Bool.eq_false_or_eq_true
      (Arch_Model.check_PTE_permission ac p mxr sum (BitVec.extractLsb 7 0 (BitVec.cast Arch_Model.pt_walk._proof_1 pte)))
    with hc | hc <;>
    dev_rw [hc]
  all_goals dev_rw [walkToSail, ptwErrToSail, ext_get_ptw_error, Bool.false_and, Bool.not_true, Bool.not_false,
      gt_iff_lt, Nat.lt_irrefl]
  done


/-- **Sail's walk at level 1 is `Arch_Model`'s** (a superpage leaf, or the walk at level 0). -/
theorem Rel.pt_walk1 (h : Rel a s) (vpn : BitVec 27) (ac : Arch_Model.AccessType) (p : LIFTRV.Priv)
    (hp : p ≠ .machine) (mxr sum : Bool) (base : BitVec 44) (global : Bool) (hw : WalkOK a vpn base 1) :
    LeanRV64IMAC.Functions.pt_walk 39 vpn (accToSail ac) (privToSail p) mxr sum base 1 global () s =
      .ok (walkToSail (Arch_Model.pt_walk a vpn ac p mxr sum base 1 global)) s := by
  rw [LeanRV64IMAC.Functions.pt_walk, Arch_Model.pt_walk]
  have hr := h.read_pte _ hw.1
  have hw2 := hw.2
  dsimp only [Nat.reduceBEq, Nat.reduceEqDiff, decide_false, decide_true, ite_ff, ite_dec39, gtb10, pow23, pow23',
    Bool.false_or, Int.reduceAdd, Int.reduceMul, Int.reduceSub, Int.reducePow, Int.reduceToNat, Int.cast_ofNat_Int,
    Int.reduceGT, Nat.reduceMul, Nat.reduceAdd, Nat.reduceSub] at hw2 ⊢
  have e1 : (zero_extend (base +++ (Sail.BitVec.extractLsb vpn 17 9 +++ (zeros : BitVec 3))) : BitVec 64) =
      pteAddr vpn base 1 := by
    simp only [pteAddr, BitVec.append_assoc, BitVec.setWidth_cast]
    rfl
  dev_rw [LeanRV64IMAC.Functions.xlen, Bool.false_or, Nat.reduceBEq, assert_true, e1, hr, h.pte_is_invalid,
    check_PTE_permission_eq _ _ hp]
  have hpa : (((base ++ vpn.extractLsb' 9 9) ++ 0#3).zeroExtend 64 : BitVec 64) = pteAddr vpn base 1 := rfl
  simp only [hpa, arch_mem_read_ram (show MemOK a (pteAddr vpn base 1) 8 from hw.1)]
  generalize Arch_Model.readBytes a.mem 8 (pteAddr vpn base 1).toNat = pte at hw2 ⊢
  simp only [inv_eq pte Arch_Model.pt_walk._proof_1 a, leaf_eq pte Arch_Model.pt_walk._proof_1,
    chk_eq pte Arch_Model.pt_walk._proof_1, glob_eq pte Arch_Model.pt_walk._proof_1,
    pte_eq pte Arch_Model.pt_walk._proof_1, ppnB_eq pte Arch_Model.pt_walk._proof_1]
  cases hi : Arch_Model.pte_is_invalid a (BitVec.extractLsb 7 0 (BitVec.cast Arch_Model.pt_walk._proof_1 pte))
      (Arch_Model.ext_bits_of_PTE (BitVec.cast Arch_Model.pt_walk._proof_1 pte)) <;>
    simp only [ite_true, ite_false, Bool.false_eq_true, walkToSail, ptwErrToSail, Bool.false_and]
  cases hl : Arch_Model.pte_is_non_leaf (BitVec.extractLsb 7 0 (BitVec.cast Arch_Model.pt_walk._proof_1 pte)) <;>
    simp only [ite_true, ite_false, Bool.false_eq_true, walkToSail, ptwErrToSail]
  · simp only [setWidth_zeros, mis9_eq pte Arch_Model.pt_walk._proof_1, ppn9_eq pte Arch_Model.pt_walk._proof_1]
    rcases Bool.eq_false_or_eq_true
        (true && BitVec.extractLsb' 0 9 (Arch_Model.PPN_of_PTE (BitVec.cast Arch_Model.pt_walk._proof_1 pte)) != 0#9)
      with hm | hm <;> simp only [hm, ite_true, ite_false, Bool.false_eq_true]
    · dev_rw [Sail.SailME.throw, PreSail.PreSailME.throw, MonadExceptOf.throw, throwThe, walkToSail, ptwErrToSail]
    · rcases Bool.eq_false_or_eq_true
          (Arch_Model.check_PTE_permission ac p mxr sum
            (BitVec.extractLsb 7 0 (BitVec.cast Arch_Model.pt_walk._proof_1 pte)))
        with hc | hc <;>
        dev_rw [hc]
      all_goals dev_rw [walkToSail, ptwErrToSail, ext_get_ptw_error, Bool.not_true, Bool.not_false]
  · dev_rw [h.pt_walk0 vpn ac p hp mxr sum _ _ hw2]
    rfl

/-- **Sail's walk at level 2 is `Arch_Model`'s** (a gigapage leaf, or the walk at level 1). -/
theorem Rel.pt_walk2 (h : Rel a s) (vpn : BitVec 27) (ac : Arch_Model.AccessType) (p : LIFTRV.Priv)
    (hp : p ≠ .machine) (mxr sum : Bool) (base : BitVec 44) (global : Bool) (hw : WalkOK a vpn base 2) :
    LeanRV64IMAC.Functions.pt_walk 39 vpn (accToSail ac) (privToSail p) mxr sum base 2 global () s =
      .ok (walkToSail (Arch_Model.pt_walk a vpn ac p mxr sum base 2 global)) s := by
  rw [LeanRV64IMAC.Functions.pt_walk, Arch_Model.pt_walk]
  have hr := h.read_pte _ hw.1
  have hw2 := hw.2
  dsimp only [Nat.reduceBEq, Nat.reduceEqDiff, decide_false, decide_true, ite_ff, ite_dec39, gtb20, pow23, pow23',
    Bool.false_or, Int.reduceAdd, Int.reduceMul, Int.reduceSub, Int.reducePow, Int.reduceToNat, Int.cast_ofNat_Int,
    Int.reduceGT, Nat.reduceMul, Nat.reduceAdd, Nat.reduceSub] at hw2 ⊢
  have e1 : (zero_extend (base +++ (Sail.BitVec.extractLsb vpn 26 18 +++ (zeros : BitVec 3))) : BitVec 64) =
      pteAddr vpn base 2 := by
    simp only [pteAddr, BitVec.append_assoc, BitVec.setWidth_cast]
    rfl
  dev_rw [LeanRV64IMAC.Functions.xlen, Bool.false_or, Nat.reduceBEq, assert_true, e1, hr, h.pte_is_invalid,
    check_PTE_permission_eq _ _ hp]
  have hpa : (((base ++ vpn.extractLsb' 18 9) ++ 0#3).zeroExtend 64 : BitVec 64) = pteAddr vpn base 2 := rfl
  simp only [hpa, arch_mem_read_ram (show MemOK a (pteAddr vpn base 2) 8 from hw.1)]
  generalize Arch_Model.readBytes a.mem 8 (pteAddr vpn base 2).toNat = pte at hw2 ⊢
  simp only [inv_eq pte Arch_Model.pt_walk._proof_1 a, leaf_eq pte Arch_Model.pt_walk._proof_1,
    chk_eq pte Arch_Model.pt_walk._proof_1, glob_eq pte Arch_Model.pt_walk._proof_1,
    pte_eq pte Arch_Model.pt_walk._proof_1, ppnB_eq pte Arch_Model.pt_walk._proof_1]
  cases hi : Arch_Model.pte_is_invalid a (BitVec.extractLsb 7 0 (BitVec.cast Arch_Model.pt_walk._proof_1 pte))
      (Arch_Model.ext_bits_of_PTE (BitVec.cast Arch_Model.pt_walk._proof_1 pte)) <;>
    simp only [ite_true, ite_false, Bool.false_eq_true, walkToSail, ptwErrToSail, Bool.false_and]
  cases hl : Arch_Model.pte_is_non_leaf (BitVec.extractLsb 7 0 (BitVec.cast Arch_Model.pt_walk._proof_1 pte)) <;>
    simp only [ite_true, ite_false, Bool.false_eq_true, walkToSail, ptwErrToSail]
  · simp only [setWidth_zeros, mis18_eq pte Arch_Model.pt_walk._proof_1, ppn18_eq pte Arch_Model.pt_walk._proof_1]
    rcases Bool.eq_false_or_eq_true
        (true && BitVec.extractLsb' 0 18 (Arch_Model.PPN_of_PTE (BitVec.cast Arch_Model.pt_walk._proof_1 pte)) != 0#18)
      with hm | hm <;> simp only [hm, ite_true, ite_false, Bool.false_eq_true]
    · dev_rw [Sail.SailME.throw, PreSail.PreSailME.throw, MonadExceptOf.throw, throwThe, walkToSail, ptwErrToSail]
    · rcases Bool.eq_false_or_eq_true
          (Arch_Model.check_PTE_permission ac p mxr sum
            (BitVec.extractLsb 7 0 (BitVec.cast Arch_Model.pt_walk._proof_1 pte)))
        with hc | hc <;>
        dev_rw [hc]
      all_goals dev_rw [walkToSail, ptwErrToSail, ext_get_ptw_error, Bool.not_true, Bool.not_false]
  · dev_rw [h.pt_walk1 vpn ac p hp mxr sum _ _ hw2]
    rfl

/-- **Sail's Sv39 page walk is `Arch_Model`'s, under `Rel`**, from every level up to 2 (the walk starts at 2), in User
and Supervisor mode, for every access type, when every PTE it reads is in RAM outside the windows (`WalkOK`). -/
theorem Rel.pt_walk (h : Rel a s) (vpn : BitVec 27) (ac : Arch_Model.AccessType) (p : LIFTRV.Priv)
    (hp : p ≠ .machine) (mxr sum : Bool) (base : BitVec 44) (level : Nat) (hl : level ≤ 2) (global : Bool)
    (hw : WalkOK a vpn base level) :
    LeanRV64IMAC.Functions.pt_walk 39 vpn (accToSail ac) (privToSail p) mxr sum base level global () s =
      .ok (walkToSail (Arch_Model.pt_walk a vpn ac p mxr sum base level global)) s := by
  match level, hl with
  | 0, _ => exact h.pt_walk0 vpn ac p hp mxr sum base global hw
  | 1, _ => exact h.pt_walk1 vpn ac p hp mxr sum base global hw
  | 2, _ => exact h.pt_walk2 vpn ac p hp mxr sum base global hw

end LIFTRV64Sail.Sail_Bridge
