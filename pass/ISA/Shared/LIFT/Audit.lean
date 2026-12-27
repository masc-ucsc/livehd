/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# The axiom gate of LIFT's ISA-independent modules (`pass/ISA/Shared`)

Each line is `#audit_axioms` (`LeanSemanticPrimitives.Projection.AxiomGate`): it fails the build on
any axiom outside `propext`, `Classical.choice`, `Quot.sound`. A root of `.build-proj.sh`; nothing
imports it.
-/
import LIFT.Mem
import LIFT.Engine
import LIFT.EngineLog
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
import LIFT.Commit
import LIFT.Desc.Embed
import LIFT.Desc.Compose
import LIFT.Desc.Fixture.Toy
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
-- the logging run ends where the run ends (`EngineLog.lean`): for an engine with the contract, whenever
-- `logRun` returns, its view, stop and steps left are the reference's loop's
#audit_axioms LIFT.io_bind_ok
#audit_axioms LIFT.io_pure_ok
#audit_axioms LIFT.runN_succ
#audit_axioms LIFT.IsaEngine.SoundWith.logLoop_eq
#audit_axioms LIFT.IsaEngine.SoundWith.logRun_eq
#audit_axioms LIFT.IsaEngine.SoundWith.logRun_load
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
-- the 64-bit machine forms (`W64`): the sign extension of a 32-bit word, the signed compare, the shifts, the
-- sign extension by two shifts, and the high products from the four products of the 32-bit halves
#audit_axioms LIFT.ISem.W64.sx_eq
#audit_axioms LIFT.ISem.W64.slt_eq
#audit_axioms LIFT.ISem.W64.ashr_eq
#audit_axioms LIFT.ISem.W64.shl_eq
#audit_axioms LIFT.ISem.W64.shr_eq
#audit_axioms LIFT.ISem.W64.sext_eq
#audit_axioms LIFT.ISem.W64.mulhuu_toNat
#audit_axioms LIFT.ISem.W64.mulhuu_eq
#audit_axioms LIFT.ISem.W64.mulhsu_eq
#audit_axioms LIFT.ISem.W64.mulhss_eq
#audit_axioms LIFT.ISem.setWidth_signExtend_of_le
#audit_axioms LIFT.ISem.signExtend_signExtend_of_le
#audit_axioms LIFT.ISem.compileE_sound
-- a CSR write at a literal number compiles when the target makes it (`FIface.wrCsr`): the literal is the number
#audit_axioms LIFT.ISem.Expr.litBits?_eval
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
-- the commit level (`Commit.lean`, milestone M3c, instance B): one instruction's three events from a
-- fetch state, a reference's run refines a profile's commit spec and its stream is the reference's
-- commit records, the certificate's words read back, the memory hypothesis (records answered by a
-- memory obey its environment, on the spec's events and on the certificate's words; the CSR reports'
-- words read back, four per CSR)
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
#audit_axioms LIFT.Commit.Csr.ofInts_ints
#audit_axioms LIFT.Commit.flatMap_ints_drop
#audit_axioms LIFT.Commit.csrs_ofInts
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
-- the ISA description format (`Desc/`): ISem+ embeds ISem with its meaning and sorts kept (`Desc/Embed.lean`)
#audit_axioms LIFT.Desc.embedEnv_get
#audit_axioms LIFT.Desc.Val.asBv_bv
#audit_axioms LIFT.Desc.Val.asBool_bool
#audit_axioms LIFT.Desc.embedE_eval
#audit_axioms LIFT.Desc.embedS_exec
#audit_axioms LIFT.Desc.embedS_run
#audit_axioms LIFT.Desc.varIdx_get
#audit_axioms LIFT.Desc.embedE_ty
#audit_axioms LIFT.Desc.isemDecls_x
#audit_axioms LIFT.Desc.isemDecls_csr
#audit_axioms LIFT.Desc.isemDecls_mem
#audit_axioms LIFT.Desc.isemDecls_xret
#audit_axioms LIFT.Desc.isemDecls_causes
#audit_axioms LIFT.Desc.isemDecls_pcw
#audit_axioms LIFT.Desc.isemDecls_tvw
#audit_axioms LIFT.Desc.embedS_wt
-- the meaning (`Desc/Meaning.lean`): the reference engine has the contract; the trace's run is the run
#audit_axioms LIFT.Desc.IsaDesc.run_eq_runN
#audit_axioms LIFT.Desc.IsaDesc.engine_sound
#audit_axioms LIFT.Desc.IsaDesc.traceLoop_run
-- the text form (`Desc/Text.lean`): a rendered text reads as its characters
#audit_axioms LIFT.Desc.IsaDesc.parse?_render
#audit_axioms LIFT.Desc.Module.parse?_render
-- composing a module without hooks keeps the base's step and run (`Desc/Compose.lean`)
#audit_axioms LIFT.Desc.PExpr.eval_agree
#audit_axioms LIFT.Desc.PArgs.eval_agree
#audit_axioms LIFT.Desc.PStmt.exec_agree
#audit_axioms LIFT.Desc.applyUpds_agree
#audit_axioms LIFT.Desc.PStmt.exec_cause
#audit_axioms LIFT.Desc.IsaDesc.refFaults_nil
#audit_axioms LIFT.Desc.IsaDesc.WF.closed
#audit_axioms LIFT.Desc.IsaDesc.ctl_illegal
#audit_axioms LIFT.Desc.IsaDesc.ctl_fault
#audit_axioms LIFT.Desc.IsaDesc.ctl_vector
#audit_axioms LIFT.Desc.IsaDesc.ctl_entry
#audit_axioms LIFT.Desc.IsaDesc.ctl_hook
#audit_axioms LIFT.Desc.find?_congr'
#audit_axioms LIFT.Desc.find?_append_of_any
#audit_axioms LIFT.Desc.refBase_agree
#audit_axioms LIFT.Desc.refCall_agree
#audit_axioms LIFT.Desc.refIface_agree
#audit_axioms LIFT.Desc.best_mem
#audit_axioms LIFT.Desc.decodeWord_compose
#audit_axioms LIFT.Desc.faultCause_declared
#audit_axioms LIFT.Desc.cause?_compose
#audit_axioms LIFT.Desc.trapEnter_compose
#audit_axioms LIFT.Desc.refIface_faults
#audit_axioms LIFT.Desc.commit_compose
#audit_axioms LIFT.Desc.execute_compose
#audit_axioms LIFT.Desc.compose_step
#audit_axioms LIFT.Desc.compose_run
-- the toy fixtures, decided in the kernel (`Desc/Fixture/Toy.lean`): well-formed, the extension fits and
-- composes well-formed, the clashing module's one fault, the programs' exit codes with and without the
-- extension, and each text form reads back
#audit_axioms LIFT.Desc.Fixture.toy_wf
#audit_axioms LIFT.Desc.Fixture.toyMac_ok
#audit_axioms LIFT.Desc.Fixture.toyWithMac_wf
#audit_axioms LIFT.Desc.Fixture.toyClash_faults
#audit_axioms LIFT.Desc.Fixture.toy_exits
#audit_axioms LIFT.Desc.Fixture.toyWithMac_exits
#audit_axioms LIFT.Desc.Fixture.toy_text
#audit_axioms LIFT.Desc.Fixture.toyMac_text
#audit_axioms LIFT.Desc.Fixture.toyClash_text
