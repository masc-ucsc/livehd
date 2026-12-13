/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# The n-ary operators of a certificate's bit-vector model (LIFT milestone M3c)

`orAll` and `andAll` are `OpSpec`'s meanings of `Op_Or` and `Op_And` (`or_spec`, `and_spec`):
the operands resized to the node's width, folded. A certificate's bit-vector model (`CertBV.lean`,
`commit_cert/certgen.py`) writes those nodes with them. Mathlib-free.
-/
import LeanSemanticPrimitives.Translation.OpSpec

namespace LIFT.CertBV
open OpSpec

/-- An n-ary OR at width `w` (`OpSpec.or_spec`'s right side). -/
def orAll (w : Nat) (args : List (Σ k, BitVec k)) : BitVec w := (resizeAll w args).foldl (· ||| ·) 0#w
/-- An n-ary AND at width `w` (`OpSpec.and_spec`'s right side). -/
def andAll (w : Nat) (a0 : Σ k, BitVec k) (args : List (Σ k, BitVec k)) : BitVec w :=
  (resizeAll w args).foldl (· &&& ·) (a0.2.setWidth w)

end LIFT.CertBV
