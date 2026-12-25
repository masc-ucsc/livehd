/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
import LeanSemanticPrimitives.Translation.WholeArrayBridge
import LeanSemanticPrimitives.Translation.LegacyMem
import LeanSemanticPrimitives.Projection.AxiomGate

/- The legacy proof bridge for memories kept as data (`Translation/LegacyMem`).

The fast model keeps a memory as an `LMem a d` and the certificate as `Int → BV`; the encoding
between them is OpBridge's `memenc` of what the memory reads, `memenc m.read`. A read node
(`mem_read (LMem.read m) addr`, `mem_to_bus (LMem.read m) n w`) is OpBridge's `mem_read_bridge`
and WholeArrayBridge's `mem_to_bus_bridge` as they are. Each node that makes a memory has its
lemma here, OpBridge's (or WholeArrayBridge's) lemma for the function the result reads
(`LMem.read_write`, `read_writeBE`, `read_load`). A state's next image closes with `memdec_memenc`
and `LMem.ofFn_read`.

A separate file, as WholeArrayBridge is, so the pinned OpBridge.lean stays byte-identical; the
emitter imports it into a model with a memory and the bridge. Its theorems' axiom gate lines are
at the end. -/
namespace OpBridge

theorem lmem_read_ite {a d : Nat} (c : Bool) (m₁ m₂ : LMem a d) :
    (if c then m₁ else m₂).read = if c then m₁.read else m₂.read := by
  cases c <;> rfl

/-- `Op_MemWrite` on a memory kept as data. -/
theorem lmem_write_bridge {a d we : Nat} (m : LMem a d) (addr : BitVec a) (v : BitVec d)
    (en : BitVec we) :
    cert_mem_write (memenc m.read) (bvenc addr) (bvenc v) (bvenc en)
      = memenc (if bitvec_nonzero en then m.write addr v else m).read := by
  rw [mem_write_bridge, lmem_read_ite, LMem.read_write]

/-- `Op_MemWriteBE` on a memory kept as data. -/
theorem lmem_write_be_bridge {a d be : Nat} (m : LMem a d) (addr : BitVec a) (v : BitVec d)
    (bev : BitVec be) (byte_w : Nat) (hbw : 0 < byte_w) :
    cert_mem_write_be d (memenc m.read) (bvenc addr) (bvenc v) (bvenc bev) byte_w
      = memenc (if bitvec_nonzero bev then m.writeBE addr v bev byte_w else m).read := by
  rw [mem_write_be_bridge _ _ _ _ _ hbw, lmem_read_ite, LMem.read_writeBE]

/-- `Op_MemLoad n` on a memory kept as data. `n ≤ 2^a` as in `mem_load_bridge`. -/
theorem lmem_load_bridge {a d bw we : Nat} (m : LMem a d) (bus : BitVec bw) (en : BitVec we)
    (n : Nat) (hn : n ≤ 2 ^ a) :
    cert_mem_load d n (memenc m.read) (bvenc bus) (bvenc en)
      = memenc (if bitvec_nonzero en then m.load bus n else m).read := by
  rw [mem_load_bridge _ _ _ _ hn, lmem_read_ite, LMem.read_load]

end OpBridge

#audit_axioms OpBridge.lmem_read_ite
#audit_axioms OpBridge.lmem_write_bridge
#audit_axioms OpBridge.lmem_write_be_bridge
#audit_axioms OpBridge.lmem_load_bridge
