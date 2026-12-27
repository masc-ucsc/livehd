/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# LIFT route 1 on RV64, the bridge: Sv39 translation under `Rel`

Sail's `translateAddr` (`sys/vmem.sail`) equals `RV64_Arch_Model`'s (`RV64_Arch_Model/Vmem.lean`) under `Rel`, in every translation
mode the state holds (Bare or Sv39), for every access type: the result, as Sail's (`xaToSail`), and the state with
`RV64_Arch_Model`'s TLB after it (`Rel.translateAddr_eq`), when the Sv39 walk it may take reads only RAM outside the CLINT
and the HTIF window (`WalkOK`, a predicate on `RV64_Arch_Model`'s machine alone). Built from:
- the walk (`pt_walk` at 39 bits: 9-bit page-number parts, 8-byte PTEs): the PTE read (`Rel.read_pte`: `mem_read_priv`
  at Supervisor), its validity (`Rel.pte_is_invalid`; Svnapot, Svpbmt and Svrsw60t59b off) and permission check
  (`check_PTE_permission_eq`, every access type, User or Supervisor), one theorem per level (`Rel.pt_walk0`,
  `Rel.pt_walk1`, `Rel.pt_walk2`; each level's literal arithmetic evaluated, a superpage's misalignment test and page
  number spelled as `RV64_Arch_Model`'s: `mis9_eq`, `ppn9_eq`, ...) and `Rel.pt_walk`;
- the TLB (`sys/vmem_tlb.sail`): the lookup (`Rel.lookup_TLB`) and the fill (`Rel.add_to_TLB`, at each level a walk
  ends at, `arch_pt_walk_level`), through `tlbToSail`;
- `translate_TLB_hit_eq` (the cached PTE's permission and A/D test, `tlb_get_ppn`), `Rel.translate_TLB_miss` (the walk
  from level 2, the fill, an A/D update a page fault), `Rel.translate`, and `translateAddr`'s Sv39 branch
  (`Rel.translateAddr_sv39`: the width 39, `satp`'s ASID and root, the canonical-address test, MXR and SUM, the
  physical address from the page number and the offset); the Bare branch is `Rel.translateAddr_bare` (`Mem.lean`).

Not here: the simulation, `exec_isem64` and the step still cover data accesses and fetches where translation is Bare
(`XlatBare`, `FetchBare`); widening them to Sv39 needs `XlatOK` for Sv39 (a second translation after the TLB fill gives
the same result: the filled entry hits, or the walk repeats) and the terms' accesses on the filled machine.

Built by lake only: it imports the Sail model.
-/
import LIFTRV64Sail.Sail_Bridge.PrimRel
import LIFTRV64Sail.Sail_Bridge.Device
import LIFTRV64Sail.Arch_Facts.Xlat

set_option linter.unusedSimpArgs false
set_option linter.unusedVariables false
set_option maxHeartbeats 4000000

namespace LIFTRV64Sail.Sail_Bridge

open PreSail LeanRV64IMAC.Functions

variable {a : RV64_Arch_Model.Machine} {s : St}

/-- An access of `n` bytes at `x` to RAM outside the CLINT and the HTIF window (aligned or not: the physical access
does not test the alignment; the terms trap on a misaligned address before they access). -/
structure MemOK (a : RV64_Arch_Model.Machine) (x : BitVec 64) (n : Nat) : Prop where
  pos : 0 < n
  ram : ∀ k, k < n → inRAM (x.toNat + k)
  mmio_r : RV64_Arch_Model.within_mmio_readable a x n = false
  mmio_w : RV64_Arch_Model.within_mmio_writable a x n = false

theorem MemOK.phys {x : BitVec 64} {n : Nat} (hm : MemOK a x n) : RV64_Arch_Model.within_phys_mem x n = true :=
  phys_of_ram x n hm.pos hm.ram

/-- `RV64_Arch_Model`'s access type as Sail's. -/
def accToSail : RV64_Arch_Model.AccessType → AccessType Unit
  | .Read => .Read Data | .Write => .Write Data | .ReadWrite => .ReadWrite (Data, Data)
  | .InstructionFetch => .InstructionFetch ()

/-- Sail's `bool_bits` read of a bit. -/
theorem bool_bits_bw (b : BitVec 1) : bool_bits_backwards b = (b == 1#1) := by revert b; decide

/-- **Sail's PTE permission check is `RV64_Arch_Model`'s**, for every access type, in User and Supervisor mode. -/
theorem check_PTE_permission_eq (ac : RV64_Arch_Model.AccessType) (p : LIFTRV.Priv) (hp : p ≠ .machine) (mxr sum : Bool)
    (f : BitVec 8) (e : BitVec 10) (s : St) :
    LeanRV64IMAC.Functions.check_PTE_permission (accToSail ac) (privToSail p) mxr sum f e () s =
      .ok (if RV64_Arch_Model.check_PTE_permission ac p mxr sum f then .PTE_Check_Success ()
        else .PTE_Check_Failure ((), ())) s := by
  cases p
  all_goals first | exact absurd rfl hp | skip
  all_goals (cases ac <;> simp only [LeanRV64IMAC.Functions.check_PTE_permission, RV64_Arch_Model.check_PTE_permission,
      accToSail, privToSail, bits_to_bool, bool_bits_bw, _get_PTE_Flags_U, RV64_Arch_Model._get_PTE_Flags_U,
      _get_PTE_Flags_R, RV64_Arch_Model._get_PTE_Flags_R, _get_PTE_Flags_W, RV64_Arch_Model._get_PTE_Flags_W, _get_PTE_Flags_X,
      RV64_Arch_Model._get_PTE_Flags_X, Sail.BitVec.extractLsb, is_load_store, RV64_Arch_Model.is_load_store,
      LeanRV64IMAC.Functions.not, pure, EStateM.pure, bind, EStateM.bind, Bool.and_true, Bool.and_false] <;> split <;> rename_i hc <;>
    simp [hc, EStateM.pure])

theorem Rel.cE_Svrsw (h : Rel a s) : currentlyEnabled .Ext_Svrsw60t59b s = .ok false s := by ce_simp h

/-- **Sail's PTE validity test is `RV64_Arch_Model`'s** (Svnapot, Svpbmt and Svrsw60t59b off in both). -/
theorem Rel.pte_is_invalid (h : Rel a s) (f : BitVec 8) (e : BitVec 10) :
    LeanRV64IMAC.Functions.pte_is_invalid f e s = .ok (RV64_Arch_Model.pte_is_invalid a f e) s := by
  sail_simp64 [LeanRV64IMAC.Functions.pte_is_invalid, RV64_Arch_Model.pte_is_invalid, h.cE_Svnapot, h.cE_Svpbmt,
    h.cE_Svrsw]
  simp [RV64_Arch_Model.currentlyEnabled, RV64_Arch_Model.hartSupports, zeros, _get_PTE_Flags_V, RV64_Arch_Model._get_PTE_Flags_V, _get_PTE_Flags_W,
    RV64_Arch_Model._get_PTE_Flags_W, _get_PTE_Flags_R, RV64_Arch_Model._get_PTE_Flags_R, _get_PTE_Ext_N, RV64_Arch_Model._get_PTE_Ext_N,
    _get_PTE_Ext_PBMT, RV64_Arch_Model._get_PTE_Ext_PBMT, _get_PTE_Ext_RSW_60t59b, RV64_Arch_Model._get_PTE_Ext_RSW_60t59b,
    _get_PTE_Ext_reserved, RV64_Arch_Model._get_PTE_Ext_reserved, Sail.BitVec.extractLsb]


/-- **Sail's PTE read** of 8 bytes in RAM outside the windows: `RV64_Arch_Model`'s bytes, the state unchanged. -/
theorem Rel.read_pte (h : Rel a s) (pa : BitVec 64) (hm : MemOK a pa 8) :
    read_pte (.Physaddr pa) 8 s = .ok (.Ok (RV64_Arch_Model.readBytes a.mem 8 pa.toNat)) s := by
  have hr := readBytes_eq s a.mem 8 pa.toNat (fun k hk => h.mem _ (hm.ram k hk))
  have hw : LeanRV64IMAC.Functions.within_phys_mem (physaddr.Physaddr pa) 8 s = .ok true s := by
    have := h.within_phys_mem pa 8
    rw [hm.phys] at this
    exact this
  have hr' : readBytes 8 pa.toNat s = .ok (RV64_Arch_Model.readBytes a.mem 8 pa.toNat, none) s := hr
  sail_simp64 [LeanRV64IMAC.Functions.read_pte, mem_read_priv, mem_read_priv_meta, checked_mem_read, phys_access_check,
    LeanRV64IMAC.Functions.sys_pmp_count, h.within_mmio_readable, hm.mmio_r, hw, phys_mem_read, read_kind_of_flags,
    LeanRV64IMAC.Functions.read_ram, Sail.ConcurrencyInterfaceV1.sail_mem_read,
    PreSail.ConcurrencyInterfaceV1.sail_mem_read, hr, hr', MemoryOpResult_drop_meta, default_meta, mem_read_callback,
    mem_exception_callback]

/-- `RV64_Arch_Model`'s data read in RAM outside the windows: its bytes. -/
theorem arch_mem_read_ram {p : BitVec 64} {n : Nat} (hm : MemOK a p n) :
    RV64_Arch_Model.mem_read a .Read p n = .Ok (RV64_Arch_Model.readBytes a.mem n p.toNat) := by
  simp only [RV64_Arch_Model.mem_read, RV64_Arch_Model.checked_mem_read, hm.mmio_r, hm.phys, RV64_Arch_Model.phys_mem_read,
    RV64_Arch_Model.read_ram, Bool.false_eq_true, ite_false, ite_true]

/-- `RV64_Arch_Model`'s walk error as Sail's. -/
def ptwErrToSail : RV64_Arch_Model.PTW_Error → PTW_Error
  | .PTW_Invalid_Addr => .PTW_Invalid_Addr () | .PTW_Access => .PTW_Access ()
  | .PTW_Invalid_PTE => .PTW_Invalid_PTE () | .PTW_No_Permission => .PTW_No_Permission ()
  | .PTW_Misaligned => .PTW_Misaligned () | .PTW_PTE_Update => .PTW_PTE_Update ()

/-- `RV64_Arch_Model`'s walk result as Sail's (`PTW_Output` at 39 bits). -/
def walkToSail : RV64_Arch_Model.Result RV64_Arch_Model.PTW_Output RV64_Arch_Model.PTW_Error →
    Sail.Result (PTW_Output 39 × Unit) (PTW_Error × Unit)
  | .Ok o => .Ok ({ ppn := o.ppn, pte := o.pte, pteAddr := .Physaddr o.pteAddr, level := o.level, global := o.global }, ())
  | .Err e => .Err (ptwErrToSail e, ())

/-- The PTE address a walk reads at `level` from the table `base`. -/
def pteAddr (vpn : BitVec 27) (base : BitVec 44) (level : Nat) : BitVec 64 :=
  ((base ++ vpn.extractLsb' (level * 9) 9) ++ 0#3).zeroExtend 64

/-- **A walk the bridge covers**: every PTE the Sv39 walk reads is 8 bytes in RAM outside the windows. The walk reads
the PTE at its level; it goes down a level, and reads the next table's PTE, only when that PTE is valid and not a leaf
(Sail's `pt_walk`). So nothing is asked below an invalid PTE (a page fault) or a leaf (a 1 GiB or 2 MiB page). -/
def WalkOK (a : RV64_Arch_Model.Machine) (vpn : BitVec 27) : BitVec 44 → Nat → Prop
  | base, 0 => MemOK a (pteAddr vpn base 0) 8
  | base, l + 1 => MemOK a (pteAddr vpn base (l + 1)) 8 ∧
      let pte := RV64_Arch_Model.readBytes a.mem 8 (pteAddr vpn base (l + 1)).toNat
      let pte : BitVec 64 := pte.cast (by decide)
      (RV64_Arch_Model.pte_is_invalid a (pte.extractLsb 7 0) (RV64_Arch_Model.ext_bits_of_PTE pte) = false →
        RV64_Arch_Model.pte_is_non_leaf (pte.extractLsb 7 0) = true →
        WalkOK a vpn (RV64_Arch_Model.PPN_of_PTE pte) l)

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

/-! ## A PTE's fields in Sail's spelling and in `RV64_Arch_Model`'s -/

section pte
variable (pte : BitVec (8 * 8)) (h88 : 8 * 8 = 64)
theorem inv_eq (a : RV64_Arch_Model.Machine) : RV64_Arch_Model.pte_is_invalid a (Mk_PTE_Flags (Sail.BitVec.extractLsb pte 7 0))
    (ext_bits_of_PTE pte) = RV64_Arch_Model.pte_is_invalid a (BitVec.extractLsb 7 0 (BitVec.cast h88 pte))
      (RV64_Arch_Model.ext_bits_of_PTE (BitVec.cast h88 pte)) := rfl
theorem leaf_eq : pte_is_non_leaf (Mk_PTE_Flags (Sail.BitVec.extractLsb pte 7 0)) =
    RV64_Arch_Model.pte_is_non_leaf (BitVec.extractLsb 7 0 (BitVec.cast h88 pte)) := rfl
theorem chk_eq (ac : RV64_Arch_Model.AccessType) (p : LIFTRV.Priv) (mxr sum : Bool) :
    RV64_Arch_Model.check_PTE_permission ac p mxr sum (Mk_PTE_Flags (Sail.BitVec.extractLsb pte 7 0)) =
      RV64_Arch_Model.check_PTE_permission ac p mxr sum (BitVec.extractLsb 7 0 (BitVec.cast h88 pte)) := rfl
theorem glob_eq (g : Bool) : (g || _get_PTE_Flags_G (Mk_PTE_Flags (Sail.BitVec.extractLsb pte 7 0)) == 1#1) =
    (g || RV64_Arch_Model._get_PTE_Flags_G (BitVec.extractLsb 7 0 (BitVec.cast h88 pte)) == 1#1) := rfl
theorem pte_eq : BitVec.setWidth 64 pte = BitVec.cast h88 pte := by
  apply BitVec.eq_of_toNat_eq; simp
theorem ppn0_eq : BitVec.setWidth 44 (BitVec.setWidth ((↑(Sail.BitVec.length (PPN_of_PTE pte)) - 1 : Int).toNat - 0 + 1 + 1)
    (PPN_of_PTE pte)) = RV64_Arch_Model.PPN_of_PTE (BitVec.cast h88 pte) := by
  apply BitVec.eq_of_toNat_eq
  simp [PPN_of_PTE, RV64_Arch_Model.PPN_of_PTE, Sail.BitVec.extractLsb, Sail.BitVec.length, BitVec.toNat_setWidth]
theorem ppnB_eq : BitVec.setWidth 44 (PPN_of_PTE pte) = RV64_Arch_Model.PPN_of_PTE (BitVec.cast h88 pte) := by
  apply BitVec.eq_of_toNat_eq
  simp only [PPN_of_PTE]
  rw [ite_eq_right (show ¬ (Sail.BitVec.length pte == 32) = true by simp [Sail.BitVec.length])]
  simp [RV64_Arch_Model.PPN_of_PTE, Sail.BitVec.extractLsb, BitVec.toNat_setWidth]
theorem len_ppn : Sail.BitVec.length (PPN_of_PTE pte) = 44 := rfl
theorem ppn_bit (j : Nat) : (PPN_of_PTE pte).getLsbD j = (RV64_Arch_Model.PPN_of_PTE (BitVec.cast h88 pte)).getLsbD j := rfl
theorem mis9_eq : (Sail.BitVec.extractLsb (PPN_of_PTE pte) 8 0 != 0#9) =
    (true && BitVec.extractLsb' 0 9 (RV64_Arch_Model.PPN_of_PTE (BitVec.cast h88 pte)) != 0#9) := rfl
theorem mis18_eq : (Sail.BitVec.extractLsb (PPN_of_PTE pte) 17 0 != 0#18) =
    (true && BitVec.extractLsb' 0 18 (RV64_Arch_Model.PPN_of_PTE (BitVec.cast h88 pte)) != 0#18) := rfl
theorem ppn9_eq (vpn : BitVec 27) :
    BitVec.setWidth 44 (Sail.BitVec.extractLsb (PPN_of_PTE pte) ((↑(Sail.BitVec.length (PPN_of_PTE pte)) - 1 : Int).toNat) 9 +++
      Sail.BitVec.extractLsb vpn 8 0) =
    (if 1 > 0 then RV64_Arch_Model.PPN_of_PTE (BitVec.cast h88 pte) >>> 9 <<< 9 |||
      BitVec.zeroExtend 44 vpn &&& 1#44 <<< 9 - 1#44 else RV64_Arch_Model.PPN_of_PTE (BitVec.cast h88 pte)) := by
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
    (if 2 > 0 then RV64_Arch_Model.PPN_of_PTE (BitVec.cast h88 pte) >>> 18 <<< 18 |||
      BitVec.zeroExtend 44 vpn &&& 1#44 <<< 18 - 1#44 else RV64_Arch_Model.PPN_of_PTE (BitVec.cast h88 pte)) := by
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

/-- **Sail's walk at level 0 is `RV64_Arch_Model`'s.** -/
theorem Rel.pt_walk0 (h : Rel a s) (vpn : BitVec 27) (ac : RV64_Arch_Model.AccessType) (p : LIFTRV.Priv)
    (hp : p ≠ .machine) (mxr sum : Bool) (base : BitVec 44) (global : Bool) (hw : WalkOK a vpn base 0) :
    LeanRV64IMAC.Functions.pt_walk 39 vpn (accToSail ac) (privToSail p) mxr sum base 0 global () s =
      .ok (walkToSail (RV64_Arch_Model.pt_walk a vpn ac p mxr sum base 0 global)) s := by
  rw [LeanRV64IMAC.Functions.pt_walk, RV64_Arch_Model.pt_walk]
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
  generalize RV64_Arch_Model.readBytes a.mem 8 (pteAddr vpn base 0).toNat = pte
  simp only [inv_eq pte RV64_Arch_Model.pt_walk._proof_1 a, leaf_eq pte RV64_Arch_Model.pt_walk._proof_1, chk_eq pte RV64_Arch_Model.pt_walk._proof_1, glob_eq pte RV64_Arch_Model.pt_walk._proof_1, pte_eq pte RV64_Arch_Model.pt_walk._proof_1, ppn0_eq pte RV64_Arch_Model.pt_walk._proof_1]
  cases hi : RV64_Arch_Model.pte_is_invalid a (BitVec.extractLsb 7 0 (BitVec.cast RV64_Arch_Model.pt_walk._proof_1 pte))
      (RV64_Arch_Model.ext_bits_of_PTE (BitVec.cast RV64_Arch_Model.pt_walk._proof_1 pte)) <;>
    simp only [ite_true, ite_false, Bool.false_eq_true, walkToSail, ptwErrToSail, Bool.false_and]
  cases hl : RV64_Arch_Model.pte_is_non_leaf (BitVec.extractLsb 7 0 (BitVec.cast RV64_Arch_Model.pt_walk._proof_1 pte)) <;>
    simp only [ite_true, ite_false, Bool.false_eq_true, walkToSail, ptwErrToSail]
  rcases Bool.eq_false_or_eq_true
      (RV64_Arch_Model.check_PTE_permission ac p mxr sum (BitVec.extractLsb 7 0 (BitVec.cast RV64_Arch_Model.pt_walk._proof_1 pte)))
    with hc | hc <;>
    dev_rw [hc]
  all_goals dev_rw [walkToSail, ptwErrToSail, ext_get_ptw_error, Bool.false_and, Bool.not_true, Bool.not_false,
      gt_iff_lt, Nat.lt_irrefl]
  done


/-- **Sail's walk at level 1 is `RV64_Arch_Model`'s** (a superpage leaf, or the walk at level 0). -/
theorem Rel.pt_walk1 (h : Rel a s) (vpn : BitVec 27) (ac : RV64_Arch_Model.AccessType) (p : LIFTRV.Priv)
    (hp : p ≠ .machine) (mxr sum : Bool) (base : BitVec 44) (global : Bool) (hw : WalkOK a vpn base 1) :
    LeanRV64IMAC.Functions.pt_walk 39 vpn (accToSail ac) (privToSail p) mxr sum base 1 global () s =
      .ok (walkToSail (RV64_Arch_Model.pt_walk a vpn ac p mxr sum base 1 global)) s := by
  rw [LeanRV64IMAC.Functions.pt_walk, RV64_Arch_Model.pt_walk]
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
  generalize RV64_Arch_Model.readBytes a.mem 8 (pteAddr vpn base 1).toNat = pte at hw2 ⊢
  simp only [inv_eq pte RV64_Arch_Model.pt_walk._proof_1 a, leaf_eq pte RV64_Arch_Model.pt_walk._proof_1,
    chk_eq pte RV64_Arch_Model.pt_walk._proof_1, glob_eq pte RV64_Arch_Model.pt_walk._proof_1,
    pte_eq pte RV64_Arch_Model.pt_walk._proof_1, ppnB_eq pte RV64_Arch_Model.pt_walk._proof_1]
  cases hi : RV64_Arch_Model.pte_is_invalid a (BitVec.extractLsb 7 0 (BitVec.cast RV64_Arch_Model.pt_walk._proof_1 pte))
      (RV64_Arch_Model.ext_bits_of_PTE (BitVec.cast RV64_Arch_Model.pt_walk._proof_1 pte)) <;>
    simp only [ite_true, ite_false, Bool.false_eq_true, walkToSail, ptwErrToSail, Bool.false_and]
  cases hl : RV64_Arch_Model.pte_is_non_leaf (BitVec.extractLsb 7 0 (BitVec.cast RV64_Arch_Model.pt_walk._proof_1 pte)) <;>
    simp only [ite_true, ite_false, Bool.false_eq_true, walkToSail, ptwErrToSail]
  · simp only [setWidth_zeros, mis9_eq pte RV64_Arch_Model.pt_walk._proof_1, ppn9_eq pte RV64_Arch_Model.pt_walk._proof_1]
    rcases Bool.eq_false_or_eq_true
        (true && BitVec.extractLsb' 0 9 (RV64_Arch_Model.PPN_of_PTE (BitVec.cast RV64_Arch_Model.pt_walk._proof_1 pte)) != 0#9)
      with hm | hm <;> simp only [hm, ite_true, ite_false, Bool.false_eq_true]
    · dev_rw [Sail.SailME.throw, PreSail.PreSailME.throw, MonadExceptOf.throw, throwThe, walkToSail, ptwErrToSail]
    · rcases Bool.eq_false_or_eq_true
          (RV64_Arch_Model.check_PTE_permission ac p mxr sum
            (BitVec.extractLsb 7 0 (BitVec.cast RV64_Arch_Model.pt_walk._proof_1 pte)))
        with hc | hc <;>
        dev_rw [hc]
      all_goals dev_rw [walkToSail, ptwErrToSail, ext_get_ptw_error, Bool.not_true, Bool.not_false]
  · dev_rw [h.pt_walk0 vpn ac p hp mxr sum _ _ (hw2 hi hl)]
    rfl

/-- **Sail's walk at level 2 is `RV64_Arch_Model`'s** (a gigapage leaf, or the walk at level 1). -/
theorem Rel.pt_walk2 (h : Rel a s) (vpn : BitVec 27) (ac : RV64_Arch_Model.AccessType) (p : LIFTRV.Priv)
    (hp : p ≠ .machine) (mxr sum : Bool) (base : BitVec 44) (global : Bool) (hw : WalkOK a vpn base 2) :
    LeanRV64IMAC.Functions.pt_walk 39 vpn (accToSail ac) (privToSail p) mxr sum base 2 global () s =
      .ok (walkToSail (RV64_Arch_Model.pt_walk a vpn ac p mxr sum base 2 global)) s := by
  rw [LeanRV64IMAC.Functions.pt_walk, RV64_Arch_Model.pt_walk]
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
  generalize RV64_Arch_Model.readBytes a.mem 8 (pteAddr vpn base 2).toNat = pte at hw2 ⊢
  simp only [inv_eq pte RV64_Arch_Model.pt_walk._proof_1 a, leaf_eq pte RV64_Arch_Model.pt_walk._proof_1,
    chk_eq pte RV64_Arch_Model.pt_walk._proof_1, glob_eq pte RV64_Arch_Model.pt_walk._proof_1,
    pte_eq pte RV64_Arch_Model.pt_walk._proof_1, ppnB_eq pte RV64_Arch_Model.pt_walk._proof_1]
  cases hi : RV64_Arch_Model.pte_is_invalid a (BitVec.extractLsb 7 0 (BitVec.cast RV64_Arch_Model.pt_walk._proof_1 pte))
      (RV64_Arch_Model.ext_bits_of_PTE (BitVec.cast RV64_Arch_Model.pt_walk._proof_1 pte)) <;>
    simp only [ite_true, ite_false, Bool.false_eq_true, walkToSail, ptwErrToSail, Bool.false_and]
  cases hl : RV64_Arch_Model.pte_is_non_leaf (BitVec.extractLsb 7 0 (BitVec.cast RV64_Arch_Model.pt_walk._proof_1 pte)) <;>
    simp only [ite_true, ite_false, Bool.false_eq_true, walkToSail, ptwErrToSail]
  · simp only [setWidth_zeros, mis18_eq pte RV64_Arch_Model.pt_walk._proof_1, ppn18_eq pte RV64_Arch_Model.pt_walk._proof_1]
    rcases Bool.eq_false_or_eq_true
        (true && BitVec.extractLsb' 0 18 (RV64_Arch_Model.PPN_of_PTE (BitVec.cast RV64_Arch_Model.pt_walk._proof_1 pte)) != 0#18)
      with hm | hm <;> simp only [hm, ite_true, ite_false, Bool.false_eq_true]
    · dev_rw [Sail.SailME.throw, PreSail.PreSailME.throw, MonadExceptOf.throw, throwThe, walkToSail, ptwErrToSail]
    · rcases Bool.eq_false_or_eq_true
          (RV64_Arch_Model.check_PTE_permission ac p mxr sum
            (BitVec.extractLsb 7 0 (BitVec.cast RV64_Arch_Model.pt_walk._proof_1 pte)))
        with hc | hc <;>
        dev_rw [hc]
      all_goals dev_rw [walkToSail, ptwErrToSail, ext_get_ptw_error, Bool.not_true, Bool.not_false]
  · dev_rw [h.pt_walk1 vpn ac p hp mxr sum _ _ (hw2 hi hl)]
    rfl

/-- **Sail's Sv39 page walk is `RV64_Arch_Model`'s, under `Rel`**, from every level up to 2 (the walk starts at 2), in User
and Supervisor mode, for every access type, when every PTE it reads is in RAM outside the windows (`WalkOK`). -/
theorem Rel.pt_walk (h : Rel a s) (vpn : BitVec 27) (ac : RV64_Arch_Model.AccessType) (p : LIFTRV.Priv)
    (hp : p ≠ .machine) (mxr sum : Bool) (base : BitVec 44) (level : Nat) (hl : level ≤ 2) (global : Bool)
    (hw : WalkOK a vpn base level) :
    LeanRV64IMAC.Functions.pt_walk 39 vpn (accToSail ac) (privToSail p) mxr sum base level global () s =
      .ok (walkToSail (RV64_Arch_Model.pt_walk a vpn ac p mxr sum base level global)) s := by
  match level, hl with
  | 0, _ => exact h.pt_walk0 vpn ac p hp mxr sum base global hw
  | 1, _ => exact h.pt_walk1 vpn ac p hp mxr sum base global hw
  | 2, _ => exact h.pt_walk2 vpn ac p hp mxr sum base global hw

/-- A TLB fill through `tlbToSail`. -/
theorem tlbToSail_set_some (X : RV64_Arch_Model.TLB) (k : Nat) (e : RV64_Arch_Model.TLB_Entry) :
    Sail.vectorUpdate (tlbToSail X) k (some (entryToSail e)) = tlbToSail (X.setIfInBounds k (some e)) := by
  apply Vector.ext
  intro j hj
  simp only [Sail.vectorUpdate, Vector.set!_eq_setIfInBounds, tlbToSail, Vector.getElem_map,
    Vector.getElem_setIfInBounds]
  split <;> rfl

/-! ## The TLB -/

/-- Sail's TLB index is `RV64_Arch_Model`'s. -/
theorem tlb_hash_eq (vpn : BitVec 27) : tlb_hash 39 vpn = RV64_Arch_Model.tlb_hash vpn := by
  simp [tlb_hash, RV64_Arch_Model.tlb_hash, Sail.BitVec.extractLsb, Sail.BitVec.toNatInt]
  omega

theorem tlbToSail_getN (X : RV64_Arch_Model.TLB) (k : Nat) (hk : k < 64) :
    (tlbToSail X)[k]! = Option.map entryToSail X[k]! := by
  rw [getElem!_pos (tlbToSail X) k hk, getElem!_pos X k hk]
  simp [tlbToSail]

theorem match_eq (e : RV64_Arch_Model.TLB_Entry) (asid : BitVec 16) (vpn : BitVec 27) :
    match_TLB_Entry (entryToSail e) asid (sign_extend (m := (57 -i 12)) vpn) =
      RV64_Arch_Model.match_TLB_Entry e asid (vpn.signExtend 45) := by
  simp [match_TLB_Entry, RV64_Arch_Model.match_TLB_Entry, entryToSail, sign_extend, Sail.BitVec.signExtend]

/-- **Sail's TLB lookup is `RV64_Arch_Model`'s**, the state unchanged. -/
theorem Rel.lookup_TLB (h : Rel a s) (asid : BitVec 16) (vpn : BitVec 27) :
    LeanRV64IMAC.Functions.lookup_TLB 39 asid vpn s =
      .ok ((RV64_Arch_Model.lookup_TLB a asid vpn).map (fun q => (q.1, entryToSail q.2))) s := by
  have ht := h.readReg .tlb _ rfl
  dev_rw [LeanRV64IMAC.Functions.lookup_TLB, ht, tlb_hash_eq, tlbToSail_getN a.tlb _ (tlb_hash_lt vpn)]
  unfold RV64_Arch_Model.lookup_TLB
  dsimp only
  cases a.tlb[RV64_Arch_Model.tlb_hash vpn]! with
  | none => rfl
  | some e =>
    simp only [Option.map_some, match_eq]
    split <;> rfl


/-- **Sail's TLB fill is `RV64_Arch_Model`'s**, at each level a walk ends at (0, 1, 2). -/
theorem Rel.add_to_TLB0 (h : Rel a s) (asid : BitVec 16) (vpn : BitVec 27) (ppn : BitVec 44) (pte : BitVec 64)
    (pa : BitVec 64) (g : Bool) :
    LeanRV64IMAC.Functions.add_to_TLB 39 asid vpn ppn pte (.Physaddr pa) 0 g s =
      .ok () (s.setReg .tlb (tlbToSail (RV64_Arch_Model.add_to_TLB a asid vpn ppn pte pa 0 g).tlb)) := by
  have ht := h.readReg .tlb _ rfl
  unfold LeanRV64IMAC.Functions.add_to_TLB RV64_Arch_Model.add_to_TLB
  dsimp only [Nat.reduceBEq, decide_false, decide_true, ite_ff, ite_dec39, Int.reduceMul, Int.reduceToNat,
    Int.reduceSub, Int.cast_ofNat_Int, Nat.reduceMul]
  dev_rw [ht]
  rw [← tlbToSail_set_some, tlb_hash_eq]
  congr 3

theorem Rel.add_to_TLB1 (h : Rel a s) (asid : BitVec 16) (vpn : BitVec 27) (ppn : BitVec 44) (pte : BitVec 64)
    (pa : BitVec 64) (g : Bool) :
    LeanRV64IMAC.Functions.add_to_TLB 39 asid vpn ppn pte (.Physaddr pa) 1 g s =
      .ok () (s.setReg .tlb (tlbToSail (RV64_Arch_Model.add_to_TLB a asid vpn ppn pte pa 1 g).tlb)) := by
  have ht := h.readReg .tlb _ rfl
  unfold LeanRV64IMAC.Functions.add_to_TLB RV64_Arch_Model.add_to_TLB
  dsimp only [Nat.reduceBEq, decide_false, decide_true, ite_ff, ite_dec39, Int.reduceMul, Int.reduceToNat,
    Int.reduceSub, Int.cast_ofNat_Int, Nat.reduceMul]
  dev_rw [ht]
  rw [← tlbToSail_set_some, tlb_hash_eq]
  congr 3
  all_goals done

theorem Rel.add_to_TLB2 (h : Rel a s) (asid : BitVec 16) (vpn : BitVec 27) (ppn : BitVec 44) (pte : BitVec 64)
    (pa : BitVec 64) (g : Bool) :
    LeanRV64IMAC.Functions.add_to_TLB 39 asid vpn ppn pte (.Physaddr pa) 2 g s =
      .ok () (s.setReg .tlb (tlbToSail (RV64_Arch_Model.add_to_TLB a asid vpn ppn pte pa 2 g).tlb)) := by
  have ht := h.readReg .tlb _ rfl
  unfold LeanRV64IMAC.Functions.add_to_TLB RV64_Arch_Model.add_to_TLB
  dsimp only [Nat.reduceBEq, decide_false, decide_true, ite_ff, ite_dec39, Int.reduceMul, Int.reduceToNat,
    Int.reduceSub, Int.cast_ofNat_Int, Nat.reduceMul]
  dev_rw [ht]
  rw [← tlbToSail_set_some, tlb_hash_eq]
  congr 3
  all_goals done


/-- `RV64_Arch_Model`'s translation result (a page number or a walk error) as Sail's. -/
def xlToSail : RV64_Arch_Model.Result (BitVec 44) RV64_Arch_Model.PTW_Error → Sail.Result (BitVec 44 × Unit) (PTW_Error × Unit)
  | .Ok v => .Ok (v, ())
  | .Err e => .Err (ptwErrToSail e, ())

theorem upd_isNone (pte : BitVec 64) (ac : RV64_Arch_Model.AccessType) :
    (update_PTE_Bits (k_pte_size := 64) pte (accToSail ac)).isNone = (RV64_Arch_Model.update_PTE_Bits pte ac).isNone := by
  cases ac <;> simp [update_PTE_Bits, RV64_Arch_Model.update_PTE_Bits, accToSail, _get_PTE_Flags_D, _get_PTE_Flags_A,
    RV64_Arch_Model._get_PTE_Flags_D, RV64_Arch_Model._get_PTE_Flags_A, Sail.BitVec.extractLsb, Mk_PTE_Flags] <;>
    split <;> simp

theorem flags_hit (e : RV64_Arch_Model.TLB_Entry) :
    Mk_PTE_Flags (Sail.BitVec.extractLsb (tlb_get_pte 8 (entryToSail e)) 7 0) = BitVec.extractLsb 7 0 e.pte := by
  apply BitVec.eq_of_toNat_eq
  simp [Mk_PTE_Flags, tlb_get_pte, entryToSail, Sail.BitVec.extractLsb]

theorem upd_hit (e : RV64_Arch_Model.TLB_Entry) (ac : RV64_Arch_Model.AccessType) :
    (update_PTE_Bits (tlb_get_pte 8 (entryToSail e)) (accToSail ac)).isNone =
      (RV64_Arch_Model.update_PTE_Bits e.pte ac).isNone := by
  unfold update_PTE_Bits RV64_Arch_Model.update_PTE_Bits
  rw [flags_hit]
  cases ac <;> simp [accToSail, _get_PTE_Flags_D, _get_PTE_Flags_A, RV64_Arch_Model._get_PTE_Flags_D,
    RV64_Arch_Model._get_PTE_Flags_A, Sail.BitVec.extractLsb] <;> split <;> simp

theorem ppn_hit (e : RV64_Arch_Model.TLB_Entry) (vpn : BitVec 27) :
    tlb_get_ppn 39 (entryToSail e) vpn = RV64_Arch_Model.tlb_get_ppn e vpn := by
  simp [tlb_get_ppn, RV64_Arch_Model.tlb_get_ppn, entryToSail, sign_extend, zero_extend, trunc, Sail.BitVec.signExtend,
    Sail.BitVec.zeroExtend, Sail.BitVec.truncate]

/-- **Sail's translation on a TLB hit is `RV64_Arch_Model`'s.** -/
theorem translate_TLB_hit_eq (asid : BitVec 16) (vpn : BitVec 27) (ac : RV64_Arch_Model.AccessType) (p : LIFTRV.Priv)
    (hp : p ≠ .machine) (mxr sum : Bool) (idx : Nat) (e : RV64_Arch_Model.TLB_Entry) (s : St) :
    LeanRV64IMAC.Functions.translate_TLB_hit 39 asid vpn (accToSail ac) (privToSail p) mxr sum () idx
        (entryToSail e) s =
      .ok (xlToSail (RV64_Arch_Model.translate_TLB_hit e vpn ac p mxr sum)) s := by
  unfold LeanRV64IMAC.Functions.translate_TLB_hit RV64_Arch_Model.translate_TLB_hit
  dsimp only [Nat.reduceBEq, decide_false, decide_true, ite_ff, ite_dec39]
  dev_rw [check_PTE_permission_eq _ _ hp, flags_hit]
  have hu := upd_hit e ac
  rcases Bool.eq_false_or_eq_true (RV64_Arch_Model.check_PTE_permission ac p mxr sum (BitVec.extractLsb 7 0 e.pte))
    with hc | hc <;> simp only [hc, ite_true, ite_false, Bool.not_true, Bool.not_false, Bool.false_eq_true]
  · cases hs : update_PTE_Bits (tlb_get_pte 8 (entryToSail e)) (accToSail ac) <;>
      cases ha : RV64_Arch_Model.update_PTE_Bits e.pte ac <;> rw [hs, ha] at hu <;> simp at hu <;>
      dev_rw [xlToSail, ppn_hit, plat_enable_dirty_update, LeanRV64IMAC.Functions.not, ptwErrToSail, Bool.not_false]
  · dev_rw [xlToSail, ptwErrToSail, ext_get_ptw_error]

theorem Rel.add_to_TLB (h : Rel a s) (asid : BitVec 16) (vpn : BitVec 27) (ppn : BitVec 44) (pte : BitVec 64)
    (pa : BitVec 64) (level : Nat) (hl : level ≤ 2) (g : Bool) :
    LeanRV64IMAC.Functions.add_to_TLB 39 asid vpn ppn pte (.Physaddr pa) level g s =
      .ok () (s.setReg .tlb (tlbToSail (RV64_Arch_Model.add_to_TLB a asid vpn ppn pte pa level g).tlb)) := by
  match level, hl with
  | 0, _ => exact h.add_to_TLB0 asid vpn ppn pte pa g
  | 1, _ => exact h.add_to_TLB1 asid vpn ppn pte pa g
  | 2, _ => exact h.add_to_TLB2 asid vpn ppn pte pa g

theorem arch_pt_walk_level (vpn : BitVec 27) (ac : RV64_Arch_Model.AccessType) (p : LIFTRV.Priv) (mxr sum : Bool) :
    ∀ (level : Nat) (base : BitVec 44) (g : Bool) (o : RV64_Arch_Model.PTW_Output),
      RV64_Arch_Model.pt_walk a vpn ac p mxr sum base level g = .Ok o → o.level ≤ level := by
  intro level
  induction level with
  | zero =>
    intro base g o ho
    rw [RV64_Arch_Model.pt_walk] at ho
    dsimp only at ho
    repeat' split at ho
    all_goals (first | (cases ho; done) | (simp only [RV64_Arch_Model.Result.Ok.injEq] at ho; subst ho; simp) | skip)
  | succ l ih =>
    intro base g o ho
    rw [RV64_Arch_Model.pt_walk] at ho
    dsimp only at ho
    repeat' split at ho
    all_goals (first | (cases ho; done) | (simp only [RV64_Arch_Model.Result.Ok.injEq] at ho; subst ho; simp) |
      (have := ih _ _ _ ho; omega) | skip)

theorem ite_tt {α : Sort _} (x y : α) : (if true = true then x else y) = x := rfl

theorem upd_walk (pte : pte_bits 39) (ac : RV64_Arch_Model.AccessType) :
    (update_PTE_Bits pte (accToSail ac)).isNone = (RV64_Arch_Model.update_PTE_Bits pte ac).isNone := by
  cases ac <;> simp [update_PTE_Bits, RV64_Arch_Model.update_PTE_Bits, accToSail, _get_PTE_Flags_D, _get_PTE_Flags_A,
    RV64_Arch_Model._get_PTE_Flags_D, RV64_Arch_Model._get_PTE_Flags_A, Sail.BitVec.extractLsb, Mk_PTE_Flags] <;>
    split <;> simp

/-- **Sail's translation on a TLB miss is `RV64_Arch_Model`'s**: the walk from level 2, the fill. -/
theorem Rel.translate_TLB_miss (h : Rel a s) (asid : BitVec 16) (base : BitVec 44) (vpn : BitVec 27)
    (ac : RV64_Arch_Model.AccessType) (p : LIFTRV.Priv) (hp : p ≠ .machine) (mxr sum : Bool) (hw : WalkOK a vpn base 2) :
    LeanRV64IMAC.Functions.translate_TLB_miss 39 asid base vpn (accToSail ac) (privToSail p) mxr sum () s =
      .ok (xlToSail (RV64_Arch_Model.translate_TLB_miss a asid base vpn ac p mxr sum).1)
        (s.setReg .tlb (tlbToSail (RV64_Arch_Model.translate_TLB_miss a asid base vpn ac p mxr sum).2.tlb)) := by
  have hself : s.setReg .tlb (tlbToSail a.tlb) = s := St.setReg_self s .tlb _ h.tlb_get
  unfold LeanRV64IMAC.Functions.translate_TLB_miss RV64_Arch_Model.translate_TLB_miss
  dsimp only [Nat.reduceBEq, decide_false, decide_true, ite_ff, ite_tt, ite_dec39]
  dev_rw [h.pt_walk vpn ac p hp mxr sum base 2 (by omega) false hw]
  have hlev := arch_pt_walk_level (a := a) vpn ac p mxr sum 2 base false
  cases hwk : RV64_Arch_Model.pt_walk a vpn ac p mxr sum base 2 false with
  | Err f => dev_rw [walkToSail, xlToSail, hself]
  | Ok o =>
    have hl := hlev o hwk
    have hu := upd_walk o.pte ac
    dev_rw [walkToSail]
    cases hs : update_PTE_Bits (o.pte : pte_bits 39) (accToSail ac) <;>
      cases ha : RV64_Arch_Model.update_PTE_Bits o.pte ac <;> rw [hs, ha] at hu <;> simp at hu
    · dev_rw [ha, h.add_to_TLB asid vpn o.ppn o.pte o.pteAddr o.level hl o.global, xlToSail]
    · dev_rw [ha, xlToSail, ptwErrToSail, plat_enable_dirty_update, LeanRV64IMAC.Functions.not, Bool.not_false,
        hself]


/-- **Sail's `translate` is `RV64_Arch_Model`'s**: the lookup, then the hit or the miss. -/
theorem Rel.translate (h : Rel a s) (asid : BitVec 16) (base : BitVec 44) (vpn : BitVec 27)
    (ac : RV64_Arch_Model.AccessType) (p : LIFTRV.Priv) (hp : p ≠ .machine) (mxr sum : Bool) (hw : WalkOK a vpn base 2) :
    LeanRV64IMAC.Functions.translate 39 asid base vpn (accToSail ac) (privToSail p) mxr sum () s =
      .ok (xlToSail (RV64_Arch_Model.translate a asid base vpn ac p mxr sum).1)
        (s.setReg .tlb (tlbToSail (RV64_Arch_Model.translate a asid base vpn ac p mxr sum).2.tlb)) := by
  have hself : s.setReg .tlb (tlbToSail a.tlb) = s := St.setReg_self s .tlb _ h.tlb_get
  unfold LeanRV64IMAC.Functions.translate RV64_Arch_Model.translate
  dev_rw [h.lookup_TLB asid vpn]
  cases hl : RV64_Arch_Model.lookup_TLB a asid vpn with
  | none => exact h.translate_TLB_miss asid base vpn ac p hp mxr sum hw
  | some q =>
    obtain ⟨i, e⟩ := q
    dev_rw [Option.map_some, translate_TLB_hit_eq asid vpn ac p hp mxr sum i e s, hself]

/-- `RV64_Arch_Model`'s translation result as Sail's `translateAddr`'s. -/
def xaToSail : RV64_Arch_Model.Result (BitVec 64) RV64_Arch_Model.ExceptionType → Sail.Result (physaddr × Unit) (ExceptionType × Unit)
  | .Ok v => .Ok (.Physaddr v, ())
  | .Err e => .Err (excToSail e, ())

theorem translationException_eq (ac : RV64_Arch_Model.AccessType) (f : RV64_Arch_Model.PTW_Error) :
    LeanRV64IMAC.Functions.translationException (accToSail ac) (ptwErrToSail f) =
      excToSail (RV64_Arch_Model.translationException ac f) := by
  cases ac <;> cases f <;> rfl

theorem effPrivA_acc (ac : RV64_Arch_Model.AccessType) (a : RV64_Arch_Model.Machine) :
    effPrivA (accToSail ac) a = RV64_Arch_Model.effectivePrivilege ac a.csr.mstatus a.priv := by
  cases ac <;> rfl

theorem sv39_ne_bare : (SATPMode.Sv39 == SATPMode.Bare) = false := rfl
theorem width_sv39 (s : St) : satp_mode_width_forwards SATPMode.Sv39 s = .ok 39 s := rfl
theorem satp_asid64 (v : BitVec 64) : satp_to_asid v = _get_Satp64_Asid v := rfl
theorem satp_ppn64 (v : BitVec 64) : satp_to_ppn v = _get_Satp64_PPN v := rfl
theorem sw64 (x : BitVec 64) : BitVec.setWidth (if decide (39 = 32) = true then 32 else 64) x = x := rfl
theorem asid_sw (x : BitVec 64) :
    RV64_Arch_Model._get_Satp64_Asid (BitVec.setWidth (if decide (39 = 32) = true then 32 else 64) x) =
      RV64_Arch_Model._get_Satp64_Asid x := rfl
theorem ppn_sw (x : BitVec 64) :
    RV64_Arch_Model._get_Satp64_PPN (BitVec.setWidth (if decide (39 = 32) = true then 32 else 64) x) =
      RV64_Arch_Model._get_Satp64_PPN x := rfl
theorem invalid_addr_eq (ac : RV64_Arch_Model.AccessType) :
    LeanRV64IMAC.Functions.translationException (accToSail ac) (PTW_Error.PTW_Invalid_Addr ()) =
      excToSail (RV64_Arch_Model.translationException ac .PTW_Invalid_Addr) := by
  cases ac <;> rfl
theorem bits_va (v : BitVec 64) : bits_of_virtaddr (.Virtaddr v) = v := rfl
theorem get_asid_eq (v : BitVec 64) : _get_Satp64_Asid v = RV64_Arch_Model._get_Satp64_Asid v := rfl
theorem get_ppn_eq (v : BitVec 64) : _get_Satp64_PPN v = RV64_Arch_Model._get_Satp64_PPN v := rfl
theorem get_mxr_eq (v : BitVec 64) : _get_Mstatus_MXR v = RV64_Arch_Model._get_Mstatus_MXR v := rfl
theorem get_sum_eq (v : BitVec 64) : _get_Mstatus_SUM v = RV64_Arch_Model._get_Mstatus_SUM v := rfl

/-- **Sail's `translateAddr` in Sv39 mode is `RV64_Arch_Model`'s**, the state with `RV64_Arch_Model`'s TLB after it. -/
theorem Rel.translateAddr_sv39 (h : Rel a s) (ac : RV64_Arch_Model.AccessType) (v : BitVec 64)
    (hm : RV64_Arch_Model.translationMode a (RV64_Arch_Model.effectivePrivilege ac a.csr.mstatus a.priv) = .Sv39)
    (hw : WalkOK a (BitVec.extractLsb 38 12 (BitVec.extractLsb 38 0 v)) (RV64_Arch_Model._get_Satp64_PPN a.csr.satp) 2) :
    LeanRV64IMAC.Functions.translateAddr (.Virtaddr v) (accToSail ac) s =
      .ok (xaToSail (RV64_Arch_Model.translateAddr a v ac).1)
        (s.setReg .tlb (tlbToSail (RV64_Arch_Model.translateAddr a v ac).2.tlb)) := by
  have hself : s.setReg .tlb (tlbToSail a.tlb) = s := St.setReg_self s .tlb _ h.tlb_get
  have hmode := h.translationMode (effPrivA (accToSail ac) a)
  rw [effPrivA_acc, hm] at hmode
  unfold LeanRV64IMAC.Functions.translateAddr RV64_Arch_Model.translateAddr
  have hp : RV64_Arch_Model.effectivePrivilege ac a.csr.mstatus a.priv ≠ .machine := by
    intro he; rw [he] at hm; simp [RV64_Arch_Model.translationMode] at hm
  dev_rw [h.readReg .mstatus _ rfl, h.readReg .cur_privilege _ rfl, h.effectivePrivilege, effPrivA_acc, hmode, hm,
    modeToSail, sv39_ne_bare, width_sv39, get_satp]
  dsimp only [Int.reduceSub, Int.reduceToNat, Nat.reduceSub, Nat.reduceAdd, decide_false, ite_dec39, Nat.reduceBEq,
    LeanRV64IMAC.Functions.pagesize_bits, Int.cast_ofNat_Int]
  have z16 : ∀ x : BitVec 16, BitVec.zeroExtend 16 x = x := fun x => BitVec.setWidth_eq x
  have ppn44 : ∀ x : BitVec 64, BitVec.setWidth 44 (RV64_Arch_Model._get_Satp64_PPN x) = RV64_Arch_Model._get_Satp64_PPN x :=
    fun x => BitVec.setWidth_eq _
  dev_rw [get_satp, h.readReg .satp _ rfl, LeanRV64IMAC.Functions.xlen, Int.reduceBEq, Nat.reduceBEq, Bool.false_or,
    Bool.or_true, assert_true, bits_va, satp_asid64, satp_ppn64, BitVec.setWidth_eq, zero_extend, Sail.BitVec.zeroExtend,
    get_asid_eq, get_ppn_eq, get_mxr_eq, get_sum_eq, h.readReg .mstatus _ rfl, sign_extend, Sail.BitVec.signExtend,
    Sail.BitVec.extractLsb, asid_sw, ppn_sw, z16, ppn44, init_ext_ptw, h.translate _ _ _ ac _ hp _ _ hw]
  by_cases hv : (v != BitVec.signExtend 64 (BitVec.extractLsb 38 0 v)) = true
  · dev_rw [hv, xaToSail, invalid_addr_eq, init_ext_ptw, hself]
  · simp only [hv, Bool.false_eq_true, ite_false]
    rcases hT : RV64_Arch_Model.translate a (RV64_Arch_Model._get_Satp64_Asid a.csr.satp) (RV64_Arch_Model._get_Satp64_PPN a.csr.satp)
        (BitVec.extractLsb 38 12 (BitVec.extractLsb 38 0 v)) ac (RV64_Arch_Model.effectivePrivilege ac a.csr.mstatus a.priv)
        (RV64_Arch_Model._get_Mstatus_MXR a.csr.mstatus == 1#1) (RV64_Arch_Model._get_Mstatus_SUM a.csr.mstatus == 1#1)
      with ⟨r, m'⟩
    cases r <;> dev_rw [hT, xlToSail, xaToSail, translationException_eq]
    rfl


/-- Under `Inv`, `RV64_Arch_Model`'s translation mode is Bare or Sv39. -/
theorem Rel.translationMode_cases (h : Rel a s) (p : LIFTRV.Priv) :
    RV64_Arch_Model.translationMode a p = .Bare ∨ RV64_Arch_Model.translationMode a p = .Sv39 := by
  unfold RV64_Arch_Model.translationMode
  split
  · exact Or.inl rfl
  · rcases h.inv.satp with hs | hs <;> rw [hs]
    · exact Or.inl rfl
    · exact Or.inr rfl

/-- **Sail's `translateAddr` is `RV64_Arch_Model`'s, under `Rel`**, in every translation mode the state holds (Bare or
Sv39), for every access type: the result, as Sail's, and the state with `RV64_Arch_Model`'s TLB after it, when the Sv39
walk it may take reads only RAM outside the windows (`WalkOK`). -/
theorem Rel.translateAddr_eq (h : Rel a s) (ac : RV64_Arch_Model.AccessType) (v : BitVec 64)
    (hw : RV64_Arch_Model.translationMode a (RV64_Arch_Model.effectivePrivilege ac a.csr.mstatus a.priv) = .Sv39 →
      WalkOK a (BitVec.extractLsb 38 12 (BitVec.extractLsb 38 0 v)) (RV64_Arch_Model._get_Satp64_PPN a.csr.satp) 2) :
    LeanRV64IMAC.Functions.translateAddr (.Virtaddr v) (accToSail ac) s =
      .ok (xaToSail (RV64_Arch_Model.translateAddr a v ac).1)
        (s.setReg .tlb (tlbToSail (RV64_Arch_Model.translateAddr a v ac).2.tlb)) := by
  rcases h.translationMode_cases (RV64_Arch_Model.effectivePrivilege ac a.csr.mstatus a.priv) with hm | hm
  · have hself : s.setReg .tlb (tlbToSail a.tlb) = s := St.setReg_self s .tlb _ h.tlb_get
    have e := h.translateAddr_bare (accToSail ac) v (by rw [effPrivA_acc]; exact hm)
    rw [e]
    simp only [RV64_Arch_Model.translateAddr, hm, xaToSail, hself]
  · exact h.translateAddr_sv39 ac v hm (hw hm)

end LIFTRV64Sail.Sail_Bridge
