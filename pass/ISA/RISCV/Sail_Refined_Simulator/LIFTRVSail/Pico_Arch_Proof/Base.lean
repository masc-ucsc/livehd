/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# LIFT, RISC-V route 1: the pico profile is `Arch_Model`, the base facts (milestone M3b, R1-L6)

This module holds what every step of the proof in `Pico_Arch_Proof.lean` uses:
- `ArchInv`, the invariant of `Arch_Model`'s machines on a pico run, and `archInv_start`;
- `StepGoal a`, the three facts `step_eq` states about one step (in `ArchProof`, as every helper);
- `Arch_Model`'s step on a machine with `ArchInv`: no interrupt is taken (`mie` is 0), the fetch
  reads RAM (`fetch_pico`: the pico platform puts the CLINT and the ROM above 2^32, and there is no
  HTIF), and `run_hart_active` executes the decoded word (`rha_base`) or rejects a compressed
  parcel, C being off (`rha_rvc`);
- `archTraps` as the result of that execution (`archTraps_base`, `archTraps_rvc`);
- a driver step that retires: its machine agrees with `tick_pc` of the executed machine on what
  `view` and `ArchInv` read (`driverStep_retire`); the clock tick and the `minstret` count change
  nothing of it;
- `step_post`: the view and the invariant after such a step, from the executed machine's fields;
- the registers (`getX_xv`, `setX_xv`) and the word reads (`rd32_readBytes`, `wordAddr_of`).

It assumes nothing beyond the definitions it imports.
-/
import LIFTRVSail.Pico_Arch
import LIFTRVSail.Fast_Arch_Proof.Imm2
import LIFTRVSail.Fast_Arch_Proof.Alu

namespace LIFTRVSail.Pico

open LIFT LIFTRV Arch_Model

/-! ## The invariant -/

/-- **The invariant of `Arch_Model`'s machines on a pico run.** The platform is pico's, `misa` is
RV32I (M and C off), the hart is in Machine mode, no interrupt is enabled, the pc is 4-aligned, there
is no HTIF device, and `mstatus.MPRV` is 0. -/
structure ArchInv (a : Machine) : Prop where
  plat : a.plat = Platform.pico
  misa : a.csr.misa = misaPico
  priv : a.priv = .machine
  mie  : a.csr.mie = 0#32
  pc4  : a.pc.toNat % 4 = 0
  htif : a.htif.tohost_base = none
  mprv : _get_Mstatus_MPRV a.csr.mstatus = 0#1

/-- **The start has the invariant.** -/
theorem archInv_start (img : HDLProof.Run.Image) : ArchInv (archStart img) where
  plat := rfl
  misa := rfl
  priv := rfl
  mie := rfl
  pc4 := rfl
  htif := rfl
  mprv := by
    show _get_Mstatus_MPRV (updateSubrange (updateSubrange (0#64) 3 3 0#1) 17 17 0#1) = 0#1
    decide

/-! The proof's own definitions and lemmas live in `LIFTRVSail.Pico.ArchProof`. -/

namespace ArchProof

/-- The three facts `step_eq` states about the step from `a`. -/
def StepGoal (a : Machine) : Prop :=
  txs (view a) = archTxs a ∧ ((next (view a)).1.status = .halt ↔ archTraps a = true) ∧
  (archTraps a = false → ∀ i a' i', driverStep a i = some (a', i') → (next (view a)).1 = view a' ∧ ArchInv a')

/-! ## Machines that agree on what `view` and `ArchInv` read -/

/-- `a` and `b` agree on the pc, the registers, the memory, the platform, the privilege, `misa`,
`mie`, `mstatus` and the HTIF device. -/
structure Same (a b : Machine) : Prop where
  pc : a.pc = b.pc
  x : a.x = b.x
  mem : a.mem = b.mem
  plat : a.plat = b.plat
  priv : a.priv = b.priv
  misa : a.csr.misa = b.csr.misa
  mie : a.csr.mie = b.csr.mie
  mstatus : a.csr.mstatus = b.csr.mstatus
  htif : a.htif = b.htif

/-- A machine agrees with itself. -/
theorem Same.refl (a : Machine) : Same a a := ⟨rfl, rfl, rfl, rfl, rfl, rfl, rfl, rfl, rfl⟩

/-- Agreement is transitive. -/
theorem Same.trans {a b c : Machine} (h1 : Same a b) (h2 : Same b c) : Same a c :=
  ⟨h1.pc.trans h2.pc, h1.x.trans h2.x, h1.mem.trans h2.mem, h1.plat.trans h2.plat, h1.priv.trans h2.priv,
    h1.misa.trans h2.misa, h1.mie.trans h2.mie, h1.mstatus.trans h2.mstatus, h1.htif.trans h2.htif⟩

/-- The clock tick changes nothing `view` or `ArchInv` reads. -/
theorem same_tick_clock (m : Machine) : Same (tick_clock m) m := by
  unfold tick_clock clint_dispatch Machine.setCsr
  split <;> exact ⟨rfl, rfl, rfl, rfl, rfl, rfl, rfl, rfl, rfl⟩

/-- The `minstret` count changes nothing `view` or `ArchInv` reads. -/
theorem same_minstret (m : Machine) (v : BitVec 64) : Same (m.setCsr { m.csr with minstret := v }) m :=
  ⟨rfl, rfl, rfl, rfl, rfl, rfl, rfl, rfl, rfl⟩

/-! ## The registers -/

/-- The pico registers that show `Arch_Model`'s registers `xs`: x1..x31. -/
def xv (xs : Fin 32 → BitVec 32) : Regs := Vector.ofFn (fun i : Fin 31 => xs ⟨i.val + 1, by omega⟩)

/-- The view's registers. -/
theorem view_x (a : Machine) : (view a).x = xv a.x := rfl

/-- Reading a register of the shown registers is `readX`. -/
theorem getX_xv (s : LIFTRV.State) (r : BitVec 5) : getX (xv s.x) r = s.readX (regFin r) := by
  unfold getX xv LIFTRV.State.readX regFin
  by_cases h : r = 0
  · subst h; rfl
  · have h1 : r.toNat ≠ 0 := fun e => h (BitVec.eq_of_toNat_eq (by simpa using e))
    have h2 : (⟨r.toNat, r.isLt⟩ : Fin 32) ≠ 0 := fun e => h1 (by simpa [Fin.ext_iff] using e)
    simp only [h, ↓reduceDIte, h2, ↓reduceIte, Vector.getElem_ofFn]
    congr 1; ext; simp only; omega

/-- Reading a register of the view of `a` is `rX_bits` of `a`. -/
theorem getX_view (a : Machine) (r : BitVec 5) : getX (view a).x r = rX_bits a r := getX_xv a.toState r

/-- Writing a register of the shown registers is `writeX`. -/
theorem setX_xv (s : LIFTRV.State) (r : BitVec 5) (v : BitVec 32) :
    setX (xv s.x) r v = xv (s.writeX (regFin r) v).x := by
  unfold setX xv LIFTRV.State.writeX regFin
  by_cases h : r = 0
  · subst h; rfl
  · have h1 : r.toNat ≠ 0 := fun e => h (BitVec.eq_of_toNat_eq (by simpa using e))
    have h2 : (⟨r.toNat, r.isLt⟩ : Fin 32) ≠ 0 := fun e => h1 (by simpa [Fin.ext_iff] using e)
    simp only [h, ↓reduceDIte, h2, ↓reduceIte]
    apply Vector.ext; intro i hi
    simp only [Vector.getElem_set, Vector.getElem_ofFn, Fin.ext_iff]
    by_cases e : r.toNat - 1 = i
    · simp only [e, ↓reduceIte, show i + 1 = r.toNat by omega]
    · simp only [e, ↓reduceIte, show ¬ (i + 1 = r.toNat) by omega]

/-- A write to x0 changes nothing. -/
theorem wX_bits_zero (m : Machine) (v : BitVec 32) : wX_bits m 0#5 v = m := by
  unfold wX_bits LIFTRV.State.writeX; rfl

/-! ## Bits of a word -/

/-- A bit of a word, in numbers. -/
theorem getLsbD_div {n : Nat} (x : BitVec n) (i : Nat) : x.getLsbD i = decide (x.toNat / 2 ^ i % 2 = 1) := by
  rw [← BitVec.testBit_toNat, Nat.testBit_eq_decide_div_mod_eq]

/-- A 32-bit address widened to a 34-bit physical address keeps its value. -/
theorem toNat_ze34 (x : BitVec 32) : (x.zeroExtend 34).toNat = x.toNat := by
  have := x.isLt
  simp only [BitVec.truncate_eq_setWidth, BitVec.toNat_setWidth]
  omega

/-- The word address, in numbers. -/
theorem wordAddr_toNat (t : BitVec 32) : (wordAddr t).toNat = t.toNat / 4 * 4 := by
  have := t.isLt
  unfold wordAddr
  rw [BitVec.toNat_append, BitVec.extractLsb_toNat]
  simp only [BitVec.toNat_ofNat, Nat.zero_mod, Nat.or_zero, Nat.shiftLeft_eq, Nat.shiftRight_eq_div_pow]
  omega

/-- A 4-aligned address is its word address. -/
theorem wordAddr_of (t : BitVec 32) (h : t.toNat % 4 = 0) : wordAddr t = t := by
  apply BitVec.eq_of_toNat_eq; rw [wordAddr_toNat]; omega

/-- The low two bits of a word. -/
theorem lo2_toNat (t : BitVec 32) : (t.extractLsb 1 0).toNat = t.toNat % 4 := by
  rw [BitVec.extractLsb_toNat]; simp

/-- The pc after a 4-aligned pc is 4-aligned. -/
theorem pc4_add4 (pc : BitVec 32) (h : pc.toNat % 4 = 0) : (pc + 4#32).toNat % 4 = 0 := by
  rw [BitVec.toNat_add]; simp only [BitVec.toNat_ofNat]; omega

/-- `rd32` is `Arch_Model`'s four-byte read. -/
theorem rd32_readBytes (m : Mem) (a : BitVec 32) : rd32 m a = readBytes m 4 a.toNat := by
  apply BitVec.eq_of_getLsbD_eq; intro i hi
  unfold rd32; simp only [readBytes]
  bits32 i hi <;> (simp only [BitVec.getLsbD_append, BitVec.getLsbD_cast, Nat.add_assoc] <;>
    (try simp (config := { decide := true })))

/-- The two parcels `Arch_Model`'s fetch reads are the word. -/
theorem parcels_rd32 (m : Mem) (a : BitVec 32) :
    readBytes m 2 (a.toNat + 2) ++ readBytes m 2 a.toNat = rd32 m a := by
  unfold rd32
  apply BitVec.eq_of_getLsbD_eq; intro i hi
  simp only [readBytes]
  bits32 i hi <;> (simp only [BitVec.getLsbD_append, BitVec.getLsbD_cast, Nat.add_assoc] <;>
    (try simp (config := { decide := true })))

/-- The low two bits of a word are those of its first byte. -/
theorem rd32_lo2 (m : Mem) (a : BitVec 32) : (rd32 m a).extractLsb 1 0 = (m a.toNat).extractLsb 1 0 := by
  apply BitVec.eq_of_getLsbD_eq; intro i hi
  unfold rd32
  rcases (by omega : i = 0 ∨ i = 1) with h | h <;> subst h <;>
    simp only [BitVec.getLsbD_append, BitVec.getLsbD_extractLsb] <;> simp (config := { decide := true })

/-- The low two bits of a parcel are those of its first byte. -/
theorem readBytes2_lo2 (m : Mem) (k : Nat) : (readBytes m 2 k).extractLsb 1 0 = (m k).extractLsb 1 0 := by
  apply BitVec.eq_of_getLsbD_eq; intro i hi
  simp only [readBytes]
  rcases (by omega : i = 0 ∨ i = 1) with h | h <;> subst h <;>
    simp only [BitVec.getLsbD_append, BitVec.getLsbD_extractLsb, BitVec.getLsbD_cast] <;>
    simp (config := { decide := true })

/-- The word kept by `tw` of a word whose low two bits are 11 is the word. -/
theorem tw_of (x : BitVec 32) (h : x.extractLsb 1 0 = 0b11#2) : tw x = x := by
  unfold tw; simp [h]

/-- `tw` keeps the low two bits. -/
theorem tw_lo2 (x : BitVec 32) : (tw x).extractLsb 1 0 = x.extractLsb 1 0 := by
  unfold tw
  split
  · rfl
  · apply BitVec.eq_of_getLsbD_eq; intro i hi
    rcases (by omega : i = 0 ∨ i = 1) with h | h <;> subst h <;>
      simp only [BitVec.getLsbD_extractLsb, BitVec.getLsbD_setWidth] <;> simp (config := { decide := true })

/-! ## The memory map on the pico platform -/

/-- A read below 2^32 on the pico platform, without HTIF, reads RAM. -/
theorem mem_read_pico (m : Machine) (hp : m.plat = Platform.pico) (hh : m.htif.tohost_base = none)
    (t : AccessType) (p : physaddr) (n : Nat) (hn : p.toNat + n ≤ 2 ^ 32) :
    Arch_Model.mem_read m t p n = .Ok (readBytes m.mem n p.toNat) := by
  unfold Arch_Model.mem_read checked_mem_read within_mmio_readable within_htif_readable within_htif_writable
    within_clint within_phys_mem phys_mem_read read_ram
  rw [hp, hh]
  have h1 : decide ((Platform.pico.clint_base).toNat ≤ p.toNat) = false := by
    simp [Platform.pico]; omega
  have h2 : (decide (Platform.pico.ram_base.toNat ≤ p.toNat) &&
      decide (p.toNat + n ≤ Platform.pico.ram_base.toNat + Platform.pico.ram_size.toNat)) = true := by
    simp [Platform.pico]; omega
  simp only [h1, Bool.false_and, Bool.false_or, h2, Bool.true_or, ↓reduceIte, Bool.false_eq_true]

/-- A write below 2^32 on the pico platform, without HTIF, writes RAM. -/
theorem checked_mem_write_pico (m : Machine) (hp : m.plat = Platform.pico) (hh : m.htif.tohost_base = none)
    (p : physaddr) (n : Nat) (hn : p.toNat + n ≤ 2 ^ 32) (d : BitVec (8 * n)) :
    checked_mem_write m p n d = (.Ok true, write_ram m p n d) := by
  unfold checked_mem_write within_mmio_writable within_htif_writable within_clint within_phys_mem
  rw [hp, hh]
  have h1 : decide ((Platform.pico.clint_base).toNat ≤ p.toNat) = false := by
    simp [Platform.pico]; omega
  have h2 : (decide (Platform.pico.ram_base.toNat ≤ p.toNat) &&
      decide (p.toNat + n ≤ Platform.pico.ram_base.toNat + Platform.pico.ram_size.toNat)) = true := by
    simp [Platform.pico]; omega
  simp only [h1, Bool.false_and, Bool.false_or, h2, Bool.true_or, ↓reduceIte, Bool.false_eq_true]

/-! ## `Arch_Model`'s step on a machine with the invariant -/

/-- No interrupt is pending and enabled (`mie` is 0). -/
theorem dispatch_none (m : Machine) (h : m.csr.mie = 0#32) (p : Priv) : dispatchInterrupt m p = none := by
  unfold dispatchInterrupt getPendingSet
  simp [h]

/-- C (Zca) is off with `misaPico`. -/
theorem zca_off (m : Machine) (h : m.csr.misa = misaPico) : currentlyEnabled m .Ext_Zca = false := by
  show (hartSupports .Ext_Zca && ((hartSupports .Ext_C && _get_Misa_C m.csr.misa == 1#1) || !hartSupports .Ext_C)) = false
  rw [h]; decide

/-- The fetch at a 4-aligned pc on the pico platform: the word at the pc, or its first parcel. -/
theorem fetch_pico (a : Machine) (hI : ArchInv a) (b : Bool) :
    Arch_Model.fetch { a with minstret_increment := b } =
      if isRVC (readBytes a.mem 2 a.pc.toNat) then FetchResult.F_RVC (readBytes a.mem 2 a.pc.toNat)
      else FetchResult.F_Base (rd32 a.mem a.pc) := by
  have hlt := a.pc.isLt
  have h4 := hI.pc4
  have b0 : a.pc.getLsbD 0 = false := by rw [getLsbD_div]; simp; omega
  have b1 : a.pc.getLsbD 1 = false := by rw [getLsbD_div]; simp; omega
  have ac0 : access a.pc 0 = 0#1 := by rw [Fast_Arch_Proof.access_of _ _ (by decide), b0]; rfl
  have ac1 : access a.pc 1 = 0#1 := by rw [Fast_Arch_Proof.access_of _ _ (by decide), b1]; rfl
  unfold Arch_Model.fetch
  simp only [ac0, ac1, bne_self_eq_false, Bool.false_and, Bool.or_self, Bool.false_eq_true, ↓reduceIte,
    Fast_Arch_Proof.translateAddr_eq]
  rw [mem_read_pico { a with minstret_increment := b } hI.plat hI.htif _ _ 2 (by rw [toNat_ze34]; omega)]
  simp only [toNat_ze34]
  split
  · rfl
  · have e2 : ((a.pc + 2#32).zeroExtend 34).toNat = a.pc.toNat + 2 := by
      rw [toNat_ze34, BitVec.toNat_add]; simp; omega
    rw [mem_read_pico { a with minstret_increment := b } hI.plat hI.htif _ _ 2 (by rw [e2]; omega)]
    simp only [e2]
    rw [parcels_rd32]

/-- What `Arch_Model` executes on the word of a step from `a` (with `minstret_increment` `b`). -/
def execOf (a : Machine) (b : Bool) : ExecutionResult × Machine :=
  execute (set_next_pc { a with minstret_increment := b } (a.pc + 4#32)) (ext_decode a (rd32 a.mem a.pc))

/-- The executing machine of a step: `nextPC` is the next word. -/
abbrev m0 (a : Machine) (b : Bool) : Machine := set_next_pc { a with minstret_increment := b } (a.pc + 4#32)

/-- **A 32-bit word**: `run_hart_active` executes its decoding. -/
theorem rha_base (a : Machine) (hI : ArchInv a) (b : Bool) (h11 : (rd32 a.mem a.pc).extractLsb 1 0 = 0b11#2) :
    run_hart_active { a with minstret_increment := b } =
      (.Step_Execute (execOf a b).1 (rd32 a.mem a.pc), (execOf a b).2) := by
  unfold run_hart_active
  rw [dispatch_none { a with minstret_increment := b } hI.mie]
  simp only []
  rw [fetch_pico a hI b]
  have : isRVC (readBytes a.mem 2 a.pc.toNat) = false := by
    unfold isRVC; rw [readBytes2_lo2, ← rd32_lo2, h11]; rfl
  simp only [this, Bool.false_eq_true, ↓reduceIte]
  rfl

/-- **A compressed parcel** (C is off): `run_hart_active` gives an illegal instruction. -/
theorem rha_rvc (a : Machine) (hI : ArchInv a) (b : Bool) (h : ¬ (rd32 a.mem a.pc).extractLsb 1 0 = 0b11#2) :
    (run_hart_active { a with minstret_increment := b }).1 =
      .Step_Execute .Illegal_Instruction ((readBytes a.mem 2 a.pc.toNat).zeroExtend 32) := by
  unfold run_hart_active
  rw [dispatch_none { a with minstret_increment := b } hI.mie]
  simp only []
  rw [fetch_pico a hI b]
  have : isRVC (readBytes a.mem 2 a.pc.toNat) = true := by
    unfold isRVC; rw [readBytes2_lo2, ← rd32_lo2]; simpa using h
  simp only [this, ↓reduceIte]
  rw [zca_off { a with minstret_increment := b } hI.misa]
  rfl

/-- The step retires. -/
def isRetire : ExecutionResult → Bool
  | .Retire_Success => true
  | _ => false

/-- The step traps when the executed word does not retire. -/
theorem archTraps_base (a : Machine) (hI : ArchInv a) (h11 : (rd32 a.mem a.pc).extractLsb 1 0 = 0b11#2) :
    archTraps a = !isRetire (execOf a (should_inc_minstret a a.priv)).1 := by
  unfold archTraps
  rw [rha_base a hI _ h11]
  simp only []
  cases (execOf a (should_inc_minstret a a.priv)).1 <;> rfl

/-- A compressed parcel traps. -/
theorem archTraps_rvc (a : Machine) (hI : ArchInv a) (h : ¬ (rd32 a.mem a.pc).extractLsb 1 0 = 0b11#2) :
    archTraps a = true := by
  unfold archTraps
  rw [rha_rvc a hI _ h]

/-- **A driver step that retires**: its machine agrees with `tick_pc` of the executed machine. -/
theorem driverStep_retire (a : Machine) (hI : ArchInv a) (h11 : (rd32 a.mem a.pc).extractLsb 1 0 = 0b11#2)
    (hr : isRetire (execOf a (should_inc_minstret a a.priv)).1 = true)
    (n : Nat) (a' : Machine) (n' : Nat) (hd : driverStep a n = some (a', n')) :
    Same a' (tick_pc (execOf a (should_inc_minstret a a.priv)).2) := by
  unfold driverStep try_step at hd
  dsimp only at hd
  rw [rha_base a hI _ h11] at hd
  generalize execOf a (should_inc_minstret a a.priv) = p at hr hd ⊢
  obtain ⟨r, m1⟩ := p
  cases r <;> simp only [isRetire, Bool.false_eq_true] at hr
  simp only [Bool.true_and, Bool.false_eq_true, ↓reduceIte] at hd
  split at hd <;> simp only [Option.some.injEq, Prod.mk.injEq] at hd <;> obtain ⟨rfl, -⟩ := hd
  · refine (same_tick_clock _).trans ?_
    split
    · exact same_minstret _ _
    · exact Same.refl _
  · split
    · exact same_minstret _ _
    · exact Same.refl _

/-- **After a step that retires**: the view and the invariant of the new machine, from the fields
of the executed machine (the next pc `npc`, 4-aligned, the registers `xs`, the memory `mem`; the CSRs,
the privilege, the platform and the HTIF device unchanged). -/
theorem step_post (a : Machine) (hI : ArchInv a) (h11 : (rd32 a.mem a.pc).extractLsb 1 0 = 0b11#2)
    (hr : isRetire (execOf a (should_inc_minstret a a.priv)).1 = true)
    (npc : BitVec 32) (xs : Fin 32 → BitVec 32) (mem : Mem) (hal : npc.toNat % 4 = 0)
    (hf : ∀ b, (execOf a b).2.nextPC = npc ∧ (execOf a b).2.x = xs ∧ (execOf a b).2.mem = mem ∧
      (execOf a b).2.csr = a.csr ∧ (execOf a b).2.priv = a.priv ∧ (execOf a b).2.plat = a.plat ∧
      (execOf a b).2.htif = a.htif)
    (i : Nat) (a' : Machine) (i' : Nat) (hd : driverStep a i = some (a', i')) :
    view a' = ⟨.run, npc, tw (rd32 mem npc), xv xs, mem⟩ ∧ ArchInv a' := by
  have hs := driverStep_retire a hI h11 hr i a' i' hd
  obtain ⟨f1, f2, f3, f4, f5, f6, f7⟩ := hf (should_inc_minstret a a.priv)
  generalize (execOf a (should_inc_minstret a a.priv)).2 = m1 at hs f1 f2 f3 f4 f5 f6 f7
  have epc : a'.pc = npc := hs.pc.trans f1
  have ex : a'.x = xs := hs.x.trans f2
  have em : a'.mem = mem := hs.mem.trans f3
  have ec : a'.csr.misa = a.csr.misa ∧ a'.csr.mie = a.csr.mie ∧ a'.csr.mstatus = a.csr.mstatus := by
    refine ⟨hs.misa.trans ?_, hs.mie.trans ?_, hs.mstatus.trans ?_⟩ <;> simp only [tick_pc, f4]
  refine ⟨?_, ?_⟩
  · unfold view; rw [epc, ex, em]; rfl
  · exact {
      plat := hs.plat.trans (f6.trans hI.plat)
      misa := ec.1.trans hI.misa
      priv := hs.priv.trans (f5.trans hI.priv)
      mie := ec.2.1.trans hI.mie
      pc4 := by rw [epc]; exact hal
      htif := by rw [hs.htif]; exact (congrArg Htif.tohost_base f7).trans hI.htif
      mprv := by rw [ec.2.2]; exact hI.mprv }

/-- The view's word, for a 32-bit word. -/
theorem view_w (a : Machine) (h11 : (rd32 a.mem a.pc).extractLsb 1 0 = 0b11#2) :
    (view a).w = rd32 a.mem a.pc := tw_of _ h11

end ArchProof

end LIFTRVSail.Pico
