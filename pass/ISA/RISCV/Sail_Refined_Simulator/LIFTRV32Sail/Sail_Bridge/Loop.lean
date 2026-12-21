/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# LIFT route 1, the bridge: Sail's top-level loop, as Sail's Lean backend emits it

Sail's `loop` (`Sail/model/LeanRV32IMC/Step.lean`) is a `while` over the loop variables
`(i, step_no)`. LiveHD's patch of Sail's Lean backend
(`Sail/intake/patches/sail/0002-lean-backend-total-while.patch`) emits every `while` without a
termination measure as a total loop with fuel, so the kernel can unfold it. For `loop` it emits
three definitions, which the proofs name directly. Nothing here copies them.
- `loop.while_cond_0`: the condition, HTIF has not signalled the end.
- `loop.while_body_0`: one iteration (`try_step`, the step count, the clock every two steps).
- `loop.while_0 n`: at most `n` iterations, each checking the condition first (lean-sail's
  `whileFuelM`).

What this module proves about them:
- `loop_eq`: `loop` is `loop.while_0` with fuel `2 ^ 62` from the loop variables `(0, 0)`
  (by definition, `rfl`).
- `loop_while_add`: the condition only reads the state, so `n + m` iterations are `n` iterations,
  then `m` more.
- `loop_prefix`: so `n` iterations of `loop.while_0`, what the run theorem speaks of, are the start
  of `loop`'s own run.

Built by lake only: it imports the Sail model.
-/
import LIFTRV32Sail.Sail_Bridge.State

namespace LIFTRV32Sail.Sail_Bridge

open Sail PreSail LeanRV32IMC.Functions

/-- No fuel: no iteration. -/
theorem loop_while_zero (iv : Nat × Nat) : loop.while_0 0 iv = pure iv := rfl

/-- One more unit of fuel: check the condition, then run one iteration and the rest. -/
theorem loop_while_succ (n : Nat) (iv : Nat × Nat) :
    loop.while_0 (n + 1) iv =
      (do if ← loop.while_cond_0 iv then loop.while_0 n (← loop.while_body_0 iv) else pure iv) := rfl

/-- lean-sail's `whileFuelM` in a state monad whose condition never changes the state: `n + m`
iterations are `n` iterations, then `m` more from where they stopped. -/
theorem whileFuelM_add {ε σ α : Type} (cond : α → EStateM ε σ Bool) (f : α → EStateM ε σ α)
    (hc : ∀ x s b s', cond x s = EStateM.Result.ok b s' → s' = s) (n m : Nat) (x : α) :
    whileFuelM (n + m) cond x f = (whileFuelM n cond x f >>= fun y => whileFuelM m cond y f) := by
  simp only [whileFuelM]
  induction n generalizing x with
  | zero => simp only [Nat.zero_add, whileFuelM.go.eq_1]; funext s; rfl
  | succ n ih =>
    funext s
    rw [Nat.add_right_comm, whileFuelM.go.eq_2, whileFuelM.go.eq_2]
    simp only [bind, EStateM.bind]
    rcases hcx : cond x s with ⟨b, s1⟩ | ⟨e, s1⟩
    · cases b with
      | false =>
        -- the loop stops; the `m` more iterations check the condition again, in the same state
        obtain rfl := hc x s false s1 hcx
        cases m with
        | zero => rfl
        | succ m =>
          simp only [Bool.false_eq_true, ite_false, whileFuelM.go.eq_2, bind, EStateM.bind, hcx, pure,
            EStateM.pure]
      | true =>
        simp only [ite_true, EStateM.bind]
        rcases f x s1 with ⟨y, s2⟩ | ⟨e, s2⟩
        · exact congrFun (ih y) s2
        · rfl
    · rfl

/-- `loop`'s condition reads `htif_done` and leaves the state alone. -/
theorem loop_while_cond_state (iv : Nat × Nat) (s : St) (b : Bool) (s' : St)
    (h : loop.while_cond_0 iv s = EStateM.Result.ok b s') : s' = s := by
  revert h
  simp only [loop.while_cond_0, Sail.readReg, PreSail.readReg, bind, EStateM.bind, get, getThe,
    MonadStateOf.get, EStateM.get, pure, EStateM.pure]
  cases s.regs.get? Register.htif_done <;>
    simp [throw, throwThe, MonadExceptOf.throw, EStateM.throw, EStateM.pure]
  exact fun _ h => h.symm

/-- `n + m` iterations of Sail's loop are `n` iterations, then `m` more. -/
theorem loop_while_add (n m : Nat) (iv : Nat × Nat) :
    loop.while_0 (n + m) iv = (loop.while_0 n iv >>= fun iv' => loop.while_0 m iv') :=
  whileFuelM_add loop.while_cond_0 loop.while_body_0 loop_while_cond_state n m iv

/-- Sail's `loop`: its `while` with fuel `2 ^ 62` from the loop variables `(0, 0)`. -/
theorem loop_eq : loop () = (loop.while_0 (2 ^ 62) (0, 0) >>= fun _ => pure ()) := rfl

/-- The start of Sail's `loop`: for `n ≤ 2 ^ 62`, it runs `n` iterations of `loop.while_0` from
`(0, 0)`, then the rest of its fuel. -/
theorem loop_prefix (n : Nat) (hn : n ≤ 2 ^ 62) :
    loop () = (loop.while_0 n (0, 0) >>= fun iv => loop.while_0 (2 ^ 62 - n) iv >>= fun _ => pure ()) := by
  rw [loop_eq, show 2 ^ 62 = n + (2 ^ 62 - n) by omega, loop_while_add, Nat.add_sub_cancel_left, bind_assoc]

end LIFTRV32Sail.Sail_Bridge
