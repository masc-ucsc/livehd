/-
The negative control of `csimp_gate_check.lean` (`csimp_gate_check.sh` builds and checks it). Every
theorem here is a `@[csimp]` theorem with a real proof, so the module builds cleanly; the check must
find

  * gated, so not reported: `gatedFull_eq` (its full name, outside the namespace), `gatedShort_eq`
    (its short name, inside it) and `Inner.gatedOpenIn_eq` (through `open ... in`);
  * MISSING: `ungatedAttr_eq` (`attribute [csimp] X`, the form a line search for `@[csimp]` misses),
    `ungatedTwoLines_eq` (an attribute list over two lines), `ungatedScoped_eq` (`scoped`), and
    `nativeOnly_eq` (gated by `#audit_axioms_native` only, which admits native axioms);
  * LOCAL: the file, for `localOnly_eq`'s `local csimp` (no import shows it).
-/
import LeanSemanticPrimitives.Projection.AxiomGate

namespace CsimpGateControl

def f1 (n : Nat) : Nat := n + 0
def f1Fast (n : Nat) : Nat := n
@[csimp] theorem gatedFull_eq : @f1 = @f1Fast := by funext n; rfl

def f2 (n : Nat) : Nat := n + 0
def f2Fast (n : Nat) : Nat := n
@[csimp] theorem gatedShort_eq : @f2 = @f2Fast := by funext n; rfl

def f3 (n : Nat) : Nat := n + 0
def f3Fast (n : Nat) : Nat := n
theorem ungatedAttr_eq : @f3 = @f3Fast := by funext n; rfl
attribute [csimp] ungatedAttr_eq

def f4 (n : Nat) : Nat := n + 0
def f4Fast (n : Nat) : Nat := n
@[simp,
  csimp]
theorem ungatedTwoLines_eq : @f4 = @f4Fast := by funext n; rfl

def f5 (n : Nat) : Nat := n + 0
def f5Fast (n : Nat) : Nat := n
@[scoped csimp] theorem ungatedScoped_eq : @f5 = @f5Fast := by funext n; rfl

def f6 (n : Nat) : Nat := n + 0
def f6Fast (n : Nat) : Nat := n
@[csimp] theorem nativeOnly_eq : @f6 = @f6Fast := by funext n; rfl

def f7 (n : Nat) : Nat := n + 0
def f7Fast (n : Nat) : Nat := n
theorem localOnly_eq : @f7 = @f7Fast := by funext n; rfl
attribute [local csimp] localOnly_eq

namespace Inner
def f8 (n : Nat) : Nat := n + 0
def f8Fast (n : Nat) : Nat := n
@[csimp] theorem gatedOpenIn_eq : @f8 = @f8Fast := by funext n; rfl
end Inner

#audit_axioms gatedShort_eq
#audit_axioms_native nativeOnly_eq

end CsimpGateControl

#audit_axioms CsimpGateControl.gatedFull_eq
open CsimpGateControl.Inner in
#audit_axioms gatedOpenIn_eq
