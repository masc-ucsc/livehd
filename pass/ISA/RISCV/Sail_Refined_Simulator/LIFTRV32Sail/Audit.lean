/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# The axiom gate of LIFT route 1 (`pass/ISA/RISCV/Sail_Refined_Simulator`)

Every theorem of the route gets an `#audit_axioms` line here (only `propext`, `Classical.choice`,
`Quot.sound`). A root of `.build-proj.sh`; nothing imports it.

It also imports `RV32_Arch_Model` (`LIFTRV32Sail/RV32_Arch_Model/*.lean`), the simulator `Fast_Engine` (`LIFTRV32Sail/Fast_Engine/*.lean`)
and the proof that `Fast_Engine` refines `RV32_Arch_Model` (`LIFTRV32Sail/Fast_Arch_Proof/*.lean`), so `.build-proj.sh` builds
them, and gates their entry points: `RV32_Arch_Model`'s step, its driver step with the clock, its decoder and
its reset state, and `Fast_Engine`'s step, run loop and start state rest on no axiom outside the three (no
`sorry`, no native evaluation).
-/
import LIFTRV32Sail.ISA_Profile
import LIFTRV32Sail.RV32_Arch_Model.Step
import LIFTRV32Sail.Fast_Engine.Step
import LIFTRV32Sail.Fast_Engine.Lockstep
import LIFTRV32Sail.Fast_Arch_Proof.ArchFast
import LIFTRV32Sail.Fast_Arch_Proof.Loader
import LIFTRV32Sail.Engine
import LIFTRV32Sail.EngineSound
import LIFTRV32Sail.Arch_Engine.Fold
import LIFTRV32Sail.ISemTerms
import LIFTRV32Sail.ISemTerms_Compressed
import LIFTRV32Sail.EngineLockstep
import LIFTRV32Sail.Generated_Engine.IfaceSound
import LIFTRV32Sail.Generated_Engine.Funs
import LIFTRV32Sail.Generated_Engine.Sound
import LIFTRV32Sail.RTL_Link
import LIFTRV32Sail.Instruction_Code.Hand_Arms_Sound
import LIFTRV32Sail.Instruction_Code.Generated_Arms_Sound
import LIFTRV32Sail.Step_Dispatch.Sound
import LeanSemanticPrimitives.Projection.AxiomGate

#audit_axioms LIFTRV32Sail.rv32i_eq
#audit_axioms LIFTRV32Sail.RV32_Arch_Model.try_step
#audit_axioms LIFTRV32Sail.RV32_Arch_Model.driverStep
#audit_axioms LIFTRV32Sail.RV32_Arch_Model.tick_clock
#audit_axioms LIFTRV32Sail.RV32_Arch_Model.ext_decode
#audit_axioms LIFTRV32Sail.RV32_Arch_Model.init
#audit_axioms LIFTRV32Sail.Fast_Engine.step
#audit_axioms LIFTRV32Sail.Fast_Engine.runN
#audit_axioms LIFTRV32Sail.Fast_Engine.loop
#audit_axioms LIFTRV32Sail.Fast_Engine.init
#audit_axioms LIFTRV32Sail.FastLockstep.stepK_map
-- `Fast_Engine` refines `RV32_Arch_Model` (milestone M2.3, `Fast_Arch_Proof/ArchFast.lean`)
#audit_axioms LIFTRV32Sail.Fast_Engine.step_view
#audit_axioms LIFTRV32Sail.Fast_Engine.runN_view
#audit_axioms LIFTRV32Sail.Fast_Engine.loop_eq_runN
#audit_axioms LIFTRV32Sail.Fast_Engine.run_init
#audit_axioms LIFTRV32Sail.Fast_Engine.init_inv
#audit_axioms LIFTRV32Sail.Fast_Engine.view_init
#audit_axioms LIFTRV32Sail.Fast_Arch_Proof.stepF_spec
#audit_axioms LIFTRV32Sail.Fast_Arch_Proof.slowF_spec
#audit_axioms LIFTRV32Sail.Fast_Arch_Proof.driverStep_frame
#audit_axioms LIFTRV32Sail.Fast_Arch_Proof.view_ofArch
#audit_axioms LIFTRV32Sail.Fast_Arch_Proof.decode_spec
-- the loader (`Fast_Arch_Proof/Loader.lean`): `pagesOf` builds well-formed pages whose view is the image's memory
#audit_axioms LIFTRV32Sail.Fast_Arch_Proof.imageMem
#audit_axioms LIFTRV32Sail.Fast_Arch_Proof.writeBytesFrom_eq
#audit_axioms LIFTRV32Sail.Fast_Arch_Proof.memWrites_range
#audit_axioms LIFTRV32Sail.Fast_Arch_Proof.segsWrite_apply
#audit_axioms LIFTRV32Sail.Fast_Arch_Proof.pagesOf_ok
#audit_axioms LIFTRV32Sail.Fast_Arch_Proof.viewMem_pagesOf
#audit_axioms LIFTRV32Sail.Fast_Engine.load_inv
#audit_axioms LIFTRV32Sail.Fast_Engine.view_load
#audit_axioms LIFTRV32Sail.Fast_Engine.run_load
-- the engines (milestone M2.5, `Engine.lean`, `EngineSound.lean`): each one's contract, in M2.3's form,
-- and the selector's
#audit_axioms LIFTRV32Sail.archRef_runN
#audit_axioms LIFTRV32Sail.Fast_Engine.runN_eq_runByStep
#audit_axioms LIFTRV32Sail.Fast_Engine.loopStats_loop
#audit_axioms LIFTRV32Sail.Fast_Engine.runStats_run
#audit_axioms LIFTRV32Sail.fastEngine_run
#audit_axioms LIFTRV32Sail.fastEngine_sound
#audit_axioms LIFTRV32Sail.fastEngine_run_view
#audit_axioms LIFTRV32Sail.fastEngine_load_inv
#audit_axioms LIFTRV32Sail.compactX_eq
#audit_axioms LIFTRV32Sail.archView_load
#audit_axioms LIFTRV32Sail.archStep_view
#audit_axioms LIFTRV32Sail.archEngine_sound
#audit_axioms LIFTRV32Sail.archEngine_run_view
#audit_axioms LIFTRV32Sail.selectEngine_sound
#audit_axioms LIFTRV32Sail.selectEngine_run
#audit_axioms LIFTRV32Sail.fastEngine
#audit_axioms LIFTRV32Sail.archEngine
#audit_axioms LIFTRV32Sail.archStep
-- the engine `arch`'s page table and fold (`Arch_Engine/Pages.lean`, `Arch_Engine/Fold.lean`): the frame of each
-- instruction table, the table's memory after a write (no invariant), the fold keeps the step's memory
#audit_axioms LIFTRV32Sail.Arch_Engine.fold
#audit_axioms LIFTRV32Sail.ISem.semOf_frame
#audit_axioms LIFTRV32Sail.ISem.semOfC_frame
#audit_axioms LIFTRV32Sail.Arch_Engine.pageByte_eq_bget
#audit_axioms LIFTRV32Sail.Arch_Engine.mkPage_size
#audit_axioms LIFTRV32Sail.Arch_Engine.pageByte_mkPage
#audit_axioms LIFTRV32Sail.Arch_Engine.pageOf_size
#audit_axioms LIFTRV32Sail.Arch_Engine.div_mod_page
#audit_axioms LIFTRV32Sail.Arch_Engine.pageByte_pageOf
#audit_axioms LIFTRV32Sail.Arch_Engine.pageByte_pageSet
#audit_axioms LIFTRV32Sail.Arch_Engine.overlay_setByte
#audit_axioms LIFTRV32Sail.Arch_Engine.overlay_setBytes_map
#audit_axioms LIFTRV32Sail.Arch_Engine.overlay_empty
#audit_axioms LIFTRV32Sail.Arch_Engine.fold_mem
-- the engine `arch`'s step with its bytes (`Arch_Engine/Step.lean`, `Arch_Engine/Fold.lean`): the driver step in three
-- parts, the first with the bytes of the store of the instruction it decoded; its step is the driver step, and it
-- changes memory only at those bytes
#audit_axioms LIFTRV32Sail.Arch_Engine.storeBytes
#audit_axioms LIFTRV32Sail.Arch_Engine.runHartFP
#audit_axioms LIFTRV32Sail.Arch_Engine.tryStepAfter
#audit_axioms LIFTRV32Sail.Arch_Engine.driverStepAfter
#audit_axioms LIFTRV32Sail.Arch_Engine.driverStepFP
#audit_axioms LIFTRV32Sail.Arch_Engine.try_step_eq
#audit_axioms LIFTRV32Sail.Arch_Engine.driverStep_eq
#audit_axioms LIFTRV32Sail.Arch_Engine.runHartFP_fst
#audit_axioms LIFTRV32Sail.Arch_Engine.driverStepFP_fst
#audit_axioms LIFTRV32Sail.Arch_Engine.notStored_storeBytes
#audit_axioms LIFTRV32Sail.Arch_Engine.FrameOK
#audit_axioms LIFTRV32Sail.Arch_Engine.runHartFP_frame
#audit_axioms LIFTRV32Sail.Arch_Engine.driverStepFP_frame
-- the frame of a step's parts (`Fast_Arch_Proof/Frame.lean`, the frame `driverStep_frame` rests on): the handlers,
-- the clock and the CSR file write no memory; a store writes only its bytes
#audit_axioms LIFTRV32Sail.Fast_Arch_Proof.trap_handler_mem
#audit_axioms LIFTRV32Sail.Fast_Arch_Proof.exception_handler_mem
#audit_axioms LIFTRV32Sail.Fast_Arch_Proof.handle_exception_mem
#audit_axioms LIFTRV32Sail.Fast_Arch_Proof.handle_interrupt_mem
#audit_axioms LIFTRV32Sail.Fast_Arch_Proof.tick_clock_mem
#audit_axioms LIFTRV32Sail.Fast_Arch_Proof.write_CSR_mem
#audit_axioms LIFTRV32Sail.Fast_Arch_Proof.doCSR_mem
#audit_axioms LIFTRV32Sail.Fast_Arch_Proof.checked_mem_write_mem
#audit_axioms LIFTRV32Sail.Fast_Arch_Proof.vmem_write_mem
#audit_axioms LIFTRV32Sail.Fast_Arch_Proof.try_step_stepped
-- milestone G1, `ISem` (`ISemIface.lean`, `ISemTerms.lean`): `RV32_Arch_Model`'s helpers as `ISem` operators; each
-- instruction kind's term equals `RV32_Arch_Model.execute` (by definition since G5a, `isem_row_eqs`); the dispatch `semOf`
#audit_axioms LIFTRV32Sail.ISem.translateAddr_eq
#audit_axioms LIFTRV32Sail.ISem.access_eq
#audit_axioms LIFTRV32Sail.ISem.bool_to_bits_eq
#audit_axioms LIFTRV32Sail.ISem.shift_right_arith_eq
#audit_axioms LIFTRV32Sail.ISem.sail_divu
#audit_axioms LIFTRV32Sail.ISem.sail_remu
#audit_axioms LIFTRV32Sail.ISem.sail_rem
#audit_axioms LIFTRV32Sail.ISem.sail_div32
#audit_axioms LIFTRV32Sail.ISem.sem_LUI.eq
#audit_axioms LIFTRV32Sail.ISem.sem_AUIPC.eq
#audit_axioms LIFTRV32Sail.ISem.sem_JAL.eq
#audit_axioms LIFTRV32Sail.ISem.sem_JALR.eq
#audit_axioms LIFTRV32Sail.ISem.sem_BEQ.eq
#audit_axioms LIFTRV32Sail.ISem.sem_BNE.eq
#audit_axioms LIFTRV32Sail.ISem.sem_BLT.eq
#audit_axioms LIFTRV32Sail.ISem.sem_BGE.eq
#audit_axioms LIFTRV32Sail.ISem.sem_BLTU.eq
#audit_axioms LIFTRV32Sail.ISem.sem_BGEU.eq
#audit_axioms LIFTRV32Sail.ISem.sem_LB.eq
#audit_axioms LIFTRV32Sail.ISem.sem_LH.eq
#audit_axioms LIFTRV32Sail.ISem.sem_LW.eq
#audit_axioms LIFTRV32Sail.ISem.sem_LBU.eq
#audit_axioms LIFTRV32Sail.ISem.sem_LHU.eq
#audit_axioms LIFTRV32Sail.ISem.sem_SB.eq
#audit_axioms LIFTRV32Sail.ISem.sem_SH.eq
#audit_axioms LIFTRV32Sail.ISem.sem_SW.eq
#audit_axioms LIFTRV32Sail.ISem.sem_ADDI.eq
#audit_axioms LIFTRV32Sail.ISem.sem_SLTI.eq
#audit_axioms LIFTRV32Sail.ISem.sem_SLTIU.eq
#audit_axioms LIFTRV32Sail.ISem.sem_XORI.eq
#audit_axioms LIFTRV32Sail.ISem.sem_ORI.eq
#audit_axioms LIFTRV32Sail.ISem.sem_ANDI.eq
#audit_axioms LIFTRV32Sail.ISem.sem_SLLI.eq
#audit_axioms LIFTRV32Sail.ISem.sem_SRLI.eq
#audit_axioms LIFTRV32Sail.ISem.sem_SRAI.eq
#audit_axioms LIFTRV32Sail.ISem.sem_ADD.eq
#audit_axioms LIFTRV32Sail.ISem.sem_SUB.eq
#audit_axioms LIFTRV32Sail.ISem.sem_SLL.eq
#audit_axioms LIFTRV32Sail.ISem.sem_SLT.eq
#audit_axioms LIFTRV32Sail.ISem.sem_SLTU.eq
#audit_axioms LIFTRV32Sail.ISem.sem_XOR.eq
#audit_axioms LIFTRV32Sail.ISem.sem_SRL.eq
#audit_axioms LIFTRV32Sail.ISem.sem_SRA.eq
#audit_axioms LIFTRV32Sail.ISem.sem_OR.eq
#audit_axioms LIFTRV32Sail.ISem.sem_AND.eq
#audit_axioms LIFTRV32Sail.ISem.sem_FENCE.eq
#audit_axioms LIFTRV32Sail.ISem.sem_MUL.eq
#audit_axioms LIFTRV32Sail.ISem.sem_MULH.eq
#audit_axioms LIFTRV32Sail.ISem.sem_MULHSU.eq
#audit_axioms LIFTRV32Sail.ISem.sem_MULHU.eq
#audit_axioms LIFTRV32Sail.ISem.sem_DIV.eq
#audit_axioms LIFTRV32Sail.ISem.sem_DIVU.eq
#audit_axioms LIFTRV32Sail.ISem.sem_REM.eq
#audit_axioms LIFTRV32Sail.ISem.sem_REMU.eq
-- milestone M4, the CSR and system instructions: the lemmas the reifier rewrites with, and each kind's term
#audit_axioms LIFTRV32Sail.ISem.csrop_CSRRW_beq
#audit_axioms LIFTRV32Sail.ISem.csrop_CSRRS_beq
#audit_axioms LIFTRV32Sail.ISem.csrop_CSRRC_beq
#audit_axioms LIFTRV32Sail.ISem.priv_user_beq_machine
#audit_axioms LIFTRV32Sail.ISem.priv_supervisor_beq_machine
#audit_axioms LIFTRV32Sail.ISem.priv_machine_beq_machine
#audit_axioms LIFTRV32Sail.ISem.get_Mstatus_TW_eq
#audit_axioms LIFTRV32Sail.ISem.sem_CSRRW.eq
#audit_axioms LIFTRV32Sail.ISem.sem_CSRRS.eq
#audit_axioms LIFTRV32Sail.ISem.sem_CSRRC.eq
#audit_axioms LIFTRV32Sail.ISem.sem_CSRRWI.eq
#audit_axioms LIFTRV32Sail.ISem.sem_CSRRSI.eq
#audit_axioms LIFTRV32Sail.ISem.sem_CSRRCI.eq
#audit_axioms LIFTRV32Sail.ISem.sem_ECALL.eq
#audit_axioms LIFTRV32Sail.ISem.sem_EBREAK.eq
#audit_axioms LIFTRV32Sail.ISem.sem_MRET.eq
#audit_axioms LIFTRV32Sail.ISem.sem_SRET.eq
#audit_axioms LIFTRV32Sail.ISem.sem_WFI.eq
#audit_axioms LIFTRV32Sail.ISem.sem_FENCEI.eq
#audit_axioms LIFTRV32Sail.ISem.sem_FENCE_TSO.eq
#audit_axioms LIFTRV32Sail.ISem.sem_FENCEI_RESERVED.eq
#audit_axioms LIFTRV32Sail.ISem.sem_FENCE_RESERVED.eq
#audit_axioms LIFTRV32Sail.ISem.sem_ILLEGAL.eq
#audit_axioms LIFTRV32Sail.ISem.semOf.sound
#audit_axioms LIFTRV32Sail.ISem.execute_eq_isem
#audit_axioms LIFTRV32Sail.ISem.archTable_sound
-- milestone G5a: the terms are read off Sail's own `execute` (`ISemTerms.lean`, generated by
-- `Generator/gen_isem_terms.py`; checked against the reading in the bridge's build); `RV32_Arch_Model.execute` runs them
-- (`RV32_Arch_Model/Exec.lean`): each dispatch's rows (`disp`, by `rfl`), the compressed rows' equations, the hand-written
-- bodies (M2.1, `Exec_Hand.lean`) equal to the terms (the cross-check, G1's proof per row), `execute = execute_hand`
#audit_axioms LIFTRV32Sail.ISem.sem_LUI.disp
#audit_axioms LIFTRV32Sail.ISem.sem_AUIPC.disp
#audit_axioms LIFTRV32Sail.ISem.sem_JAL.disp
#audit_axioms LIFTRV32Sail.ISem.sem_JALR.disp
#audit_axioms LIFTRV32Sail.ISem.sem_BEQ.disp
#audit_axioms LIFTRV32Sail.ISem.sem_BNE.disp
#audit_axioms LIFTRV32Sail.ISem.sem_BLT.disp
#audit_axioms LIFTRV32Sail.ISem.sem_BGE.disp
#audit_axioms LIFTRV32Sail.ISem.sem_BLTU.disp
#audit_axioms LIFTRV32Sail.ISem.sem_BGEU.disp
#audit_axioms LIFTRV32Sail.ISem.sem_LB.disp
#audit_axioms LIFTRV32Sail.ISem.sem_LH.disp
#audit_axioms LIFTRV32Sail.ISem.sem_LW.disp
#audit_axioms LIFTRV32Sail.ISem.sem_LBU.disp
#audit_axioms LIFTRV32Sail.ISem.sem_LHU.disp
#audit_axioms LIFTRV32Sail.ISem.sem_SB.disp
#audit_axioms LIFTRV32Sail.ISem.sem_SH.disp
#audit_axioms LIFTRV32Sail.ISem.sem_SW.disp
#audit_axioms LIFTRV32Sail.ISem.sem_ADDI.disp
#audit_axioms LIFTRV32Sail.ISem.sem_SLTI.disp
#audit_axioms LIFTRV32Sail.ISem.sem_SLTIU.disp
#audit_axioms LIFTRV32Sail.ISem.sem_XORI.disp
#audit_axioms LIFTRV32Sail.ISem.sem_ORI.disp
#audit_axioms LIFTRV32Sail.ISem.sem_ANDI.disp
#audit_axioms LIFTRV32Sail.ISem.sem_SLLI.disp
#audit_axioms LIFTRV32Sail.ISem.sem_SRLI.disp
#audit_axioms LIFTRV32Sail.ISem.sem_SRAI.disp
#audit_axioms LIFTRV32Sail.ISem.sem_ADD.disp
#audit_axioms LIFTRV32Sail.ISem.sem_SUB.disp
#audit_axioms LIFTRV32Sail.ISem.sem_SLL.disp
#audit_axioms LIFTRV32Sail.ISem.sem_SLT.disp
#audit_axioms LIFTRV32Sail.ISem.sem_SLTU.disp
#audit_axioms LIFTRV32Sail.ISem.sem_XOR.disp
#audit_axioms LIFTRV32Sail.ISem.sem_SRL.disp
#audit_axioms LIFTRV32Sail.ISem.sem_SRA.disp
#audit_axioms LIFTRV32Sail.ISem.sem_OR.disp
#audit_axioms LIFTRV32Sail.ISem.sem_AND.disp
#audit_axioms LIFTRV32Sail.ISem.sem_FENCE.disp
#audit_axioms LIFTRV32Sail.ISem.sem_MUL.disp
#audit_axioms LIFTRV32Sail.ISem.sem_MULH.disp
#audit_axioms LIFTRV32Sail.ISem.sem_MULHSU.disp
#audit_axioms LIFTRV32Sail.ISem.sem_MULHU.disp
#audit_axioms LIFTRV32Sail.ISem.sem_DIV.disp
#audit_axioms LIFTRV32Sail.ISem.sem_DIVU.disp
#audit_axioms LIFTRV32Sail.ISem.sem_REM.disp
#audit_axioms LIFTRV32Sail.ISem.sem_REMU.disp
#audit_axioms LIFTRV32Sail.ISem.sem_ECALL.disp
#audit_axioms LIFTRV32Sail.ISem.sem_EBREAK.disp
#audit_axioms LIFTRV32Sail.ISem.sem_MRET.disp
#audit_axioms LIFTRV32Sail.ISem.sem_SRET.disp
#audit_axioms LIFTRV32Sail.ISem.sem_WFI.disp
#audit_axioms LIFTRV32Sail.ISem.sem_FENCEI.disp
#audit_axioms LIFTRV32Sail.ISem.sem_FENCE_TSO.disp
#audit_axioms LIFTRV32Sail.ISem.sem_FENCEI_RESERVED.disp
#audit_axioms LIFTRV32Sail.ISem.sem_FENCE_RESERVED.disp
#audit_axioms LIFTRV32Sail.ISem.sem_ILLEGAL.disp
#audit_axioms LIFTRV32Sail.ISem.sem_CSRRW.disp
#audit_axioms LIFTRV32Sail.ISem.sem_CSRRS.disp
#audit_axioms LIFTRV32Sail.ISem.sem_CSRRC.disp
#audit_axioms LIFTRV32Sail.ISem.sem_CSRRWI.disp
#audit_axioms LIFTRV32Sail.ISem.sem_CSRRSI.disp
#audit_axioms LIFTRV32Sail.ISem.sem_CSRRCI.disp
#audit_axioms LIFTRV32Sail.ISem.sem_C_ILLEGAL.disp
#audit_axioms LIFTRV32Sail.ISem.sem_C_NOP.disp
#audit_axioms LIFTRV32Sail.ISem.sem_C_ADDI4SPN.disp
#audit_axioms LIFTRV32Sail.ISem.sem_C_LW.disp
#audit_axioms LIFTRV32Sail.ISem.sem_C_SW.disp
#audit_axioms LIFTRV32Sail.ISem.sem_C_ADDI.disp
#audit_axioms LIFTRV32Sail.ISem.sem_C_JAL.disp
#audit_axioms LIFTRV32Sail.ISem.sem_C_LI.disp
#audit_axioms LIFTRV32Sail.ISem.sem_C_ADDI16SP.disp
#audit_axioms LIFTRV32Sail.ISem.sem_C_LUI.disp
#audit_axioms LIFTRV32Sail.ISem.sem_C_SRLI.disp
#audit_axioms LIFTRV32Sail.ISem.sem_C_SRAI.disp
#audit_axioms LIFTRV32Sail.ISem.sem_C_ANDI.disp
#audit_axioms LIFTRV32Sail.ISem.sem_C_SUB.disp
#audit_axioms LIFTRV32Sail.ISem.sem_C_XOR.disp
#audit_axioms LIFTRV32Sail.ISem.sem_C_OR.disp
#audit_axioms LIFTRV32Sail.ISem.sem_C_AND.disp
#audit_axioms LIFTRV32Sail.ISem.sem_C_J.disp
#audit_axioms LIFTRV32Sail.ISem.sem_C_BEQZ.disp
#audit_axioms LIFTRV32Sail.ISem.sem_C_BNEZ.disp
#audit_axioms LIFTRV32Sail.ISem.sem_C_SLLI.disp
#audit_axioms LIFTRV32Sail.ISem.sem_C_LWSP.disp
#audit_axioms LIFTRV32Sail.ISem.sem_C_SWSP.disp
#audit_axioms LIFTRV32Sail.ISem.sem_C_JR.disp
#audit_axioms LIFTRV32Sail.ISem.sem_C_JALR.disp
#audit_axioms LIFTRV32Sail.ISem.sem_C_MV.disp
#audit_axioms LIFTRV32Sail.ISem.sem_C_EBREAK.disp
#audit_axioms LIFTRV32Sail.ISem.sem_C_ADD.disp
#audit_axioms LIFTRV32Sail.ISem.sem_C_ILLEGAL.eq
#audit_axioms LIFTRV32Sail.ISem.sem_C_NOP.eq
#audit_axioms LIFTRV32Sail.ISem.sem_C_ADDI4SPN.eq
#audit_axioms LIFTRV32Sail.ISem.sem_C_LW.eq
#audit_axioms LIFTRV32Sail.ISem.sem_C_SW.eq
#audit_axioms LIFTRV32Sail.ISem.sem_C_ADDI.eq
#audit_axioms LIFTRV32Sail.ISem.sem_C_JAL.eq
#audit_axioms LIFTRV32Sail.ISem.sem_C_LI.eq
#audit_axioms LIFTRV32Sail.ISem.sem_C_ADDI16SP.eq
#audit_axioms LIFTRV32Sail.ISem.sem_C_LUI.eq
#audit_axioms LIFTRV32Sail.ISem.sem_C_SRLI.eq
#audit_axioms LIFTRV32Sail.ISem.sem_C_SRAI.eq
#audit_axioms LIFTRV32Sail.ISem.sem_C_ANDI.eq
#audit_axioms LIFTRV32Sail.ISem.sem_C_SUB.eq
#audit_axioms LIFTRV32Sail.ISem.sem_C_XOR.eq
#audit_axioms LIFTRV32Sail.ISem.sem_C_OR.eq
#audit_axioms LIFTRV32Sail.ISem.sem_C_AND.eq
#audit_axioms LIFTRV32Sail.ISem.sem_C_J.eq
#audit_axioms LIFTRV32Sail.ISem.sem_C_BEQZ.eq
#audit_axioms LIFTRV32Sail.ISem.sem_C_BNEZ.eq
#audit_axioms LIFTRV32Sail.ISem.sem_C_SLLI.eq
#audit_axioms LIFTRV32Sail.ISem.sem_C_LWSP.eq
#audit_axioms LIFTRV32Sail.ISem.sem_C_SWSP.eq
#audit_axioms LIFTRV32Sail.ISem.sem_C_JR.eq
#audit_axioms LIFTRV32Sail.ISem.sem_C_JALR.eq
#audit_axioms LIFTRV32Sail.ISem.sem_C_MV.eq
#audit_axioms LIFTRV32Sail.ISem.sem_C_EBREAK.eq
#audit_axioms LIFTRV32Sail.ISem.sem_C_ADD.eq
#audit_axioms LIFTRV32Sail.ISem.semOfC_of_semOf
#audit_axioms LIFTRV32Sail.ISem.semOfC.sound
#audit_axioms LIFTRV32Sail.ISem.execute_hand_eq_isem
#audit_axioms LIFTRV32Sail.ISem.execute_hand_eq_isemC
#audit_axioms LIFTRV32Sail.RV32_Arch_Model.execute_eq_hand
#audit_axioms LIFTRV32Sail.RV32_Arch_Model.execute_hand_expandC
-- with the loader proved: the start of every engine, and the selector with no assumption
#audit_axioms LIFTRV32Sail.archStart_image
#audit_axioms LIFTRV32Sail.fastEngine_load_inv_image
#audit_axioms LIFTRV32Sail.selectEngine_loaded
#audit_axioms LIFTRV32Sail.selectEngine_run_image
#audit_axioms LIFTRV32Sail.selectEngine_core_sound
-- milestone G3: `Fast_Engine`'s state as the target of the ISem compiler (`Generated_Engine/IfaceSound.lean`): its interface
-- lemmas against `archIface`, and the compiler's theorem on it, in the form M2.3's `fast_retire` takes
#audit_axioms LIFTRV32Sail.Generated_Engine.mem_read_cview
#audit_axioms LIFTRV32Sail.Generated_Engine.mem_write_cview
#audit_axioms LIFTRV32Sail.Generated_Engine.fastIface_sound
#audit_axioms LIFTRV32Sail.Generated_Engine.compileRun_arch
-- milestone G3: the 46 RV32I and M kinds as plain functions, generated by `isem_gen`, each proved equal
-- to the compiler's code of its term by `rfl`, checked by the kernel (`Generated_Engine/Funs.lean`)
#audit_axioms LIFTRV32Sail.Generated_Engine.gen_LUI.eq
#audit_axioms LIFTRV32Sail.Generated_Engine.gen_AUIPC.eq
#audit_axioms LIFTRV32Sail.Generated_Engine.gen_JAL.eq
#audit_axioms LIFTRV32Sail.Generated_Engine.gen_JALR.eq
#audit_axioms LIFTRV32Sail.Generated_Engine.gen_BEQ.eq
#audit_axioms LIFTRV32Sail.Generated_Engine.gen_BNE.eq
#audit_axioms LIFTRV32Sail.Generated_Engine.gen_BLT.eq
#audit_axioms LIFTRV32Sail.Generated_Engine.gen_BGE.eq
#audit_axioms LIFTRV32Sail.Generated_Engine.gen_BLTU.eq
#audit_axioms LIFTRV32Sail.Generated_Engine.gen_BGEU.eq
#audit_axioms LIFTRV32Sail.Generated_Engine.gen_LB.eq
#audit_axioms LIFTRV32Sail.Generated_Engine.gen_LH.eq
#audit_axioms LIFTRV32Sail.Generated_Engine.gen_LW.eq
#audit_axioms LIFTRV32Sail.Generated_Engine.gen_LBU.eq
#audit_axioms LIFTRV32Sail.Generated_Engine.gen_LHU.eq
#audit_axioms LIFTRV32Sail.Generated_Engine.gen_SB.eq
#audit_axioms LIFTRV32Sail.Generated_Engine.gen_SH.eq
#audit_axioms LIFTRV32Sail.Generated_Engine.gen_SW.eq
#audit_axioms LIFTRV32Sail.Generated_Engine.gen_ADDI.eq
#audit_axioms LIFTRV32Sail.Generated_Engine.gen_SLTI.eq
#audit_axioms LIFTRV32Sail.Generated_Engine.gen_SLTIU.eq
#audit_axioms LIFTRV32Sail.Generated_Engine.gen_XORI.eq
#audit_axioms LIFTRV32Sail.Generated_Engine.gen_ORI.eq
#audit_axioms LIFTRV32Sail.Generated_Engine.gen_ANDI.eq
#audit_axioms LIFTRV32Sail.Generated_Engine.gen_SLLI.eq
#audit_axioms LIFTRV32Sail.Generated_Engine.gen_SRLI.eq
#audit_axioms LIFTRV32Sail.Generated_Engine.gen_SRAI.eq
#audit_axioms LIFTRV32Sail.Generated_Engine.gen_ADD.eq
#audit_axioms LIFTRV32Sail.Generated_Engine.gen_SUB.eq
#audit_axioms LIFTRV32Sail.Generated_Engine.gen_SLL.eq
#audit_axioms LIFTRV32Sail.Generated_Engine.gen_SLT.eq
#audit_axioms LIFTRV32Sail.Generated_Engine.gen_SLTU.eq
#audit_axioms LIFTRV32Sail.Generated_Engine.gen_XOR.eq
#audit_axioms LIFTRV32Sail.Generated_Engine.gen_SRL.eq
#audit_axioms LIFTRV32Sail.Generated_Engine.gen_SRA.eq
#audit_axioms LIFTRV32Sail.Generated_Engine.gen_OR.eq
#audit_axioms LIFTRV32Sail.Generated_Engine.gen_AND.eq
#audit_axioms LIFTRV32Sail.Generated_Engine.gen_FENCE.eq
#audit_axioms LIFTRV32Sail.Generated_Engine.gen_MUL.eq
#audit_axioms LIFTRV32Sail.Generated_Engine.gen_MULH.eq
#audit_axioms LIFTRV32Sail.Generated_Engine.gen_MULHSU.eq
#audit_axioms LIFTRV32Sail.Generated_Engine.gen_MULHU.eq
#audit_axioms LIFTRV32Sail.Generated_Engine.gen_DIV.eq
#audit_axioms LIFTRV32Sail.Generated_Engine.gen_DIVU.eq
#audit_axioms LIFTRV32Sail.Generated_Engine.gen_REM.eq
#audit_axioms LIFTRV32Sail.Generated_Engine.gen_REMU.eq
-- milestone G3: the engine `generated` (`Generated_Engine/Step.lean`, `Generated_Engine/Sound.lean`, `EngineSound.lean`): every arm of its step
-- from the compiler's theorem and `semOf.sound`, its step as `RV32_Arch_Model`'s driver step on the view, its loops,
-- and its contract
#audit_axioms LIFTRV32Sail.Generated_Engine.genFin_spec
#audit_axioms LIFTRV32Sail.Generated_Engine.genK_spec
#audit_axioms LIFTRV32Sail.Generated_Engine.armK_stop
#audit_axioms LIFTRV32Sail.Generated_Engine.immI_s
#audit_axioms LIFTRV32Sail.Generated_Engine.immS_s
#audit_axioms LIFTRV32Sail.Generated_Engine.immB_s
#audit_axioms LIFTRV32Sail.Generated_Engine.immJ_s
#audit_axioms LIFTRV32Sail.Generated_Engine.immU_z
#audit_axioms LIFTRV32Sail.Generated_Engine.immU_f
#audit_axioms LIFTRV32Sail.Generated_Engine.arm3
#audit_axioms LIFTRV32Sail.Generated_Engine.arm2
#audit_axioms LIFTRV32Sail.Generated_Engine.itype_gen
#audit_axioms LIFTRV32Sail.Generated_Engine.load_gen
#audit_axioms LIFTRV32Sail.Generated_Engine.jalr_gen
#audit_axioms LIFTRV32Sail.Generated_Engine.rtype_gen
#audit_axioms LIFTRV32Sail.Generated_Engine.mul_gen
#audit_axioms LIFTRV32Sail.Generated_Engine.div_gen
#audit_axioms LIFTRV32Sail.Generated_Engine.rem_gen
#audit_axioms LIFTRV32Sail.Generated_Engine.shift_gen
#audit_axioms LIFTRV32Sail.Generated_Engine.utype_gen
#audit_axioms LIFTRV32Sail.Generated_Engine.branch_gen
#audit_axioms LIFTRV32Sail.Generated_Engine.store_gen
#audit_axioms LIFTRV32Sail.Generated_Engine.jal_gen
#audit_axioms LIFTRV32Sail.Generated_Engine.fence_gen
#audit_axioms LIFTRV32Sail.Generated_Engine.genStepF_spec
#audit_axioms LIFTRV32Sail.Generated_Engine.genStepF_stop
#audit_axioms LIFTRV32Sail.Generated_Engine.genStep_view
#audit_axioms LIFTRV32Sail.Generated_Engine.genLoop_eq
#audit_axioms LIFTRV32Sail.Generated_Engine.genLoopStats_loop
#audit_axioms LIFTRV32Sail.Generated_Engine.genRunStats_run
#audit_axioms LIFTRV32Sail.generatedEngine_run
#audit_axioms LIFTRV32Sail.generatedEngine_sound
#audit_axioms LIFTRV32Sail.generatedEngine_run_view
#audit_axioms LIFTRV32Sail.generatedEngine_load_inv
-- the RTL link for `lift_run`'s engines (`RTL_Link.lean`, milestone M3a)
#audit_axioms LIFTRV32Sail.lift_rtl_streams
-- milestone M4, C: `RV32_Arch_Model` decodes and executes the compressed instructions (`RV32_Arch_Model/Decode.lean`,
-- `RV32_Arch_Model/Exec.lean`): each compressed instruction executes as its base instruction (`expandC`); every
-- parcel decodes to a compressed instruction, never to `C_UNSUPPORTED`, so `RV32_Arch_Model`'s step never stops; the
-- frame of a step with a compressed store (`Fast_Arch_Proof/Frame.lean`)
#audit_axioms LIFTRV32Sail.RV32_Arch_Model.ext_decode_compressed
#audit_axioms LIFTRV32Sail.RV32_Arch_Model.execute_expandC
#audit_axioms LIFTRV32Sail.Fast_Arch_Proof.isC_expandC
#audit_axioms LIFTRV32Sail.Fast_Arch_Proof.execute_mem_base
#audit_axioms LIFTRV32Sail.Fast_Arch_Proof.execute_mem
#audit_axioms LIFTRV32Sail.Fast_Arch_Proof.isC_ext_decode_compressed
#audit_axioms LIFTRV32Sail.Fast_Arch_Proof.expandC_ext_decode
#audit_axioms LIFTRV32Sail.Fast_Arch_Proof.ext_decode_compressed_ne_store
#audit_axioms LIFTRV32Sail.Fast_Arch_Proof.ext_decode_compressed_ne_unsupported
#audit_axioms LIFTRV32Sail.Fast_Arch_Proof.run_hart_active_mem
#audit_axioms LIFTRV32Sail.Fast_Arch_Proof.run_hart_active_ne_unsupported
#audit_axioms LIFTRV32Sail.Fast_Arch_Proof.try_step_ne_unsupported
#audit_axioms LIFTRV32Sail.Fast_Arch_Proof.driverStep_isSome
-- milestone M4, C: G1 for the compressed instructions (`ISemTerms_Compressed.lean`): each one's term is its base
-- instruction's row (`expandC`); no new row, no new term
#audit_axioms LIFTRV32Sail.ISem.semOf_expandC_isSome
#audit_axioms LIFTRV32Sail.ISem.execute_C_eq_isem
-- milestone M4, C: no engine stops at a compressed instruction (`EngineSound.lean`)
#audit_axioms LIFTRV32Sail.runByStep_ne_unsupported
#audit_axioms LIFTRV32Sail.archRef_runN_ne_unsupported
#audit_axioms LIFTRV32Sail.engine_ne_unsupported
#audit_axioms LIFTRV32Sail.selectEngine_ne_unsupported
#audit_axioms LIFTRV32Sail.fastEngine_ne_unsupported
#audit_axioms LIFTRV32Sail.generatedEngine_ne_unsupported
-- milestone M5b, the engine `cached` (`Cached_Engine/Sound.lean`, `EngineSound.lean`): a fast step leaves `k`, so
-- HTIF's `done`, unchanged; the cache's reads, fills and drops; `CacheOK` kept by every step; one step of
-- `cached` is `Fast_Engine.stepF` under `CacheOK`; its run is `Fast_Engine.run`; its contract, from `fast`'s
#audit_axioms LIFTRV32Sail.Cached_Engine.stepF_next_k
#audit_axioms LIFTRV32Sail.Cached_Engine.stepF_next_done
#audit_axioms LIFTRV32Sail.Cached_Engine.run_eq
#audit_axioms LIFTRV32Sail.Cached_Engine.runStats_run
#audit_axioms LIFTRV32Sail.cachedEngine_run
#audit_axioms LIFTRV32Sail.cachedEngine_sound
#audit_axioms LIFTRV32Sail.cachedEngine_run_view
#audit_axioms LIFTRV32Sail.cachedEngine_load_inv
#audit_axioms LIFTRV32Sail.cachedEngine_ne_unsupported
-- milestone M5c, the engine block (`Block_Engine/Step.lean`): a page's array is read within its bound; a run of
-- blocks ends (its budget goes down at each instruction)
-- milestone M5c, the engine block (`Block_Engine/Sound.lean`, `EngineSound.lean`): every entry of the cache passes
-- the fetch guard (FetchOK, kept by every fast step of `cached`); the counters of s steps at once (adv);
-- the mtime bound (no interrupt takeable below irqBudget); an instruction in a block is `cached`'s arm;
-- a run of blocks is that many fast steps of `cached`'s loop; the loop and the run are `cached`'s, so Fast_Engine's;
-- the contract, from fast's
#audit_axioms LIFTRV32Sail.Block_Engine.run_eq_cache
#audit_axioms LIFTRV32Sail.Block_Engine.run_eq
#audit_axioms LIFTRV32Sail.Block_Engine.runStats_run
#audit_axioms LIFTRV32Sail.blockEngine_run
#audit_axioms LIFTRV32Sail.blockEngine_sound
#audit_axioms LIFTRV32Sail.blockEngine_run_view
#audit_axioms LIFTRV32Sail.blockEngine_load_inv
#audit_axioms LIFTRV32Sail.blockEngine_ne_unsupported
-- milestone G4, the instruction codes (`Instruction_Code/*.lean`): the contract every dispatch needs (the code's
-- arms in continuation style are their direct form's `elim`; `miss` only at the unknown instruction; a store
-- writes its own word; the code's step is `RV32_Arch_Model`'s driver step on the view), met by the hand-written arms
-- (their step is `Fast_Engine.stepF`) and by the generated arms (their step is `Generated_Engine.genStepF`)
#audit_axioms LIFTRV32Sail.Instruction_Code.stepOf
#audit_axioms LIFTRV32Sail.Instruction_Code.resultOf
#audit_axioms LIFTRV32Sail.Instruction_Code.Contract.stepOf_eq
#audit_axioms LIFTRV32Sail.Instruction_Code.align_of_ramOK
#audit_axioms LIFTRV32Sail.Instruction_Code.mod4_of_and3
#audit_axioms LIFTRV32Sail.Instruction_Code.mod2_of_and1
#audit_axioms LIFTRV32Sail.Instruction_Code.stepOf_hand
#audit_axioms LIFTRV32Sail.Instruction_Code.elim_ite
#audit_axioms LIFTRV32Sail.Instruction_Code.hand_exec_result
#audit_axioms LIFTRV32Sail.Instruction_Code.hand_result_miss
#audit_axioms LIFTRV32Sail.Instruction_Code.wr8_word_ok
#audit_axioms LIFTRV32Sail.Instruction_Code.wr16_word_ok
#audit_axioms LIFTRV32Sail.Instruction_Code.wr32_word_ok
#audit_axioms LIFTRV32Sail.Instruction_Code.hand_store_ok
#audit_axioms LIFTRV32Sail.Instruction_Code.handContract
#audit_axioms LIFTRV32Sail.Instruction_Code.and31_mod32
#audit_axioms LIFTRV32Sail.Instruction_Code.shl_rs2
#audit_axioms LIFTRV32Sail.Instruction_Code.shr_rs2
#audit_axioms LIFTRV32Sail.Instruction_Code.ashr32_rs2
#audit_axioms LIFTRV32Sail.Instruction_Code.stepOf_generated
#audit_axioms LIFTRV32Sail.Instruction_Code.next_elim
#audit_axioms LIFTRV32Sail.Instruction_Code.jump_elim
#audit_axioms LIFTRV32Sail.Instruction_Code.store_elim
#audit_axioms LIFTRV32Sail.Instruction_Code.next_kind
#audit_axioms LIFTRV32Sail.Instruction_Code.jump_kind
#audit_axioms LIFTRV32Sail.Instruction_Code.store_kind
#audit_axioms LIFTRV32Sail.Instruction_Code.generated_exec_result
#audit_axioms LIFTRV32Sail.Instruction_Code.generated_result_miss
#audit_axioms LIFTRV32Sail.Instruction_Code.generated_store_ok
#audit_axioms LIFTRV32Sail.Instruction_Code.generatedContract
-- milestone G4, the step dispatch (`Step_Dispatch/*.lean`), for any code with the contract: a fast step keeps `k`,
-- a step that stops keeps the state, the step is `RV32_Arch_Model`'s driver step on the view, the loop is
-- `runByStep`; for the hand code the loop is `Fast_Engine.loop`, for the generated code `genLoop`
#audit_axioms LIFTRV32Sail.Step_Dispatch.loop
#audit_axioms LIFTRV32Sail.Step_Dispatch.fin_next_k
#audit_axioms LIFTRV32Sail.Step_Dispatch.slowF_ne_next
#audit_axioms LIFTRV32Sail.Step_Dispatch.stepOf_next_k
#audit_axioms LIFTRV32Sail.Step_Dispatch.stepOf_stop
#audit_axioms LIFTRV32Sail.Step_Dispatch.step_view
#audit_axioms LIFTRV32Sail.Step_Dispatch.loop_eq
#audit_axioms LIFTRV32Sail.Step_Dispatch.run_eq_runByStep
#audit_axioms LIFTRV32Sail.Step_Dispatch.loop_hand
#audit_axioms LIFTRV32Sail.Step_Dispatch.loop_generated
#audit_axioms LIFTRV32Sail.Step_Dispatch.run_hand
#audit_axioms LIFTRV32Sail.Step_Dispatch.run_generated
-- milestone G4, the cache dispatch (`Cache_Dispatch/*.lean`), M5b's proof stated once for any code with the
-- contract: the cache's reads, fills and drops; `CacheOK` kept by every step; one step is the code's step
-- under `CacheOK`; the run is the step dispatch's; the engine contract by instantiation (`cached` at the
-- hand-written arms, `generated+cache` at the generated arms, `EngineSound.lean`)
#audit_axioms LIFTRV32Sail.Cache_Dispatch.stepC
#audit_axioms LIFTRV32Sail.Cache_Dispatch.loopC
#audit_axioms LIFTRV32Sail.Cache_Dispatch.pageIdx_toNat
#audit_axioms LIFTRV32Sail.Cache_Dispatch.slotIdx_toNat
#audit_axioms LIFTRV32Sail.Cache_Dispatch.key_of_word
#audit_axioms LIFTRV32Sail.Cache_Dispatch.word_of_key
#audit_axioms LIFTRV32Sail.Cache_Dispatch.slotOf_empty
#audit_axioms LIFTRV32Sail.Cache_Dispatch.cget_eq
#audit_axioms LIFTRV32Sail.Cache_Dispatch.cget_key
#audit_axioms LIFTRV32Sail.Cache_Dispatch.slotOf_replicate
#audit_axioms LIFTRV32Sail.Cache_Dispatch.usize_uset
#audit_axioms LIFTRV32Sail.Cache_Dispatch.uget_uset
#audit_axioms LIFTRV32Sail.Cache_Dispatch.pageOf_uset
#audit_axioms LIFTRV32Sail.Cache_Dispatch.slotOf_uset
#audit_axioms LIFTRV32Sail.Cache_Dispatch.pageOf_grow
#audit_axioms LIFTRV32Sail.Cache_Dispatch.pageOf_modTable
#audit_axioms LIFTRV32Sail.Cache_Dispatch.modTable_out
#audit_axioms LIFTRV32Sail.Cache_Dispatch.pageOf_out
#audit_axioms LIFTRV32Sail.Cache_Dispatch.slotOf_fillSlot
#audit_axioms LIFTRV32Sail.Cache_Dispatch.slotOf_clearSlot
#audit_axioms LIFTRV32Sail.Cache_Dispatch.cget_cset
#audit_axioms LIFTRV32Sail.Cache_Dispatch.cget_cclear
#audit_axioms LIFTRV32Sail.Cache_Dispatch.cget_cinval
#audit_axioms LIFTRV32Sail.Cache_Dispatch.cget_empty
#audit_axioms LIFTRV32Sail.Cache_Dispatch.cacheOK_empty
#audit_axioms LIFTRV32Sail.Cache_Dispatch.cacheOK_cset
#audit_axioms LIFTRV32Sail.Cache_Dispatch.cacheOK_store
#audit_axioms LIFTRV32Sail.Cache_Dispatch.forget_finC
#audit_axioms LIFTRV32Sail.Cache_Dispatch.cok_finC
#audit_axioms LIFTRV32Sail.Cache_Dispatch.forget_elim
#audit_axioms LIFTRV32Sail.Cache_Dispatch.cok_elim
#audit_axioms LIFTRV32Sail.Cache_Dispatch.missC_forget
#audit_axioms LIFTRV32Sail.Cache_Dispatch.missC_cok
#audit_axioms LIFTRV32Sail.Cache_Dispatch.stepC_sim
#audit_axioms LIFTRV32Sail.Cache_Dispatch.stepC_ok
#audit_axioms LIFTRV32Sail.Cache_Dispatch.loopC_eq
#audit_axioms LIFTRV32Sail.Cache_Dispatch.run_eq
#audit_axioms LIFTRV32Sail.Cache_Dispatch.loopCStats_loopC
#audit_axioms LIFTRV32Sail.Cache_Dispatch.runStats_run
#audit_axioms LIFTRV32Sail.cacheDispatchEngine_run
#audit_axioms LIFTRV32Sail.cacheDispatchEngine_sound
#audit_axioms LIFTRV32Sail.generatedCacheEngine_run
#audit_axioms LIFTRV32Sail.generatedCacheEngine_sound
#audit_axioms LIFTRV32Sail.generatedCacheEngine_load_inv
#audit_axioms LIFTRV32Sail.generatedCacheEngine_ne_unsupported
-- milestone G4, the block dispatch (`Block_Dispatch/*.lean`), M5c's proof stated once for any code with the
-- contract: a page's array read within its bound, a run of blocks ends; FetchOK kept by every fast step of
-- the cache dispatch; the counters of s steps at once (adv); the mtime bound; an instruction in a block is
-- the cache's arm; a run of blocks is that many steps of the cache dispatch's loop; the run is the cache
-- dispatch's, so the step dispatch's; the engine contract by instantiation (`block` at the hand-written arms,
-- `generated+block` at the generated arms, `EngineSound.lean`)
#audit_axioms LIFTRV32Sail.Block_Dispatch.execBlock
#audit_axioms LIFTRV32Sail.Block_Dispatch.loopB
#audit_axioms LIFTRV32Sail.Block_Dispatch.fetchOK_empty
#audit_axioms LIFTRV32Sail.Block_Dispatch.fetchOK_cset
#audit_axioms LIFTRV32Sail.Block_Dispatch.fetchOK_cclear
#audit_axioms LIFTRV32Sail.Block_Dispatch.fetchOK_cinval
#audit_axioms LIFTRV32Sail.Block_Dispatch.fok_finC
#audit_axioms LIFTRV32Sail.Block_Dispatch.fok_slow
#audit_axioms LIFTRV32Sail.Block_Dispatch.fok_elim
#audit_axioms LIFTRV32Sail.Block_Dispatch.missC_fok
#audit_axioms LIFTRV32Sail.Block_Dispatch.stepC_fok
#audit_axioms LIFTRV32Sail.Block_Dispatch.finC_eq
#audit_axioms LIFTRV32Sail.Block_Dispatch.or80_and
#audit_axioms LIFTRV32Sail.Block_Dispatch.and7f_or
#audit_axioms LIFTRV32Sail.Block_Dispatch.mipT_mipT
#audit_axioms LIFTRV32Sail.Block_Dispatch.adv_zero
#audit_axioms LIFTRV32Sail.Block_Dispatch.ticks_succ
#audit_axioms LIFTRV32Sail.Block_Dispatch.ofNat_succ
#audit_axioms LIFTRV32Sail.Block_Dispatch.adv_succ
#audit_axioms LIFTRV32Sail.Block_Dispatch.and_mie_or80
#audit_axioms LIFTRV32Sail.Block_Dispatch.and_mie_and7f
#audit_axioms LIFTRV32Sail.Block_Dispatch.mipT_and_mie
#audit_axioms LIFTRV32Sail.Block_Dispatch.noIrq_of_and
#audit_axioms LIFTRV32Sail.Block_Dispatch.noIrq_eq
#audit_axioms LIFTRV32Sail.Block_Dispatch.irqBudget_eq
#audit_axioms LIFTRV32Sail.Block_Dispatch.irq_adv
#audit_axioms LIFTRV32Sail.Block_Dispatch.budget_le_irq
#audit_axioms LIFTRV32Sail.Block_Dispatch.budget_le
#audit_axioms LIFTRV32Sail.Block_Dispatch.pageEnd_le
#audit_axioms LIFTRV32Sail.Block_Dispatch.lt_of_lt_pageEnd
#audit_axioms LIFTRV32Sail.Block_Dispatch.sub_one_lt
#audit_axioms LIFTRV32Sail.Block_Dispatch.storeEnd_res
#audit_axioms LIFTRV32Sail.Block_Dispatch.execI_res
#audit_axioms LIFTRV32Sail.Block_Dispatch.execI_unknown
#audit_axioms LIFTRV32Sail.Block_Dispatch.blockOK_get
#audit_axioms LIFTRV32Sail.Block_Dispatch.blockOK_cont
#audit_axioms LIFTRV32Sail.Block_Dispatch.blockOK_same
#audit_axioms LIFTRV32Sail.Block_Dispatch.blockOK_page
#audit_axioms LIFTRV32Sail.Block_Dispatch.loopC_fin
#audit_axioms LIFTRV32Sail.Block_Dispatch.stepC_hit
#audit_axioms LIFTRV32Sail.Block_Dispatch.simR_stay
#audit_axioms LIFTRV32Sail.Block_Dispatch.simR_step
#audit_axioms LIFTRV32Sail.Block_Dispatch.execBlock_sim
#audit_axioms LIFTRV32Sail.Block_Dispatch.enterBlock_sim
#audit_axioms LIFTRV32Sail.Block_Dispatch.loopB_eq
#audit_axioms LIFTRV32Sail.Block_Dispatch.run_eq_cache
#audit_axioms LIFTRV32Sail.Block_Dispatch.run_eq
#audit_axioms LIFTRV32Sail.Block_Dispatch.loopBStats_loopB
#audit_axioms LIFTRV32Sail.Block_Dispatch.runStats_run
#audit_axioms LIFTRV32Sail.blockDispatchEngine_run
#audit_axioms LIFTRV32Sail.blockDispatchEngine_sound
#audit_axioms LIFTRV32Sail.generatedBlockEngine_run
#audit_axioms LIFTRV32Sail.generatedBlockEngine_sound
#audit_axioms LIFTRV32Sail.generatedBlockEngine_load_inv
#audit_axioms LIFTRV32Sail.generatedBlockEngine_ne_unsupported
-- milestone G4, the knob engine (`Engine_Knobs.lean`, `Engine.lean`, `EngineSound.lean`): each knob engine is
-- called by its knobs' spelling, and every engine the knobs compose has the contract
#audit_axioms LIFTRV32Sail.knobEngine
#audit_axioms LIFTRV32Sail.knobEngine_name
#audit_axioms LIFTRV32Sail.knobEngine_sound
#audit_axioms LIFTRV32Sail.knobEngine_load_inv
-- milestone M6, checkpoints (`Fast_Engine/Ckpt.lean`, `Fast_Arch_Proof/Ckpt.lean`, `EngineSound.lean`): each field's
-- bytes give it back; the written pages give the pages back; `restore (save m) = .ok m` under `Fast_Engine`'s
-- invariant; the knob engines' contract field `ckpt`; `save` and `restore` themselves
#audit_axioms LIFTRV32Sail.Fast_Arch_Proof.decN_encN
#audit_axioms LIFTRV32Sail.Fast_Arch_Proof.takeN_append
#audit_axioms LIFTRV32Sail.Fast_Arch_Proof.decList_flatMap
#audit_axioms LIFTRV32Sail.Fast_Arch_Proof.decHtif_encHtif
#audit_axioms LIFTRV32Sail.Fast_Arch_Proof.decK_encK
#audit_axioms LIFTRV32Sail.Fast_Arch_Proof.decPagesAux_flatMap
#audit_axioms LIFTRV32Sail.Fast_Arch_Proof.foldl_setPage
#audit_axioms LIFTRV32Sail.Fast_Arch_Proof.foldl_written
#audit_axioms LIFTRV32Sail.Fast_Arch_Proof.decPages_encPages
#audit_axioms LIFTRV32Sail.Fast_Arch_Proof.decode_encode
#audit_axioms LIFTRV32Sail.Fast_Arch_Proof.restore_save
#audit_axioms LIFTRV32Sail.ckpt_fast_state
#audit_axioms LIFTRV32Sail.Fast_Engine.Ckpt.save
#audit_axioms LIFTRV32Sail.Fast_Engine.Ckpt.restore
-- the register file's size in its type (`Regs`, `Vector UInt32 33`) and register numbers with their bound
-- (`Reg`), so a register read or write has no bound check (`Fast_Engine/State.lean`, `Fast_Arch_Proof/Regs.lean`)
#audit_axioms LIFTRV32Sail.Fast_Engine.and31_lt
#audit_axioms LIFTRV32Sail.Fast_Engine.Reg.idx_lt
#audit_axioms LIFTRV32Sail.Fast_Engine.rdR_val
#audit_axioms LIFTRV32Sail.Fast_Engine.rs1R_val
#audit_axioms LIFTRV32Sail.Fast_Engine.rs2R_val
#audit_axioms LIFTRV32Sail.Fast_Arch_Proof.rget_eq
#audit_axioms LIFTRV32Sail.Fast_Arch_Proof.rset_toArray
#audit_axioms LIFTRV32Sail.Fast_Arch_Proof.rset_eq
#audit_axioms LIFTRV32Sail.Fast_Arch_Proof.rset_size
#audit_axioms LIFTRV32Sail.Fast_Arch_Proof.rset_zero
#audit_axioms LIFTRV32Sail.Fast_Arch_Proof.rX_bits_view
#audit_axioms LIFTRV32Sail.Fast_Arch_Proof.wX_bits_view
#audit_axioms LIFTRV32Sail.Fast_Arch_Proof.xOfArch_zero
-- the engines over the hand-written arms folded to the profile's `misa` (`Profile_Fold.lean`): each engine's
-- run equals its run with the folded loop (`@[csimp]`), so the compiled engines run the folded loops and every engine
-- theorem holds of them; the engines over the generated arms keep their own loops
#audit_axioms LIFTRV32Sail.Fast_Engine.K.withMisa_self
#audit_axioms LIFTRV32Sail.Fast_Engine.K.withMisa_of_eq
#audit_axioms LIFTRV32Sail.Profile_Fold.fin_next_k
#audit_axioms LIFTRV32Sail.Profile_Fold.slowF_ne_next
#audit_axioms LIFTRV32Sail.Profile_Fold.stepFM_next_k
#audit_axioms LIFTRV32Sail.Profile_Fold.profileMisa_eq
#audit_axioms LIFTRV32Sail.Profile_Fold.init_misa
#audit_axioms LIFTRV32Sail.Profile_Fold.stepFM_eq
#audit_axioms LIFTRV32Sail.Profile_Fold.stepF_next_k
#audit_axioms LIFTRV32Sail.Profile_Fold.loopFP_eq
#audit_axioms LIFTRV32Sail.Profile_Fold.run_eq_runFP
#audit_axioms LIFTRV32Sail.Profile_Fold.stepCFM_eq
#audit_axioms LIFTRV32Sail.Profile_Fold.stepCFM_of_eq
#audit_axioms LIFTRV32Sail.Profile_Fold.loopCP_eq
#audit_axioms LIFTRV32Sail.Profile_Fold.run_eq_runCP
#audit_axioms LIFTRV32Sail.Profile_Fold.execBlockFM_eq
#audit_axioms LIFTRV32Sail.Profile_Fold.enterBlockFM_eq
#audit_axioms LIFTRV32Sail.Profile_Fold.enterBlockFM_of_eq
#audit_axioms LIFTRV32Sail.Profile_Fold.loopBP_eq
#audit_axioms LIFTRV32Sail.Profile_Fold.run_eq_runBP
-- G4's speed passes (`Fast_Engine/Mem.lean`, `Cache_Dispatch/Step.lean`, `Block_Dispatch/Step.lean`): each compiled
-- form equals the form the proofs use (`@[csimp]`), so every existing theorem holds of the compiled code
#audit_axioms LIFTRV32Sail.Fast_Engine.pageOff_le
#audit_axioms LIFTRV32Sail.Fast_Engine.usize_ofNat_lit
#audit_axioms LIFTRV32Sail.Fast_Engine.pageOff_add
#audit_axioms LIFTRV32Sail.Fast_Engine.lt_of_add1
#audit_axioms LIFTRV32Sail.Fast_Engine.lt_of_add3
#audit_axioms LIFTRV32Sail.Fast_Engine.add1_of_add3
#audit_axioms LIFTRV32Sail.Fast_Engine.add2_of_add3
#audit_axioms LIFTRV32Sail.Fast_Engine.pget_of_lt
#audit_axioms LIFTRV32Sail.Fast_Engine.rd16_eq_rd16F
#audit_axioms LIFTRV32Sail.Fast_Engine.rd32_eq_rd32F
#audit_axioms LIFTRV32Sail.Fast_Engine.usize_upd
#audit_axioms LIFTRV32Sail.Fast_Engine.pset_eq_upd
#audit_axioms LIFTRV32Sail.Fast_Engine.put16_eq
#audit_axioms LIFTRV32Sail.Fast_Engine.put32_eq
#audit_axioms LIFTRV32Sail.Fast_Engine.wr16_eq_wr16F
#audit_axioms LIFTRV32Sail.Fast_Engine.wr32_eq_wr32F
#audit_axioms LIFTRV32Sail.Cache_Dispatch.execOf_unknown
#audit_axioms LIFTRV32Sail.Cache_Dispatch.stepC_eq_stepCF
#audit_axioms LIFTRV32Sail.Block_Dispatch.limOf_spec
#audit_axioms LIFTRV32Sail.Block_Dispatch.limOf_le
#audit_axioms LIFTRV32Sail.Block_Dispatch.limOf_sub_le
#audit_axioms LIFTRV32Sail.Block_Dispatch.limAt_eq
#audit_axioms LIFTRV32Sail.Block_Dispatch.limAt_le
#audit_axioms LIFTRV32Sail.Block_Dispatch.budAt_tgt
#audit_axioms LIFTRV32Sail.Block_Dispatch.toUInt64_succ
#audit_axioms LIFTRV32Sail.Block_Dispatch.budAt_succ
#audit_axioms LIFTRV32Sail.Block_Dispatch.budAt_pos
#audit_axioms LIFTRV32Sail.Block_Dispatch.budAt_sub_one
#audit_axioms LIFTRV32Sail.Block_Dispatch.hq_cont
#audit_axioms LIFTRV32Sail.Block_Dispatch.hq_tgt
#audit_axioms LIFTRV32Sail.Block_Dispatch.dec_cont
#audit_axioms LIFTRV32Sail.Block_Dispatch.dec_tgt
#audit_axioms LIFTRV32Sail.Block_Dispatch.limAt_tinv
#audit_axioms LIFTRV32Sail.Block_Dispatch.execBlockF_eq
#audit_axioms LIFTRV32Sail.Block_Dispatch.enterBlock_eq_enterBlockF
