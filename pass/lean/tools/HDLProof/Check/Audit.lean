/-
  Axiom audit for the proof tools (HDLProof, pass/lean/tools).

  The same gate as `Projection/Audit.lean`: every theorem a checker's verdict
  rests on must use only `propext`, `Classical.choice` and `Quot.sound`.
  `#audit_axioms` (`Projection.AxiomGate`) prints them in `#print axioms`'
  format (from its own walk of the declarations) and FAILS the build on
  anything else, so a `sorry` or a native axiom under an audited theorem stops
  the build. This is the last tools module the build
  script compiles; a new checker adds its soundness theorems here. -/

import LeanSemanticPrimitives.Projection.AxiomGate
import HDLProof.Sym.BvLit
import HDLProof.Sym.Conj
import HDLProof.Sym.ConjT
import HDLProof.Theory.Progress
import HDLProof.Check.RefMapRef
import HDLProof.Check.RefMapExec
import HDLProof.Check.RefMapWire
import HDLProof.Check.MooreOut
import HDLProof.Check.RefMapCausal
import HDLProof.Check.RefMapWireN
import HDLProof.Check.ProdRef
import HDLProof.Check.ProdRefWire
import HDLProof.Check.SpecLink
import HDLProof.Check.ResetAll
import HDLProof.Theory.DataIndep
import HDLProof.Theory.OutOK
import HDLProof.Sym.Closed
import HDLProof.Abstraction.Manifest
import HDLProof.Abstraction.Templates

namespace HDLProof

-- The symbolic evaluator, the wiring normal form it keeps uncut, the
-- LRAT-checked UNSAT, and the three checkers' reference-semantics theorems.
#audit_axioms Sym.symEval_sound
#audit_axioms Sym.eval_norm
#audit_axioms Sym.checkUnsat_sound
#audit_axioms Sym.runInvKOf_sound_ref
#audit_axioms Sym.stateVarT_rel
#audit_axioms Sym.runConjTOf_sound_ref

-- Refinement theory: Kahn determinism of a confluent channel spec, runs that
-- refine it, horizontal and vertical composition, progress under fairness.
#audit_axioms Theory.Spec.chan_agree
#audit_axioms Theory.Exec.upTo_valid
#audit_axioms Theory.PipelineRefinement.exec_refines
#audit_axioms Theory.compose
#audit_axioms Theory.Exec.map_refines
#audit_axioms Theory.SpecRefines.OneToOne.annot
#audit_axioms Theory.channel_progress
#audit_axioms Theory.helpful_bound

-- Refinement maps: the spec chain over a cycle's slots, and the check.
#audit_axioms Kit.rebuildS_rel
#audit_axioms Kit.ObsW.sym_sound
#audit_axioms Check.chainS_sound
#audit_axioms Check.runRefMapOf_sound
-- The spec's own facts: Moore and confluence of its channel events.
#audit_axioms Check.runSpecFactsOf_sound
-- The spec link: a hand-written spec model is the spec certificate's channel spec.
#audit_axioms Check.ME.sym_sound
#audit_axioms Check.runSpecLinkOf_sound
#audit_axioms Check.SpecLinkOK.exec_refines
#audit_axioms Check.SpecLinkChecked.ok
#audit_axioms Check.SpecLinkCheckedOn.ok
-- A checked refinement as a run of the channel spec; two of them composed; progress.
#audit_axioms Check.execOf_refines
#audit_axioms Check.implStream_eq
#audit_axioms Check.refmap_compose
#audit_axioms Check.refmap_progress
#audit_axioms Check.compose_of_facts
#audit_axioms Check.progress_of_facts
#audit_axioms Check.rm_denote
#audit_axioms Check.checked_parts
#audit_axioms Check.specFacts_checked
#audit_axioms Check.initAgree_of_same
#audit_axioms Check.start_of_facts
#audit_axioms Check.start_ref
#audit_axioms Check.refmap_compose_ref
#audit_axioms Check.refmap_progress_ref
-- The closed checks on every route (fp, ir, vc), and the results for verdicts of any route.
#audit_axioms Sym.Sim.stepper_sound
#audit_axioms Sym.runInvKOn_sound
#audit_axioms Check.runRefMapOn_parts
#audit_axioms Check.runSpecFactsOn_parts
#audit_axioms Check.RefMapChecked.passes
#audit_axioms Check.RefMapCheckedOn.passes
#audit_axioms Check.SpecFactsChecked.passes
#audit_axioms Check.SpecFactsCheckedOn.passes
#audit_axioms Check.passes_parts
#audit_axioms Check.specFacts_pass
#audit_axioms Check.start_any
#audit_axioms Check.refmap_compose_any
#audit_axioms Check.refmap_progress_any
-- A checked implementation composed with an executable model of the same spec (`Check.RefMapExec`):
-- from the checks' facts, in the reference semantics for verdicts of any route, for fp verdicts;
-- agreeing streams of comparable lengths.
#audit_axioms Check.refmap_compose_exec
#audit_axioms Check.refmap_compose_exec_any
#audit_axioms Check.refmap_compose_exec_ref
#audit_axioms Theory.PrefixAgree.isPrefix_of_length_le
#audit_axioms Theory.PrefixAgree.eq_of_length_eq
-- Wired products (`Theory.Wire`, `Check.RefMapWire`): two runs
-- wired at channel boundaries refine the wired product of their specs; circular assume-guarantee
-- with assumptions up to the previous cycle; two checked designs wired by one channel.
#audit_axioms Theory.wire_run
#audit_axioms Theory.proj_append
#audit_axioms Theory.Exec.wire_refines
#audit_axioms Theory.ag_induction
#audit_axioms Theory.wired_refines
#audit_axioms Check.proj_wireEvs
#audit_axioms Check.obs_at_slot
#audit_axioms Check.execR_refines
#audit_axioms Check.refmap_wire1
#audit_axioms Check.goodR_of_ag
#audit_axioms Check.asmBit_inConst
#audit_axioms Check.active_all
#audit_axioms Check.propBit_zero
#audit_axioms Check.obsW_whole
-- Spec refinement with outputs (`Theory.OutOK`): the outOK clause, what a
-- refined run presents.
#audit_axioms Theory.SpecRefinesO.annot_run
#audit_axioms Theory.SpecRefinesO.chan_run
#audit_axioms Theory.Exec.map_annot

-- The Moore-only spec facts: Moore and persistence, no confluence (a memory
-- spec); a run's refinement and its progress from them.
#audit_axioms Check.runSpecFactsMOf_sound
#audit_axioms Check.SpecFactsOK.toM
#audit_axioms Check.execOf_refines_m
#audit_axioms Check.progress_of_facts_m
#audit_axioms Check.SpecFactsMChecked.passes
#audit_axioms Check.SpecFactsMCheckedOn.passes
#audit_axioms Check.SpecFactsPass.toM
#audit_axioms Check.specFactsM_pass
#audit_axioms Check.refmap_progress_m_any
#audit_axioms Check.execR_refines_m
#audit_axioms Theory.channel_progress_p
-- The per-output Moore check with held inputs.
#audit_axioms Check.isMooreOut_sound
#audit_axioms Check.refOut_moore
-- Assumptions and guarantees over ports, in causal form: formulas over a cycle's
-- ports and the previous cycle's, the causal targets' soundness, and the results over ports.
#audit_axioms Kit.PF.sym_sound
#audit_axioms Kit.PF.bit_ren
#audit_axioms Kit.PF.bit_all
#audit_axioms Check.runRefMapOf_sound_c
#audit_axioms Check.passesC_parts
#audit_axioms Check.good_of_port
#audit_axioms Check.guar_causal
#audit_axioms Check.portsPR_inp
#audit_axioms Check.portsPR_out
#audit_axioms Kit.PF.renEq_bit
-- Wired products of N components (several wires): the theory, the certificate instance, and
-- the evaluated checks of a schedule and of a wire's two slots.
#audit_axioms Theory.prodN_run
#audit_axioms Theory.Exec.prodN_refines
#audit_axioms Theory.ag_inductionN
#audit_axioms Check.proj_sched
#audit_axioms Check.projN_none
#audit_axioms Check.schedEvs_def
#audit_axioms Check.execR_refines_f
#audit_axioms Check.refmap_wireN
#audit_axioms Check.wiresApart_of
#audit_axioms Check.schedBelow_of
#audit_axioms Check.BitE.renEq_bit
#audit_axioms Check.refOut_width
#audit_axioms Check.wordsOK_sound
#audit_axioms Check.wireCk_sound

-- The end-spec link: a guarded refinement with outputs and hiding internal events
-- (`Theory.Hide`), and the product check (`Check.ProdRef`): a wired product of spec certificates
-- refines an end-spec certificate.
#audit_axioms Theory.SpecRefinesOG.run_map
#audit_axioms Theory.Exec.presG
#audit_axioms Theory.Exec.mapG_refines
#audit_axioms Theory.Exec.mapG_annot
#audit_axioms Theory.Exec.mapG_annot_upTo
#audit_axioms Theory.hideA_flatMap
#audit_axioms Theory.Exec.mapG_htrace
#audit_axioms Check.ProdRefFacts.toRef
#audit_axioms Check.wireFS_sound
#audit_axioms Check.wireFS_obs
#audit_axioms Check.glueRunS_sound
#audit_axioms Check.eChainS_sound
#audit_axioms Check.compStepS_sound
#audit_axioms Check.runPR_parts
#audit_axioms Check.runProdRefOf_sound
#audit_axioms Check.ProdRefCheckedOn.passes
#audit_axioms Check.ProdRefPasses.facts
#audit_axioms Check.ProdRefPasses.toRef
#audit_axioms Check.prodRef_exec
#audit_axioms Check.schedPD_eq

-- A wired system through a product verdict (a system theorem's last step), and data
-- independence (a memory is the conjunction of its words).
#audit_axioms Check.wired_start
#audit_axioms Check.evsFrom_admitted
#audit_axioms Check.sched_admitted
#audit_axioms Check.wired_prodRef
#audit_axioms Check.evalGraphG_notin
#audit_axioms Check.wireOut_sound
#audit_axioms Check.piOf_wire
#audit_axioms Theory.memOK_iff_forall_wordOK
#audit_axioms Theory.memAfter_proj

-- A reset cycle returns every flop to its reset value (for a reset in the middle of a
-- transaction): the decided check of the certificate and what it gives on runs.
#audit_axioms Check.evalGraphG_src_node
#audit_axioms Check.pinLow_sound
#audit_axioms Check.resetAll_next
#audit_axioms Check.resetState_zero
#audit_axioms Check.refState_add
#audit_axioms Check.refState_after_reset
#audit_axioms Check.refOut_after_reset

-- A design's manifest (components, channels, wires): what the accepted checker gives.
#audit_axioms Abstraction.Manifest.chanFaults_nil
#audit_axioms Abstraction.Manifest.wireFaults_nil
#audit_axioms Abstraction.Manifest.check_sound
-- The template language's generic family: a coarser point allows what a finer one does.
#audit_axioms Abstraction.Templates.cap_mono
#audit_axioms Abstraction.Templates.bag_of_fifo
-- A start with free flops (the flops without a reset keep any value after a reset): the
-- conjunctive check and the refinement-map check from the start template, what the step proofs
-- share with the checks from one start, the route-free statement every verdict gives, and a
-- reset cycle on a design with flops without a reset.
#audit_axioms Sym.startT_holds
#audit_axioms Sym.startIn_stMatches
#audit_axioms Sym.startIn_full
#audit_axioms Sym.invT_all_of
#audit_axioms Sym.conjT_step_of
#audit_axioms Sym.runConjTOfS_sound
#audit_axioms Check.rm_step_of
#audit_axioms Check.rm_step_c_of
#audit_axioms Check.runRefMapOfS_sound
#audit_axioms Check.runRefMapOfS_sound_c
#audit_axioms Check.rm_denoteS
#audit_axioms Check.RefMapPasses.of_check
#audit_axioms Check.RefMapPasses.of_checkS
#audit_axioms Check.RefMapCheckedOnS.passes
#audit_axioms Check.resetFree_next
#audit_axioms Check.next_flopsW
#audit_axioms Check.reset_next_startIn
#audit_axioms Check.refState_after_reset_free

end HDLProof
