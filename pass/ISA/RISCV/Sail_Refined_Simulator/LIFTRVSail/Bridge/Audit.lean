/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# The bridge's axiom gate (`Arch` = Sail on ClassI, milestone M2.4; with M, G2 and M4)

Built by lake (`lake build LIFTRVSail.Bridge.Audit`): the bridge imports Sail's model. Each line
fails the build on any axiom beyond `propext`, `Classical.choice` and `Quot.sound`
(`Projection/AxiomGate`): no proof gap and no native evaluation.
-/
import LIFTRVSail.Bridge.Run
import LIFTRVSail.Bridge.FastSail
import LIFTRVSail.Bridge.Reset
import LIFTRVSail.Bridge.OracleStart
import LIFTRVSail.Bridge.EndToEnd
import LIFTRVSail.Bridge.ISemSailTerms
import LIFTRVSail.Bridge.ClassIM
import LeanSemanticPrimitives.Projection.AxiomGate

-- the relation and its register writes
#audit_axioms LIFTRVSail.Bridge.Rel.rX_bits
#audit_axioms LIFTRVSail.Bridge.Rel.wX
#audit_axioms LIFTRVSail.Bridge.Rel.setReg
#audit_axioms LIFTRVSail.Bridge.wX_eq
#audit_axioms LIFTRVSail.Bridge.rX_eq
#audit_axioms LIFTRVSail.Bridge.to_bits_truncate_eq
-- memory
#audit_axioms LIFTRVSail.Bridge.readBytes_eq
#audit_axioms LIFTRVSail.Bridge.writeBytes_eq
#audit_axioms LIFTRVSail.Bridge.Rel.within_phys_mem
#audit_axioms LIFTRVSail.Bridge.Rel.mem_read
#audit_axioms LIFTRVSail.Bridge.Rel.mem_write_value
#audit_axioms LIFTRVSail.Bridge.Rel.vmem_read
#audit_axioms LIFTRVSail.Bridge.Rel.vmem_write
-- the decoder
#audit_axioms LIFTRVSail.Bridge.ext_decode_eq
-- the instructions
#audit_axioms LIFTRVSail.Bridge.exec_UTYPE
#audit_axioms LIFTRVSail.Bridge.exec_ITYPE
#audit_axioms LIFTRVSail.Bridge.exec_SHIFTIOP
#audit_axioms LIFTRVSail.Bridge.exec_RTYPE
#audit_axioms LIFTRVSail.Bridge.exec_JAL
#audit_axioms LIFTRVSail.Bridge.exec_JALR
#audit_axioms LIFTRVSail.Bridge.exec_BTYPE
#audit_axioms LIFTRVSail.Bridge.exec_FENCE
#audit_axioms LIFTRVSail.Bridge.exec_LOAD
#audit_axioms LIFTRVSail.Bridge.exec_STORE
#audit_axioms LIFTRVSail.Bridge.exec_classI
-- Sail's generated top-level loop (total since the backend patch 0002): its fuel, its start
#audit_axioms LIFTRVSail.Bridge.loop_while_succ
#audit_axioms LIFTRVSail.Bridge.whileFuelM_add
#audit_axioms LIFTRVSail.Bridge.loop_while_add
#audit_axioms LIFTRVSail.Bridge.loop_eq
#audit_axioms LIFTRVSail.Bridge.loop_prefix
-- the step and the run
#audit_axioms LIFTRVSail.Bridge.Rel.fetch
#audit_axioms LIFTRVSail.Bridge.Rel.tick_clock
#audit_axioms LIFTRVSail.Bridge.try_step_eq
#audit_axioms LIFTRVSail.Bridge.arch_try_step
#audit_axioms LIFTRVSail.Bridge.loopBody_eq
#audit_axioms LIFTRVSail.Bridge.arch_eq_sail_on_classI
#audit_axioms LIFTRVSail.Bridge.sail_loop_on_classI
-- milestone M2: Fast equals Sail's model on ClassI (M2.3 composed with M2.4)
#audit_axioms LIFTRVSail.Bridge.archRunN_agree
#audit_axioms LIFTRVSail.Bridge.fast_eq_sail_on_classI
-- milestone M2.5: every engine with the contract equals Sail's model on ClassI, and its two instances
#audit_axioms LIFTRVSail.Bridge.engine_eq_sail_on_classI
#audit_axioms LIFTRVSail.Bridge.fastEngine_eq_sail_on_classI
#audit_axioms LIFTRVSail.Bridge.archEngine_eq_sail_on_classI
-- the start: Sail's start sequence and Arch.init give related states
#audit_axioms LIFTRVSail.Bridge.bind_writeReg
#audit_axioms LIFTRVSail.Bridge.bind_readReg_of
#audit_axioms LIFTRVSail.Bridge.sail_model_init_eq
#audit_axioms LIFTRVSail.Bridge.config_is_valid_eq
#audit_axioms LIFTRVSail.Bridge.reset_misa_eq
#audit_axioms LIFTRVSail.Bridge.intRange_loop
#audit_axioms LIFTRVSail.Bridge.reset_pmp_eq
#audit_axioms LIFTRVSail.Bridge.startSeq_rel
-- the oracle's own start state: its registers, its memory with the whole RAM filled
#audit_axioms LIFTRVSail.Bridge.initRegs_atReset
#audit_axioms LIFTRVSail.Bridge.initMem_eq
#audit_axioms LIFTRVSail.Bridge.initMem_ram
#audit_axioms LIFTRVSail.Bridge.oracle_start_rel
-- end to end: from a program image, every engine (and lift_run's selected one) equals Sail's model on ClassI
#audit_axioms LIFTRVSail.Bridge.engine_eq_sail_from_image
#audit_axioms LIFTRVSail.Bridge.lift_eq_sail_from_image
-- milestone G2, the bridge through ISem: Sail's state as an ISem state, the simulation theorem for
-- every term (ISemSail.lean)
#audit_axioms LIFTRVSail.Bridge.Rel.sail_pc
#audit_axioms LIFTRVSail.Bridge.Rel.sail_npc
#audit_axioms LIFTRVSail.Bridge.Rel.sail_rdReg
#audit_axioms LIFTRVSail.Bridge.Rel.sail_rdCsr_misa
#audit_axioms LIFTRVSail.Bridge.Rel.sail_rdMem
#audit_axioms LIFTRVSail.Bridge.Rel.sail_wrMem
#audit_axioms LIFTRVSail.Bridge.arch_rdMem
#audit_axioms LIFTRVSail.Bridge.arch_wrMem
#audit_axioms LIFTRVSail.Bridge.sailSim
#audit_axioms LIFTRVSail.Bridge.sail_sim
#audit_axioms LIFTRVSail.Bridge.sail_sim_run
-- the bridge's rewriting lemmas for Sail (ISemSailReify.lean)
#audit_axioms LIFTRVSail.Bridge.sail_bind_apply
#audit_axioms LIFTRVSail.Bridge.sail_shift_right_arith32
#audit_axioms LIFTRVSail.Bridge.sail_shift_bits_right_arith32
#audit_axioms LIFTRVSail.Bridge.Rel.update_elp_state
#audit_axioms LIFTRVSail.Bridge.Rel.vmem_read_ok
#audit_axioms LIFTRVSail.Bridge.Rel.vmem_write_ok
#audit_axioms LIFTRVSail.Bridge.MemOK.urem_beq
-- Sail's execute is each term run on Sail (generated, 46 cases), and Arch = Sail on the 46 kinds,
-- M included (ISemSailTerms.lean)
#audit_axioms LIFTRVSail.Bridge.sail_semOf_sound
#audit_axioms LIFTRVSail.Bridge.semOf_csrs
#audit_axioms LIFTRVSail.Bridge.semOf_accessOK
#audit_axioms LIFTRVSail.Bridge.exec_isem
#audit_axioms LIFTRVSail.Bridge.mKind_semOf
#audit_axioms LIFTRVSail.Bridge.exec_M
#audit_axioms LIFTRVSail.Bridge.classI_semOf
#audit_axioms LIFTRVSail.Bridge.exec_classI_isem
-- the step and run theorems once for any steps with their facts (StepOK, StepSound, RunOf): the
-- ClassI theorems above are their instances (Step.lean, Run.lean, FastSail.lean, EndToEnd.lean)
#audit_axioms LIFTRVSail.Bridge.side_of_mem
#audit_axioms LIFTRVSail.Bridge.StepI.toStepOK
#audit_axioms LIFTRVSail.Bridge.run_hart_active_of
#audit_axioms LIFTRVSail.Bridge.arch_try_step_of
#audit_axioms LIFTRVSail.Bridge.try_step_of
#audit_axioms LIFTRVSail.Bridge.MemSide.preExec
#audit_axioms LIFTRVSail.Bridge.stepResult_htif_of
#audit_axioms LIFTRVSail.Bridge.stepI_sound
#audit_axioms LIFTRVSail.Bridge.arch_driverStep_of
#audit_axioms LIFTRVSail.Bridge.loopBody_of
#audit_axioms LIFTRVSail.Bridge.ClassIRun.runOf
#audit_axioms LIFTRVSail.Bridge.RunOf.mono
#audit_axioms LIFTRVSail.Bridge.arch_eq_sail_on_of
#audit_axioms LIFTRVSail.Bridge.sail_loop_on_of
#audit_axioms LIFTRVSail.Bridge.archRunN_agree_of
#audit_axioms LIFTRVSail.Bridge.engine_eq_sail_on_of
#audit_axioms LIFTRVSail.Bridge.engine_eq_sail_from_image_of
#audit_axioms LIFTRVSail.Bridge.lift_eq_sail_from_image_of
-- milestone M4, M in the step and run theorems: the class ClassI and M, its step, run, engines and
-- end to end (ClassIM.lean)
#audit_axioms LIFTRVSail.Bridge.classI_classIM
#audit_axioms LIFTRVSail.Bridge.exec_M_nextPC
#audit_axioms LIFTRVSail.Bridge.exec_M_htif
#audit_axioms LIFTRVSail.Bridge.mKind_of_classIM
#audit_axioms LIFTRVSail.Bridge.exec_classIM
#audit_axioms LIFTRVSail.Bridge.exec_nextPC_even_classIM
#audit_axioms LIFTRVSail.Bridge.exec_htif_classIM
#audit_axioms LIFTRVSail.Bridge.decode_mulOK
#audit_axioms LIFTRVSail.Bridge.decode_MUL_mKind
#audit_axioms LIFTRVSail.Bridge.StepI.toStepIM
#audit_axioms LIFTRVSail.Bridge.StepIM.side
#audit_axioms LIFTRVSail.Bridge.StepIM.nextPC_even
#audit_axioms LIFTRVSail.Bridge.StepIM.toStepOK
#audit_axioms LIFTRVSail.Bridge.arch_try_step_classIM
#audit_axioms LIFTRVSail.Bridge.try_step_eq_classIM
#audit_axioms LIFTRVSail.Bridge.stepResult_htif_classIM
#audit_axioms LIFTRVSail.Bridge.stepIM_sound
#audit_axioms LIFTRVSail.Bridge.ClassIRun.toClassIMRun
#audit_axioms LIFTRVSail.Bridge.arch_eq_sail_on_classIM
#audit_axioms LIFTRVSail.Bridge.sail_loop_on_classIM
#audit_axioms LIFTRVSail.Bridge.engine_eq_sail_on_classIM
#audit_axioms LIFTRVSail.Bridge.fastEngine_eq_sail_on_classIM
#audit_axioms LIFTRVSail.Bridge.archEngine_eq_sail_on_classIM
#audit_axioms LIFTRVSail.Bridge.fast_eq_sail_on_classIM
#audit_axioms LIFTRVSail.Bridge.engine_eq_sail_from_image_classIM
#audit_axioms LIFTRVSail.Bridge.lift_eq_sail_from_image_classIM
