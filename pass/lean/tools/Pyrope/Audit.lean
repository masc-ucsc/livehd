/-
  Axiom gate of the Pyrope library: every theorem uses only `propext`, `Classical.choice` and
  `Quot.sound`. `#audit_axioms` (`Projection.AxiomGate`) fails the build on anything else, so a
  `sorry`, a `native_decide` or a new axiom under any theorem here stops the build.
-/
import LeanSemanticPrimitives.Projection.AxiomGate
import Pyrope.Model
import Pyrope.Window
import Pyrope.Token
import Pyrope.Hops
import Pyrope.Atomic
import Pyrope.Arch
import Pyrope.ArchLIFT
import Pyrope.Progress
import Pyrope.Bits
import Pyrope.Refines

-- Model.lean
#audit_axioms Pyrope.Model.after_unique
#audit_axioms Pyrope.Model.goal_of_after
#audit_axioms Pyrope.Model.after_succ
#audit_axioms Pyrope.Model.inv_after
#audit_axioms Pyrope.Model.goal_of_inv
#audit_axioms Pyrope.Model.goal_of_reset_inv
#audit_axioms Pyrope.Model.inv_of_reset
#audit_axioms Pyrope.Model.at_reset
#audit_axioms Pyrope.Model.inv_from_reset

-- Window.lean
#audit_axioms Pyrope.Model.evsFrom_le
#audit_axioms Pyrope.Model.evsFrom_succ
#audit_axioms Pyrope.Model.window_refines
#audit_axioms Pyrope.Model.window_upTo
#audit_axioms Pyrope.Model.window_valid
#audit_axioms Pyrope.Model.catFrom_le
#audit_axioms Pyrope.Model.catFrom_succ
#audit_axioms Pyrope.Model.annot_window
#audit_axioms Pyrope.Model.map_catFrom
#audit_axioms Pyrope.Model.catFrom_congr

-- Token.lean
#audit_axioms Pyrope.Token.fifo_en_enter
#audit_axioms Pyrope.Token.fifo_en_leave
#audit_axioms Pyrope.Token.fifo_en_drop
#audit_axioms Pyrope.Token.fifo_out_enter
#audit_axioms Pyrope.Token.fifo_out_leave
#audit_axioms Pyrope.Token.fifo_out_drop
#audit_axioms Pyrope.Token.fifo_δ_enter
#audit_axioms Pyrope.Token.fifo_δ_leave
#audit_axioms Pyrope.Token.fifo_δ_drop
#audit_axioms Pyrope.Token.conserve
#audit_axioms Pyrope.Token.gone_prefix
#audit_axioms Pyrope.Token.left_sublist_gone
#audit_axioms Pyrope.Token.left_sublist
#audit_axioms Pyrope.Token.run_length
#audit_axioms Pyrope.Token.fifo_over_en
#audit_axioms Pyrope.Token.fifo_over_δ
#audit_axioms Pyrope.Token.fifo_cycle
#audit_axioms Pyrope.Token.fifoNext_length
#audit_axioms Pyrope.Token.enteredOf_append
#audit_axioms Pyrope.Token.goneOf_append
#audit_axioms Pyrope.Token.leftOf_append
#audit_axioms Pyrope.Token.enteredOf_cycle
#audit_axioms Pyrope.Token.leftOf_cycle
#audit_axioms Pyrope.Token.goneOf_cycle
#audit_axioms Pyrope.Token.order_window
#audit_axioms Pyrope.Token.order_run
#audit_axioms Pyrope.Token.gone_left
#audit_axioms Pyrope.Token.stage_cycle
#audit_axioms Pyrope.Token.stage_run
#audit_axioms Pyrope.Token.stage_here
#audit_axioms Pyrope.Token.tagged_en_enter
#audit_axioms Pyrope.Token.tagged_en_leave
#audit_axioms Pyrope.Token.tagged_en_drop
#audit_axioms Pyrope.Token.tagged_out_enter
#audit_axioms Pyrope.Token.tagged_out_leave
#audit_axioms Pyrope.Token.tagged_out_drop
#audit_axioms Pyrope.Token.tagged_δ_enter
#audit_axioms Pyrope.Token.tagged_δ_leave
#audit_axioms Pyrope.Token.tagged_δ_drop
#audit_axioms Pyrope.Token.upd_same
#audit_axioms Pyrope.Token.upd_ne
#audit_axioms Pyrope.Token.tag_step
#audit_axioms Pyrope.Token.tag_proj
#audit_axioms Pyrope.Token.tagged_over_en
#audit_axioms Pyrope.Token.tagged_over_δ
#audit_axioms Pyrope.Token.tag_cycle
#audit_axioms Pyrope.Token.tag_run

-- Hops.lean
#audit_axioms Pyrope.Hops.chain_sublist
#audit_axioms Pyrope.Hops.chain_conserve
#audit_axioms Pyrope.Hops.two_run

-- Atomic.lean
#audit_axioms Pyrope.Atomic.seqOut_append
#audit_axioms Pyrope.Atomic.seqState_append
#audit_axioms Pyrope.Atomic.atomic_refines
#audit_axioms Pyrope.Atomic.atomic_run
#audit_axioms Pyrope.Atomic.retired_left
#audit_axioms Pyrope.Atomic.pipe_run

-- Arch.lean
#audit_axioms Pyrope.Arch.Isa.trace_succ
#audit_axioms Pyrope.Arch.arch_refines
#audit_axioms Pyrope.Arch.arch_run

-- ArchLIFT.lean
#audit_axioms Pyrope.Arch.runN_succ_some
#audit_axioms Pyrope.Arch.runN_succ_stop
#audit_axioms Pyrope.Arch.trace_some
#audit_axioms Pyrope.Arch.trace_stop
#audit_axioms Pyrope.Arch.runN_ofRef
#audit_axioms Pyrope.Arch.arch_run_ref

-- Progress.lean
#audit_axioms Pyrope.Progress.waitExec_refines
#audit_axioms Pyrope.Progress.done_mem
#audit_axioms Pyrope.Progress.free_done
#audit_axioms Pyrope.Progress.helpfulCount_all
#audit_axioms Pyrope.Progress.within
#audit_axioms Pyrope.Progress.eventually
#audit_axioms Pyrope.Progress.helpfulCount_eq
#audit_axioms Pyrope.Progress.countFrom_le_succ
#audit_axioms Pyrope.Progress.countFrom_mono
#audit_axioms Pyrope.Progress.within_ready
#audit_axioms Pyrope.Progress.eventually_ready

-- Bits.lean
#audit_axioms Pyrope.Bits.bv1_cases
#audit_axioms Pyrope.Bits.bv2_cases
#audit_axioms Pyrope.Bits.bv_zext_self
#audit_axioms Pyrope.Bits.one_or
#audit_axioms Pyrope.Bits.or_one
#audit_axioms Pyrope.Bits.zero_and
#audit_axioms Pyrope.Bits.and_zero
#audit_axioms Pyrope.Bits.one_and
#audit_axioms Pyrope.Bits.and_one

-- Refines.lean
#audit_axioms Pyrope.Refines.cycle_ok
#audit_axioms Pyrope.Refines.refines_run
#audit_axioms Pyrope.Refines.refines_prefix
#audit_axioms Pyrope.Refines.lagNext_ne_nil
#audit_axioms Pyrope.Refines.lagNext_head
#audit_axioms Pyrope.Refines.within_run
#audit_axioms Pyrope.Refines.within_eventually
#audit_axioms Pyrope.Refines.within_zero
#audit_axioms Pyrope.Refines.tag_cycle
#audit_axioms Pyrope.Refines.tag_run
#audit_axioms Pyrope.Refines.tag_prefix
