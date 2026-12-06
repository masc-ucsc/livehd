/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# The bridge's axiom gate (`Arch` = Sail on ClassI, milestone M2.4; with M, G2 and M4: devices, traps, CSR and system instructions)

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
import LIFTRVSail.Bridge.ClassIMD
import LIFTRVSail.Bridge.ClassIMT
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
-- milestone M4, device accesses: loads and stores that succeed on a device (the CLINT, HTIF), Sail's device
-- code under Rel, stepped by rewriting (Device.lean)
#audit_axioms LIFTRVSail.Bridge.bind_apply
#audit_axioms LIFTRVSail.Bridge.map_apply
#audit_axioms LIFTRVSail.Bridge.readReg_apply
#audit_axioms LIFTRVSail.Bridge.excOfSail_excToSail
#audit_axioms LIFTRVSail.Bridge.clint_offsets
#audit_axioms LIFTRVSail.Bridge.Rel.clint_load
#audit_axioms LIFTRVSail.Bridge.Rel.htif_load
#audit_axioms LIFTRVSail.Bridge.Rel.mmio_read
#audit_axioms LIFTRVSail.Bridge.Rel.mem_read_mmio
#audit_axioms LIFTRVSail.Bridge.Rel.setMtimecmp
#audit_axioms LIFTRVSail.Bridge.clint_write_rel
#audit_axioms LIFTRVSail.Bridge.Rel.clint_store
#audit_axioms LIFTRVSail.Bridge.Rel.setHtif
#audit_axioms LIFTRVSail.Bridge.Rel.htif_store
#audit_axioms LIFTRVSail.Bridge.Rel.mmio_write
#audit_axioms LIFTRVSail.Bridge.Rel.mem_write_value_mmio
#audit_axioms LIFTRVSail.Bridge.vmem_read_of_mem_read
#audit_axioms LIFTRVSail.Bridge.vmem_write_of_mem_write_value
#audit_axioms LIFTRVSail.Bridge.DevOK.mmio_w
#audit_axioms LIFTRVSail.Bridge.DevOK.congr
#audit_axioms LIFTRVSail.Bridge.DevOK.read_ok
#audit_axioms LIFTRVSail.Bridge.DevOK.write_ok
#audit_axioms LIFTRVSail.Bridge.DevOK.urem_beq
#audit_axioms LIFTRVSail.Bridge.Rel.vmem_read_dev
#audit_axioms LIFTRVSail.Bridge.Rel.mem_write_value_dev
#audit_axioms LIFTRVSail.Bridge.Rel.vmem_write_dev
-- G2's route widened to the devices: the simulation with the wider memory predicate, the generated
-- per-kind theorem, the composition (ISemSailDev.lean)
#audit_axioms LIFTRVSail.Bridge.Rel.sail_rdMem_dev
#audit_axioms LIFTRVSail.Bridge.Rel.sail_wrMem_dev
#audit_axioms LIFTRVSail.Bridge.arch_rdMem_dev
#audit_axioms LIFTRVSail.Bridge.arch_wrMem_dev
#audit_axioms LIFTRVSail.Bridge.sailSimAcc
#audit_axioms LIFTRVSail.Bridge.sail_sim_acc
#audit_axioms LIFTRVSail.Bridge.sail_sim_run_acc
#audit_axioms LIFTRVSail.Bridge.sail_semOf_sound_dev
#audit_axioms LIFTRVSail.Bridge.semOf_accessOK_acc
#audit_axioms LIFTRVSail.Bridge.exec_isemD
#audit_axioms LIFTRVSail.Bridge.devSide_semOf
#audit_axioms LIFTRVSail.Bridge.exec_dev
-- the run theorems for steps that may write HTIF (StepRun; the StepSound forms above are their
-- instances: Run.lean, FastSail.lean, EndToEnd.lean)
#audit_axioms LIFTRVSail.Bridge.StepSound.run
#audit_axioms LIFTRVSail.Bridge.arch_driverStep_run
#audit_axioms LIFTRVSail.Bridge.loopBody_run
#audit_axioms LIFTRVSail.Bridge.arch_eq_sail_on_run
#audit_axioms LIFTRVSail.Bridge.sail_loop_on_run
#audit_axioms LIFTRVSail.Bridge.archRunN_agree_run
#audit_axioms LIFTRVSail.Bridge.engine_eq_sail_on_run
#audit_axioms LIFTRVSail.Bridge.engine_eq_sail_from_image_run
#audit_axioms LIFTRVSail.Bridge.lift_eq_sail_from_image_run
-- runs to the program's end: Sail's loop stops at HTIF's done, the engines stop with .done (RunEnd.lean)
#audit_axioms LIFTRVSail.Bridge.tick_clock_minstret
#audit_axioms LIFTRVSail.Bridge.arch_driverStep_ok
#audit_axioms LIFTRVSail.Bridge.archRunN_succ
#audit_axioms LIFTRVSail.Bridge.archRunN_agree_add
#audit_axioms LIFTRVSail.Bridge.loop_while_done
#audit_axioms LIFTRVSail.Bridge.loopBody_end
#audit_axioms LIFTRVSail.Bridge.arch_eq_sail_to_end_run
#audit_axioms LIFTRVSail.Bridge.sail_loop_to_end_run
#audit_axioms LIFTRVSail.Bridge.engine_eq_sail_to_end_run
#audit_axioms LIFTRVSail.Bridge.engine_eq_sail_to_end_from_image_run
#audit_axioms LIFTRVSail.Bridge.lift_eq_sail_to_end_from_image_run
#audit_axioms LIFTRVSail.Bridge.lift_exit_eq_sail_to_end_run
-- the class with device accesses, its step, run, engines and end to end, to the program's end
-- (ClassIMD.lean)
#audit_axioms LIFTRVSail.Bridge.decode_loadOK
#audit_axioms LIFTRVSail.Bridge.decode_not_LWU
#audit_axioms LIFTRVSail.Bridge.arch_vmem_read_dev
#audit_axioms LIFTRVSail.Bridge.arch_vmem_write_dev
#audit_axioms LIFTRVSail.Bridge.mmio_write_nextPC
#audit_axioms LIFTRVSail.Bridge.exec_dev_nextPC
#audit_axioms LIFTRVSail.Bridge.MemSide.toMemSideD
#audit_axioms LIFTRVSail.Bridge.side_of_memD
#audit_axioms LIFTRVSail.Bridge.exec_classIMD
#audit_axioms LIFTRVSail.Bridge.StepIM.toStepD
#audit_axioms LIFTRVSail.Bridge.StepD.side
#audit_axioms LIFTRVSail.Bridge.StepD.nextPC_even
#audit_axioms LIFTRVSail.Bridge.StepD.toStepOK
#audit_axioms LIFTRVSail.Bridge.arch_try_step_classIMD
#audit_axioms LIFTRVSail.Bridge.try_step_eq_classIMD
#audit_axioms LIFTRVSail.Bridge.stepDR_run
#audit_axioms LIFTRVSail.Bridge.stepDE_ok
#audit_axioms LIFTRVSail.Bridge.ClassIMRun.toClassIMDRun
#audit_axioms LIFTRVSail.Bridge.arch_eq_sail_on_classIMD
#audit_axioms LIFTRVSail.Bridge.engine_eq_sail_on_classIMD
#audit_axioms LIFTRVSail.Bridge.lift_eq_sail_from_image_classIMD
#audit_axioms LIFTRVSail.Bridge.arch_eq_sail_to_end_classIMD
#audit_axioms LIFTRVSail.Bridge.sail_loop_to_end_classIMD
#audit_axioms LIFTRVSail.Bridge.engine_eq_sail_to_end_classIMD
#audit_axioms LIFTRVSail.Bridge.engine_eq_sail_to_end_from_image_classIMD
#audit_axioms LIFTRVSail.Bridge.lift_eq_sail_to_end_from_image_classIMD
#audit_axioms LIFTRVSail.Bridge.lift_exit_eq_sail_to_end_classIMD
-- the step's result, retire or trap, and the run theorems once for steps of any result (StepAgree,
-- StepRunAny, StepEndAny; the StepRun forms above are their instances: Step.lean, Run.lean,
-- FastSail.lean, EndToEnd.lean, RunEnd.lean)
#audit_axioms LIFTRVSail.Bridge.stepNext_of
#audit_axioms LIFTRVSail.Bridge.StepOK.agree
#audit_axioms LIFTRVSail.Bridge.StepRun.toAny
#audit_axioms LIFTRVSail.Bridge.arch_driverStep_agree
#audit_axioms LIFTRVSail.Bridge.loopBody_any
#audit_axioms LIFTRVSail.Bridge.arch_eq_sail_on_any
#audit_axioms LIFTRVSail.Bridge.sail_loop_on_any
#audit_axioms LIFTRVSail.Bridge.archRunN_agree_any
#audit_axioms LIFTRVSail.Bridge.engine_eq_sail_on_any
#audit_axioms LIFTRVSail.Bridge.engine_eq_sail_from_image_any
#audit_axioms LIFTRVSail.Bridge.lift_eq_sail_from_image_any
#audit_axioms LIFTRVSail.Bridge.archRunN_agree_add_any
#audit_axioms LIFTRVSail.Bridge.loopBody_end_any
#audit_axioms LIFTRVSail.Bridge.StepEndAny.of_ok
#audit_axioms LIFTRVSail.Bridge.RunEnd.toAny
#audit_axioms LIFTRVSail.Bridge.arch_eq_sail_to_end_any
#audit_axioms LIFTRVSail.Bridge.sail_loop_to_end_any
#audit_axioms LIFTRVSail.Bridge.engine_eq_sail_to_end_any
#audit_axioms LIFTRVSail.Bridge.engine_eq_sail_to_end_from_image_any
#audit_axioms LIFTRVSail.Bridge.lift_eq_sail_to_end_from_image_any
#audit_axioms LIFTRVSail.Bridge.lift_exit_eq_sail_to_end_any
-- milestone M4, traps: the trap path (Sail's handle_exception = Arch's under Rel: mcause, mepc, mtval,
-- mstatus, the privilege, the trap vector), and a step whose instruction traps (Trap.lean)
#audit_axioms LIFTRVSail.Bridge.bitvec2_cases
#audit_axioms LIFTRVSail.Bridge.tvec_addr_eq
#audit_axioms LIFTRVSail.Bridge.arch_exception_delegatee
#audit_axioms LIFTRVSail.Bridge.Rel.exception_delegatee
#audit_axioms LIFTRVSail.Bridge.csr_name_mstatus
#audit_axioms LIFTRVSail.Bridge.csr_name_mstatush
#audit_axioms LIFTRVSail.Bridge.csr_name_mcause
#audit_axioms LIFTRVSail.Bridge.csr_name_mtval
#audit_axioms LIFTRVSail.Bridge.csr_name_mepc
#audit_axioms LIFTRVSail.Bridge.extractLsb_updateSubrange_disjoint
#audit_axioms LIFTRVSail.Bridge.extractLsb_updateSubrange_same
#audit_axioms LIFTRVSail.Bridge.privLevel_to_bits_eq
#audit_axioms LIFTRVSail.Bridge.tval_eq
#audit_axioms LIFTRVSail.Bridge.get_Mstatus_MIE_eq
#audit_axioms LIFTRVSail.Bridge.tvec_addr_ne_none
#audit_axioms LIFTRVSail.Bridge.prepare_trap_vector_even
#audit_axioms LIFTRVSail.Bridge.Rel.trap_handler
#audit_axioms LIFTRVSail.Bridge.exceptionType_bits_eq
#audit_axioms LIFTRVSail.Bridge.Rel.exception_handler_trap
#audit_axioms LIFTRVSail.Bridge.handle_exception_nextPC_even
#audit_axioms LIFTRVSail.Bridge.Rel.handle_exception
#audit_axioms LIFTRVSail.Bridge.trapResult_eq
#audit_axioms LIFTRVSail.Bridge.run_hart_active_exec
#audit_axioms LIFTRVSail.Bridge.arch_try_step_trap
#audit_axioms LIFTRVSail.Bridge.try_step_trap
#audit_axioms LIFTRVSail.Bridge.stepNext_trap
#audit_axioms LIFTRVSail.Bridge.StepTrap.agree
#audit_axioms LIFTRVSail.Bridge.trapResult_htif
-- the loads and stores that trap, misaligned (MisOK) or faulting (FaultOK), in Arch and in Sail under Rel
-- (Fault.lean)
#audit_axioms LIFTRVSail.Bridge.mmio_writable_eq_readable
#audit_axioms LIFTRVSail.Bridge.FaultOK.congr
#audit_axioms LIFTRVSail.Bridge.MisOK.urem_beq
#audit_axioms LIFTRVSail.Bridge.MisOK.urem_ne
#audit_axioms LIFTRVSail.Bridge.MisOK.width_ne_one
#audit_axioms LIFTRVSail.Bridge.FaultOK.urem_beq
#audit_axioms LIFTRVSail.Bridge.htif_load_err
#audit_axioms LIFTRVSail.Bridge.htif_store_err
#audit_axioms LIFTRVSail.Bridge.clint_load_err
#audit_axioms LIFTRVSail.Bridge.clint_store_err
#audit_axioms LIFTRVSail.Bridge.clintOff_of_devReg
#audit_axioms LIFTRVSail.Bridge.htifOff_of_devReg
#audit_axioms LIFTRVSail.Bridge.FaultOK.read_err
#audit_axioms LIFTRVSail.Bridge.FaultOK.write_err
#audit_axioms LIFTRVSail.Bridge.arch_vmem_read_mis
#audit_axioms LIFTRVSail.Bridge.arch_vmem_write_mis
#audit_axioms LIFTRVSail.Bridge.arch_vmem_read_fault
#audit_axioms LIFTRVSail.Bridge.arch_vmem_write_fault
#audit_axioms LIFTRVSail.Bridge.MisOK.tmod
#audit_axioms LIFTRVSail.Bridge.Rel.vmem_read_mis
#audit_axioms LIFTRVSail.Bridge.Rel.vmem_write_mis
#audit_axioms LIFTRVSail.Bridge.Rel.mem_read_none
#audit_axioms LIFTRVSail.Bridge.Rel.mem_write_value_none
#audit_axioms LIFTRVSail.Bridge.Rel.clint_load_narrow
#audit_axioms LIFTRVSail.Bridge.Rel.htif_load_narrow
#audit_axioms LIFTRVSail.Bridge.Rel.mem_read_mmio_narrow
#audit_axioms LIFTRVSail.Bridge.Rel.clint_store_narrow
#audit_axioms LIFTRVSail.Bridge.Rel.htif_store_narrow
#audit_axioms LIFTRVSail.Bridge.Rel.mem_write_value_mmio_narrow
#audit_axioms LIFTRVSail.Bridge.Rel.mem_read_fault
#audit_axioms LIFTRVSail.Bridge.Rel.mem_write_value_fault
#audit_axioms LIFTRVSail.Bridge.tmod_two
#audit_axioms LIFTRVSail.Bridge.vmem_read_of_mem_read_err
#audit_axioms LIFTRVSail.Bridge.Rel.vmem_read_fault
#audit_axioms LIFTRVSail.Bridge.extractLsb_all1
#audit_axioms LIFTRVSail.Bridge.extractLsb_all2
#audit_axioms LIFTRVSail.Bridge.vmem_write_of_mem_write_value_err
#audit_axioms LIFTRVSail.Bridge.Rel.vmem_write_fault
-- G2's route widened to the accesses that trap: the simulation with the faults, the generated per-kind
-- theorems (misaligned, faulting), the composition (ISemSailTrap.lean)
#audit_axioms LIFTRVSail.Bridge.Rel.sail_rdMem_fault
#audit_axioms LIFTRVSail.Bridge.Rel.sail_wrMem_fault
#audit_axioms LIFTRVSail.Bridge.arch_rdMem_fault
#audit_axioms LIFTRVSail.Bridge.arch_wrMem_fault
#audit_axioms LIFTRVSail.Bridge.sailSimT
#audit_axioms LIFTRVSail.Bridge.sail_sim_t
#audit_axioms LIFTRVSail.Bridge.sail_sim_run_t
#audit_axioms LIFTRVSail.Bridge.sail_semOf_sound_mis
#audit_axioms LIFTRVSail.Bridge.sail_semOf_sound_fault
#audit_axioms LIFTRVSail.Bridge.semOf_accessOK_t
#audit_axioms LIFTRVSail.Bridge.exec_isemT
#audit_axioms LIFTRVSail.Bridge.loadStore_semOf
#audit_axioms LIFTRVSail.Bridge.misSide_semOf
#audit_axioms LIFTRVSail.Bridge.faultSide_semOf
#audit_axioms LIFTRVSail.Bridge.exec_mis
#audit_axioms LIFTRVSail.Bridge.exec_fault
-- milestone M4, CSR and system instructions: Sail's CSR access check equals Arch's for every CSR number, its
-- reads and writes (the legalizations, Inv kept) on the CSRs accessible here, MRET's handler (Inv kept)
-- (Csr.lean); Sail's interface's privilege, check and trap return under Rel (ISemSail.lean)
#audit_axioms LIFTRVSail.Bridge.Rel.cE_F
#audit_axioms LIFTRVSail.Bridge.Rel.cE_V
#audit_axioms LIFTRVSail.Bridge.Rel.cE_Zfinx
#audit_axioms LIFTRVSail.Bridge.Rel.cE_Smcntrpmf
#audit_axioms LIFTRVSail.Bridge.Rel.cE_Zkr
#audit_axioms LIFTRVSail.Bridge.Rel.cE_Zicntr
#audit_axioms LIFTRVSail.Bridge.Rel.counterEnabled
#audit_axioms LIFTRVSail.Bridge.sail_is_CSR_accessible_off
#audit_axioms LIFTRVSail.Bridge.arch_is_CSR_accessible_off
#audit_axioms LIFTRVSail.Bridge.Rel.isCsrAccessible
#audit_axioms LIFTRVSail.Bridge.privLevel_to_bits_privToSail
#audit_axioms LIFTRVSail.Bridge.Rel.checkCsr
#audit_axioms LIFTRVSail.Bridge.check_CSR_mem
#audit_axioms LIFTRVSail.Bridge.check_CSR_write_mem
#audit_axioms LIFTRVSail.Bridge.Rel.readCsr
#audit_axioms LIFTRVSail.Bridge.csr_id_read_callback_ok
#audit_axioms LIFTRVSail.Bridge.csr_id_write_callback_ok
#audit_axioms LIFTRVSail.Bridge.bv2_cases
#audit_axioms LIFTRVSail.Bridge.Rel.haveNominalPrivLevel
#audit_axioms LIFTRVSail.Bridge.Rel.lowestSupportedPrivLevel
#audit_axioms LIFTRVSail.Bridge.extStatus_of_bits_dirty
#audit_axioms LIFTRVSail.Bridge.Rel.legalizeMstatus
#audit_axioms LIFTRVSail.Bridge.Rel.legalizeMisa
#audit_axioms LIFTRVSail.Bridge.Rel.legalizeMie
#audit_axioms LIFTRVSail.Bridge.Rel.legalizeMip
#audit_axioms LIFTRVSail.Bridge.legalize_tvec_eq
#audit_axioms LIFTRVSail.Bridge.extractLsb_31_0
#audit_axioms LIFTRVSail.Bridge.legalize_mcountinhibit_eq
#audit_axioms LIFTRVSail.Bridge.legalize_xepc_eq
#audit_axioms LIFTRVSail.Bridge.extract_update_disjoint
#audit_axioms LIFTRVSail.Bridge.extract_update_same
#audit_axioms LIFTRVSail.Bridge.legalize_mstatus_mpp
#audit_axioms LIFTRVSail.Bridge.legalize_mstatus_mprv
#audit_axioms LIFTRVSail.Bridge.legalize_tvec_mode
#audit_axioms LIFTRVSail.Bridge.readReg_setReg_same
#audit_axioms LIFTRVSail.Bridge.Rel.write1
#audit_axioms LIFTRVSail.Bridge.Rel.writeCsr
#audit_axioms LIFTRVSail.Bridge.csr_readReg_apply
#audit_axioms LIFTRVSail.Bridge.csr_name_mstatus'
#audit_axioms LIFTRVSail.Bridge.csr_name_mstatush'
#audit_axioms LIFTRVSail.Bridge.Rel.exception_handler_mret
#audit_axioms LIFTRVSail.Bridge.Rel.sail_rdCsr_mstatus
#audit_axioms LIFTRVSail.Bridge.Rel.sail_priv
#audit_axioms LIFTRVSail.Bridge.Rel.sail_csrOK
#audit_axioms LIFTRVSail.Bridge.Rel.sail_rdCsr_chk
#audit_axioms LIFTRVSail.Bridge.Rel.sail_wrCsr_chk
#audit_axioms LIFTRVSail.Bridge.Rel.sail_xret_of
#audit_axioms LIFTRVSail.Bridge.Rel.sail_xret
-- Sail's execute on each CSR and system instruction is its term run on Sail (ISemSailSys.lean); the old
-- theorems over semOf with the new rows; Arch = Sail on the CSR and system instructions (ISemSailTerms.lean)
#audit_axioms LIFTRVSail.Bridge.Rel.readReg_priv
#audit_axioms LIFTRVSail.Bridge.Rel.readReg_mstatus
#audit_axioms LIFTRVSail.Bridge.privToSail_user
#audit_axioms LIFTRVSail.Bridge.privToSail_supervisor
#audit_axioms LIFTRVSail.Bridge.privToSail_machine
#audit_axioms LIFTRVSail.Bridge.sail_csrop_CSRRW_beq
#audit_axioms LIFTRVSail.Bridge.sail_csrop_CSRRS_beq
#audit_axioms LIFTRVSail.Bridge.sail_csrop_CSRRC_beq
#audit_axioms LIFTRVSail.Bridge.bv_zero_eq
#audit_axioms LIFTRVSail.Bridge.sail_regidx_beq_zreg
#audit_axioms LIFTRVSail.Bridge.Rel.writeCsr_eq
#audit_axioms LIFTRVSail.Bridge.sail_sem_ECALL
#audit_axioms LIFTRVSail.Bridge.sail_sem_EBREAK
#audit_axioms LIFTRVSail.Bridge.sail_sem_SRET
#audit_axioms LIFTRVSail.Bridge.sail_sem_WFI
#audit_axioms LIFTRVSail.Bridge.sail_sem_FENCEI
#audit_axioms LIFTRVSail.Bridge.sail_sem_FENCE_TSO
#audit_axioms LIFTRVSail.Bridge.sail_sem_FENCEI_RESERVED
#audit_axioms LIFTRVSail.Bridge.sail_sem_FENCE_RESERVED
#audit_axioms LIFTRVSail.Bridge.sail_sem_ILLEGAL
#audit_axioms LIFTRVSail.Bridge.sail_sem_MRET
#audit_axioms LIFTRVSail.Bridge.sail_sem_CSRRW
#audit_axioms LIFTRVSail.Bridge.sail_sem_CSRRS
#audit_axioms LIFTRVSail.Bridge.sail_sem_CSRRC
#audit_axioms LIFTRVSail.Bridge.sail_sem_CSRRWI
#audit_axioms LIFTRVSail.Bridge.sail_sem_CSRRSI
#audit_axioms LIFTRVSail.Bridge.sail_sem_CSRRCI
#audit_axioms LIFTRVSail.Bridge.accessOK_ECALL
#audit_axioms LIFTRVSail.Bridge.accessOK_EBREAK
#audit_axioms LIFTRVSail.Bridge.accessOK_SRET
#audit_axioms LIFTRVSail.Bridge.accessOK_WFI
#audit_axioms LIFTRVSail.Bridge.accessOK_FENCEI
#audit_axioms LIFTRVSail.Bridge.accessOK_FENCE_TSO
#audit_axioms LIFTRVSail.Bridge.accessOK_MRET
#audit_axioms LIFTRVSail.Bridge.accessOK_FENCEI_RESERVED
#audit_axioms LIFTRVSail.Bridge.accessOK_FENCE_RESERVED
#audit_axioms LIFTRVSail.Bridge.accessOK_ILLEGAL
#audit_axioms LIFTRVSail.Bridge.accessOK_CSRRW
#audit_axioms LIFTRVSail.Bridge.accessOK_CSRRS
#audit_axioms LIFTRVSail.Bridge.accessOK_CSRRC
#audit_axioms LIFTRVSail.Bridge.accessOK_CSRRWI
#audit_axioms LIFTRVSail.Bridge.accessOK_CSRRSI
#audit_axioms LIFTRVSail.Bridge.accessOK_CSRRCI
#audit_axioms LIFTRVSail.Bridge.sysKind_semOf
#audit_axioms LIFTRVSail.Bridge.exec_sys
-- the class with traps, its step (retire or trap), run, engines and end to end, to the program's end
-- (ClassIMT.lean)
#audit_axioms LIFTRVSail.Bridge.arch_vmem_read_err
#audit_axioms LIFTRVSail.Bridge.arch_vmem_write_err
#audit_axioms LIFTRVSail.Bridge.arch_jump_to_result
#audit_axioms LIFTRVSail.Bridge.exec_result_classIM
#audit_axioms LIFTRVSail.Bridge.exec_mis_trap
#audit_axioms LIFTRVSail.Bridge.exec_fault_trap
#audit_axioms LIFTRVSail.Bridge.MemSideD.toMemSideT
#audit_axioms LIFTRVSail.Bridge.side_of_memT
#audit_axioms LIFTRVSail.Bridge.exec_classIMT
#audit_axioms LIFTRVSail.Bridge.StepD.toStepT
#audit_axioms LIFTRVSail.Bridge.StepT.side
#audit_axioms LIFTRVSail.Bridge.StepT.exec
#audit_axioms LIFTRVSail.Bridge.StepT.nextPC_even
#audit_axioms LIFTRVSail.Bridge.StepT.agree
#audit_axioms LIFTRVSail.Bridge.arch_try_step_classIMT
#audit_axioms LIFTRVSail.Bridge.try_step_eq_classIMT
#audit_axioms LIFTRVSail.Bridge.stepNext_trap_classIMT
#audit_axioms LIFTRVSail.Bridge.stepTR_run
#audit_axioms LIFTRVSail.Bridge.stepTE_end
#audit_axioms LIFTRVSail.Bridge.ClassIMDRun.toClassIMTRun
#audit_axioms LIFTRVSail.Bridge.ClassIMDEnd.toClassIMTEnd
#audit_axioms LIFTRVSail.Bridge.arch_eq_sail_on_classIMT
#audit_axioms LIFTRVSail.Bridge.sail_loop_on_classIMT
#audit_axioms LIFTRVSail.Bridge.engine_eq_sail_on_classIMT
#audit_axioms LIFTRVSail.Bridge.lift_eq_sail_from_image_classIMT
#audit_axioms LIFTRVSail.Bridge.arch_eq_sail_to_end_classIMT
#audit_axioms LIFTRVSail.Bridge.sail_loop_to_end_classIMT
#audit_axioms LIFTRVSail.Bridge.engine_eq_sail_to_end_classIMT
#audit_axioms LIFTRVSail.Bridge.engine_eq_sail_to_end_from_image_classIMT
#audit_axioms LIFTRVSail.Bridge.lift_eq_sail_to_end_from_image_classIMT
#audit_axioms LIFTRVSail.Bridge.lift_exit_eq_sail_to_end_classIMT
