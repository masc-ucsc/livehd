/-
  The imported half of axiom_gate_controls.lean's import control
  (`pass/lean/specialization/tests/axiom_gate_controls.sh` compiles it to an olean first).

  A structure whose constructor's field type uses a user axiom. Lean 4.36 stores each declaration's
  axiom set in this module's olean; for `Capsule` it stores an EMPTY set, because the export
  reaches the constructor `Capsule.mk` before `Capsule` (the order depends on the names) and then
  computes `Capsule` while the constructor's entry is still the empty placeholder. An importer's
  `#print axioms` reads that stored set and misses `ctlImportAx`; the axiom gate walks the
  declarations itself and finds it. Of the names tried with this exact file (Packet, Box, Wrap, Cell,
  Holder, Token, Frame, Shell, Carrier, Parcel, Bundle, Crate, Sealed, Hidden, Guarded, Envelope,
  Capsule, Vessel), only `Capsule` is stored incomplete; changing this file can change that, and
  the controls then fail on the `#print axioms` pin.
-/
namespace AxiomGateControls

axiom ctlImportAx : Nat

structure Capsule where
  val : Fin ctlImportAx

end AxiomGateControls
