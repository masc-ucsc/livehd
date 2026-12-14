/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# The axiom gate of LIFT's ISA-independent modules (`pass/ISA/Shared`)

Each line is `#audit_axioms` (`LeanSemanticPrimitives.Projection.AxiomGate`): it fails the build on
any axiom outside `propext`, `Classical.choice`, `Quot.sound`. A root of `.build-proj.sh`; nothing
imports it.
-/
import LIFT.Mem
import LIFT.Engine
import LIFT.Engine_Core_Instance
import LIFT.ISem
import LIFT.ISemOps
import LIFT.ISemReify
import LIFT.ISemSim
import LIFT.ISemBridge
import LIFT.ISemCompile
import LIFT.ISemGen
import LIFT.RTL
import LIFT.RTLLive
import LIFT.RTLToy
import LIFT.Commit
import LIFT.CommitToy
import LIFT.CommitToyInterp
import LIFT.CommitToyRTL
import LeanSemanticPrimitives.Projection.AxiomGate

#audit_axioms LIFT.Mem.write_same
#audit_axioms LIFT.Mem.write_other
-- the engine interface (`Engine.lean`): a run from a step that commutes with `view` is the
-- reference's run; what follows from the contract; the selector
#audit_axioms LIFT.runByStep_view
#audit_axioms LIFT.IsaEngine.ofStep_sound
#audit_axioms LIFT.IsaEngine.SoundWith.run_load
#audit_axioms LIFT.IsaEngine.SoundWith.agree
#audit_axioms LIFT.select_mem
-- the engine as a core engine (`Sim.Engine_Core`): the contract gives the core's, with exact stops
#audit_axioms LIFT.IsaRef.runN_one_stop
#audit_axioms LIFT.IsaEngine.SoundWith.toEngineCore
#audit_axioms LIFT.IsaEngine.SoundWith.halts_as
-- `ISem`, the instruction-semantics IR (`ISem.lean`), and Sail's spellings of its operators
-- (`ISemOps.lean`)
#audit_axioms LIFT.ISem.Env.get_cons_here
#audit_axioms LIFT.ISem.Env.get_cons_there
#audit_axioms LIFT.ISem.Stmt.run_eq
#audit_axioms LIFT.ISem.Stmt.exec_noTrap
#audit_axioms LIFT.ISem.ofBool_beq_one
#audit_axioms LIFT.ISem.extractLsb'_beq_one
#audit_axioms LIFT.ISem.getElem!_eq_getLsbD'
#audit_axioms LIFT.ISem.decide_toInt_ge
#audit_axioms LIFT.ISem.decide_toNat_ge
#audit_axioms LIFT.ISem.decide_toInt_lt
#audit_axioms LIFT.ISem.decide_toNat_lt
#audit_axioms LIFT.ISem.toNat_mod_beq_zero
#audit_axioms LIFT.ISem.sail_shift_right_arith
#audit_axioms LIFT.ISem.setWidth_ofInt_of_le
#audit_axioms LIFT.ISem.ofInt_mul_toInt_lo
#audit_axioms LIFT.ISem.ofInt_mul_toInt_hi
#audit_axioms LIFT.ISem.ofInt_mul_toInt_toNat_hi
#audit_axioms LIFT.ISem.ofInt_mul_toNat_hi
#audit_axioms LIFT.ISem.ofInt_neg_one
-- milestone G2: the simulation theorem, once for every term (`ISemSim.lean`): under a simulation
-- between two interfaces, expressions agree and a run keeps the relation with the same outcome
#audit_axioms LIFT.ISem.Expr.eval_sim
#audit_axioms LIFT.ISem.Stmt.exec_sim
#audit_axioms LIFT.ISem.Stmt.run_sim
-- milestone G3: the compiler from terms to machine-word code (`ISemCompile.lean`): one lemma per
-- operator (the word's value is the operation on the values), and the theorem, once for every term:
-- when the code returns, the term run on the view gives the same outcome and the view of the state
#audit_axioms LIFT.ISem.WK.abs_ofBV
#audit_axioms LIFT.ISem.WK.low2_abs
#audit_axioms LIFT.ISem.WK.low1_abs
#audit_axioms LIFT.ISem.WK.full2_abs
#audit_axioms LIFT.ISem.WK.cmp_abs
#audit_axioms LIFT.ISem.WK.shift_abs
#audit_axioms LIFT.ISem.WK.zext_abs
#audit_axioms LIFT.ISem.WK.sext_abs
#audit_axioms LIFT.ISem.WK.extract_abs
#audit_axioms LIFT.ISem.WK.concat_abs
#audit_axioms LIFT.ISem.WK.ofBool_abs
#audit_axioms LIFT.ISem.WK.bit_abs
#audit_axioms LIFT.ISem.sext32_eq
#audit_axioms LIFT.ISem.ashr32_eq
#audit_axioms LIFT.ISem.slt32_eq
#audit_axioms LIFT.ISem.mulhss32_eq
#audit_axioms LIFT.ISem.mulhsu32_eq
#audit_axioms LIFT.ISem.mulhuu32_eq
#audit_axioms LIFT.ISem.compileE_sound
#audit_axioms LIFT.ISem.compileS_sound
#audit_axioms LIFT.ISem.compileRun_sound
-- the code in continuation style (each branch ends in a continuation, no outcome or state built where
-- branches join) is the direct code with its continuations, for every term
#audit_axioms LIFT.ISem.compileK_eq
#audit_axioms LIFT.ISem.compileRunK_eq
-- the fields' forms (the engine's promise about a field's word, the theorems' hypothesis `REnv.Holds`):
-- a sign-extended immediate is used as it is, an upper immediate in place is or-ed with its low part
#audit_axioms LIFT.ISem.WK.sextS_abs
#audit_axioms LIFT.ISem.WK.concatS_abs
#audit_axioms LIFT.ISem.REnv.Holds.get
#audit_axioms LIFT.ISem.REnv.absF_get
#audit_axioms LIFT.ISem.sextVar?_some
#audit_axioms LIFT.ISem.shlVar?_some
-- the RTL link (`RTL.lean`, milestone M3a): an engine with the contract has the reference's events;
-- the model's refinement from one obligation per step; an engine's streams equal a design's that
-- passes its refinement-map check (verdicts of any route, fp verdicts), as a prefix, and its results
#audit_axioms LIFT.IsaEngine.SoundWith.exec_eq
#audit_axioms LIFT.runByStep_succ
#audit_axioms LIFT.IsaRef.exec_refines
-- the reference's own record (milestone M3b): induction over it, its map, the run's events and
-- streams as the record, and a map of the reference's runs through a spec refinement
#audit_axioms LIFT.IsaRef.trace_induct
#audit_axioms LIFT.IsaRef.trace_map
#audit_axioms LIFT.IsaRef.exec_upTo
#audit_axioms LIFT.IsaRef.exec_annot
#audit_axioms LIFT.IsaRef.exec_stream
#audit_axioms LIFT.IsaRef.exec_map
#audit_axioms LIFT.fast_rtl_streams_any
#audit_axioms LIFT.fast_rtl_streams
#audit_axioms LIFT.fast_rtl_prefix
#audit_axioms LIFT.fast_rtl_result
-- progress (`RTLLive.lean`, milestone M3b): Kahn's argument on a confluent spec, and under the
-- environment's justice the design shows every event of the engine's run (a prefix of its streams)
#audit_axioms LIFT.Live.chan_append
#audit_axioms LIFT.Live.run_move_front
#audit_axioms LIFT.Live.live
#audit_axioms LIFT.fast_rtl_live_any
#audit_axioms LIFT.fast_rtl_live
-- the toy instance (`RTLToy.lean`, M3a's self-test): the engine's contract, the toy spec certificate's
-- step evaluated in the kernel, the model's refinement and environment, the start from the map's
-- init, and `fast_rtl_streams` at the toy spec
#audit_axioms LIFT.RTLToy.ctrEngine_sound
#audit_axioms LIFT.RTLToy.ctr_interp
#audit_axioms LIFT.RTLToy.ctr_spec
#audit_axioms LIFT.RTLToy.ctr_refines
#audit_axioms LIFT.RTLToy.ctr_obeys
#audit_axioms LIFT.RTLToy.ctr_start
#audit_axioms LIFT.RTLToy.rtl_streams
-- the commit level (`Commit.lean`, milestone M3c, instance B): one instruction's three events from a
-- fetch state, a reference's run refines a profile's commit spec and its stream is the reference's
-- commit records, the certificate's words read back, the memory hypothesis (records answered by a
-- memory obey its environment, on the spec's events and on the certificate's words)
#audit_axioms LIFT.Commit.setWidth_setWidth_le
#audit_axioms LIFT.Commit.insn_step
#audit_axioms LIFT.Commit.View.cref_runN
#audit_axioms LIFT.Commit.View.cref_trace
#audit_axioms LIFT.Commit.View.cref_trace_recs
#audit_axioms LIFT.Commit.View.cengine_sound
#audit_axioms LIFT.Commit.View.step_of
#audit_axioms LIFT.Commit.View.cref_step
#audit_axioms LIFT.Commit.View.refines
#audit_axioms LIFT.Commit.View.annot
#audit_axioms LIFT.Commit.View.stream
#audit_axioms LIFT.Commit.ofInts_ints
#audit_axioms LIFT.Commit.envMemH_push
#audit_axioms LIFT.Commit.MemIf.after_append
#audit_axioms LIFT.Commit.MemIf.recsOK_append
#audit_axioms LIFT.Commit.MemIf.afterRecs_append
#audit_axioms LIFT.Commit.MemIf.after_events
#audit_axioms LIFT.Commit.MemIf.obeysA_recs
#audit_axioms LIFT.Commit.encEnv_push
#audit_axioms LIFT.Commit.obeysA_encEnv
#audit_axioms LIFT.Commit.events_ne_idle
#audit_axioms LIFT.Commit.envMem_eq
#audit_axioms LIFT.Commit.envInts_eq
-- through a certificate of the commit spec (`hP` and `hEP` of `fast_rtl_streams`, once per profile)
#audit_axioms LIFT.Commit.View.step_ofC
#audit_axioms LIFT.Commit.View.cstepC
#audit_axioms LIFT.Commit.View.refinesC
#audit_axioms LIFT.Commit.View.annotC
#audit_axioms LIFT.Commit.View.streamC
#audit_axioms LIFT.Commit.View.obeysC
-- the toy instance of the commit level (`CommitToy*.lean`, M3c's self-test): the toy reference's
-- engine contract, refinement and environment; C_toy evaluated in the kernel on every state; C_toy
-- refines the toy profile's commit spec; `fast_rtl_streams` at C_toy
#audit_axioms LIFT.CommitToy.toyEngine_sound
#audit_axioms LIFT.CommitToy.step_ok
#audit_axioms LIFT.CommitToy.refines
#audit_axioms LIFT.CommitToy.recsOK
#audit_axioms LIFT.CommitToy.obeys
#audit_axioms LIFT.CommitToy.fin3_all
#audit_axioms LIFT.CommitToy.fin4_all
#audit_axioms LIFT.CommitToy.toy_interp
#audit_axioms LIFT.CommitToy.mkSt_eq
#audit_axioms LIFT.CommitToy.toy_spec
#audit_axioms LIFT.CommitToy.oneToOne
#audit_axioms LIFT.CommitToy.hstep
#audit_axioms LIFT.CommitToy.toy_start
#audit_axioms LIFT.CommitToy.rtl_streams
