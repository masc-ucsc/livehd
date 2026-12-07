/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# The axiom gate of LIFT route 1 (`pass/ISA/RISCV/Sail_Refined_Simulator`)

Every theorem of the route gets an `#audit_axioms` line here (only `propext`, `Classical.choice`,
`Quot.sound`). A root of `.build-proj.sh`; nothing imports it.

It also imports `Arch` (`LIFTRVSail/Arch/*.lean`), the simulator `Fast` (`LIFTRVSail/Fast/*.lean`)
and the proof that `Fast` refines `Arch` (`LIFTRVSail/Proof/*.lean`), so `.build-proj.sh` builds
them, and gates their entry points: `Arch`'s step, its driver step with the clock, its decoder and
its reset state, and `Fast`'s step, run loop and start state rest on no axiom outside the three (no
`sorry`, no native evaluation).
-/
import LIFTRVSail.Profile
import LIFTRVSail.Arch.Step
import LIFTRVSail.Fast.Step
import LIFTRVSail.Fast.Lockstep
import LIFTRVSail.Proof.ArchFast
import LIFTRVSail.Proof.Loader
import LIFTRVSail.Engine
import LIFTRVSail.EngineSound
import LIFTRVSail.ISemTerms
import LIFTRVSail.ISemTermsC
import LIFTRVSail.EngineLockstep
import LIFTRVSail.Gen.IfaceSound
import LIFTRVSail.Gen.Funs
import LIFTRVSail.Gen.Sound
import LIFTRVSail.RTL
import LeanSemanticPrimitives.Projection.AxiomGate

#audit_axioms LIFTRVSail.rv32i_eq
#audit_axioms LIFTRVSail.Arch.try_step
#audit_axioms LIFTRVSail.Arch.driverStep
#audit_axioms LIFTRVSail.Arch.tick_clock
#audit_axioms LIFTRVSail.Arch.ext_decode
#audit_axioms LIFTRVSail.Arch.init
#audit_axioms LIFTRVSail.Fast.step
#audit_axioms LIFTRVSail.Fast.runN
#audit_axioms LIFTRVSail.Fast.loop
#audit_axioms LIFTRVSail.Fast.init
#audit_axioms LIFTRVSail.FastLockstep.stepK_map
-- `Fast` refines `Arch` (milestone M2.3, `Proof/ArchFast.lean`)
#audit_axioms LIFTRVSail.Fast.step_view
#audit_axioms LIFTRVSail.Fast.runN_view
#audit_axioms LIFTRVSail.Fast.loop_eq_runN
#audit_axioms LIFTRVSail.Fast.run_init
#audit_axioms LIFTRVSail.Fast.init_inv
#audit_axioms LIFTRVSail.Fast.view_init
#audit_axioms LIFTRVSail.Proof.stepF_spec
#audit_axioms LIFTRVSail.Proof.slowF_spec
#audit_axioms LIFTRVSail.Proof.driverStep_frame
#audit_axioms LIFTRVSail.Proof.view_ofArch
#audit_axioms LIFTRVSail.Proof.decode_spec
-- the loader (`Proof/Loader.lean`): `pagesOf` builds well-formed pages whose view is the image's memory
#audit_axioms LIFTRVSail.Proof.imageMem
#audit_axioms LIFTRVSail.Proof.writeBytesFrom_eq
#audit_axioms LIFTRVSail.Proof.memWrites_range
#audit_axioms LIFTRVSail.Proof.segsWrite_apply
#audit_axioms LIFTRVSail.Proof.pagesOf_ok
#audit_axioms LIFTRVSail.Proof.viewMem_pagesOf
#audit_axioms LIFTRVSail.Fast.load_inv
#audit_axioms LIFTRVSail.Fast.view_load
#audit_axioms LIFTRVSail.Fast.run_load
-- the engines (milestone M2.5, `Engine.lean`, `EngineSound.lean`): each one's contract, in M2.3's form,
-- and the selector's
#audit_axioms LIFTRVSail.archRef_runN
#audit_axioms LIFTRVSail.Fast.runN_eq_runByStep
#audit_axioms LIFTRVSail.Fast.loopStats_loop
#audit_axioms LIFTRVSail.Fast.runStats_run
#audit_axioms LIFTRVSail.fastEngine_run
#audit_axioms LIFTRVSail.fastEngine_sound
#audit_axioms LIFTRVSail.fastEngine_run_view
#audit_axioms LIFTRVSail.fastEngine_load_inv
#audit_axioms LIFTRVSail.compactX_eq
#audit_axioms LIFTRVSail.archStep_eq
#audit_axioms LIFTRVSail.archEngine_sound
#audit_axioms LIFTRVSail.archEngine_run_view
#audit_axioms LIFTRVSail.selectEngine_sound
#audit_axioms LIFTRVSail.selectEngine_run
#audit_axioms LIFTRVSail.fastEngine
#audit_axioms LIFTRVSail.archEngine
-- milestone G1, `ISem` (`ISemIface.lean`, `ISemTerms.lean`): `Arch`'s helpers as `ISem` operators; each
-- instruction kind's term equals `Arch.execute` (made and proved by `isem_table`); the dispatch `semOf`
#audit_axioms LIFTRVSail.ISem.translateAddr_eq
#audit_axioms LIFTRVSail.ISem.access_eq
#audit_axioms LIFTRVSail.ISem.bool_to_bits_eq
#audit_axioms LIFTRVSail.ISem.shift_right_arith_eq
#audit_axioms LIFTRVSail.ISem.sail_divu
#audit_axioms LIFTRVSail.ISem.sail_remu
#audit_axioms LIFTRVSail.ISem.sail_rem
#audit_axioms LIFTRVSail.ISem.sail_div32
#audit_axioms LIFTRVSail.ISem.sem_LUI.eq
#audit_axioms LIFTRVSail.ISem.sem_AUIPC.eq
#audit_axioms LIFTRVSail.ISem.sem_JAL.eq
#audit_axioms LIFTRVSail.ISem.sem_JALR.eq
#audit_axioms LIFTRVSail.ISem.sem_BEQ.eq
#audit_axioms LIFTRVSail.ISem.sem_BNE.eq
#audit_axioms LIFTRVSail.ISem.sem_BLT.eq
#audit_axioms LIFTRVSail.ISem.sem_BGE.eq
#audit_axioms LIFTRVSail.ISem.sem_BLTU.eq
#audit_axioms LIFTRVSail.ISem.sem_BGEU.eq
#audit_axioms LIFTRVSail.ISem.sem_LB.eq
#audit_axioms LIFTRVSail.ISem.sem_LH.eq
#audit_axioms LIFTRVSail.ISem.sem_LW.eq
#audit_axioms LIFTRVSail.ISem.sem_LBU.eq
#audit_axioms LIFTRVSail.ISem.sem_LHU.eq
#audit_axioms LIFTRVSail.ISem.sem_SB.eq
#audit_axioms LIFTRVSail.ISem.sem_SH.eq
#audit_axioms LIFTRVSail.ISem.sem_SW.eq
#audit_axioms LIFTRVSail.ISem.sem_ADDI.eq
#audit_axioms LIFTRVSail.ISem.sem_SLTI.eq
#audit_axioms LIFTRVSail.ISem.sem_SLTIU.eq
#audit_axioms LIFTRVSail.ISem.sem_XORI.eq
#audit_axioms LIFTRVSail.ISem.sem_ORI.eq
#audit_axioms LIFTRVSail.ISem.sem_ANDI.eq
#audit_axioms LIFTRVSail.ISem.sem_SLLI.eq
#audit_axioms LIFTRVSail.ISem.sem_SRLI.eq
#audit_axioms LIFTRVSail.ISem.sem_SRAI.eq
#audit_axioms LIFTRVSail.ISem.sem_ADD.eq
#audit_axioms LIFTRVSail.ISem.sem_SUB.eq
#audit_axioms LIFTRVSail.ISem.sem_SLL.eq
#audit_axioms LIFTRVSail.ISem.sem_SLT.eq
#audit_axioms LIFTRVSail.ISem.sem_SLTU.eq
#audit_axioms LIFTRVSail.ISem.sem_XOR.eq
#audit_axioms LIFTRVSail.ISem.sem_SRL.eq
#audit_axioms LIFTRVSail.ISem.sem_SRA.eq
#audit_axioms LIFTRVSail.ISem.sem_OR.eq
#audit_axioms LIFTRVSail.ISem.sem_AND.eq
#audit_axioms LIFTRVSail.ISem.sem_FENCE.eq
#audit_axioms LIFTRVSail.ISem.sem_MUL.eq
#audit_axioms LIFTRVSail.ISem.sem_MULH.eq
#audit_axioms LIFTRVSail.ISem.sem_MULHSU.eq
#audit_axioms LIFTRVSail.ISem.sem_MULHU.eq
#audit_axioms LIFTRVSail.ISem.sem_DIV.eq
#audit_axioms LIFTRVSail.ISem.sem_DIVU.eq
#audit_axioms LIFTRVSail.ISem.sem_REM.eq
#audit_axioms LIFTRVSail.ISem.sem_REMU.eq
-- milestone M4, the CSR and system instructions: the lemmas the reifier rewrites with, and each kind's term
#audit_axioms LIFTRVSail.ISem.csrop_CSRRW_beq
#audit_axioms LIFTRVSail.ISem.csrop_CSRRS_beq
#audit_axioms LIFTRVSail.ISem.csrop_CSRRC_beq
#audit_axioms LIFTRVSail.ISem.priv_user_beq_machine
#audit_axioms LIFTRVSail.ISem.priv_supervisor_beq_machine
#audit_axioms LIFTRVSail.ISem.priv_machine_beq_machine
#audit_axioms LIFTRVSail.ISem.get_Mstatus_TW_eq
#audit_axioms LIFTRVSail.ISem.sem_CSRRW.eq
#audit_axioms LIFTRVSail.ISem.sem_CSRRS.eq
#audit_axioms LIFTRVSail.ISem.sem_CSRRC.eq
#audit_axioms LIFTRVSail.ISem.sem_CSRRWI.eq
#audit_axioms LIFTRVSail.ISem.sem_CSRRSI.eq
#audit_axioms LIFTRVSail.ISem.sem_CSRRCI.eq
#audit_axioms LIFTRVSail.ISem.sem_ECALL.eq
#audit_axioms LIFTRVSail.ISem.sem_EBREAK.eq
#audit_axioms LIFTRVSail.ISem.sem_MRET.eq
#audit_axioms LIFTRVSail.ISem.sem_SRET.eq
#audit_axioms LIFTRVSail.ISem.sem_WFI.eq
#audit_axioms LIFTRVSail.ISem.sem_FENCEI.eq
#audit_axioms LIFTRVSail.ISem.sem_FENCE_TSO.eq
#audit_axioms LIFTRVSail.ISem.sem_FENCEI_RESERVED.eq
#audit_axioms LIFTRVSail.ISem.sem_FENCE_RESERVED.eq
#audit_axioms LIFTRVSail.ISem.sem_ILLEGAL.eq
#audit_axioms LIFTRVSail.ISem.semOf.sound
#audit_axioms LIFTRVSail.ISem.execute_eq_isem
#audit_axioms LIFTRVSail.ISem.archTable_sound
-- with the loader proved: the start of every engine, and the selector with no assumption
#audit_axioms LIFTRVSail.archStart_image
#audit_axioms LIFTRVSail.fastEngine_load_inv_image
#audit_axioms LIFTRVSail.selectEngine_loaded
#audit_axioms LIFTRVSail.selectEngine_run_image
-- milestone G3: `Fast`'s state as the target of the ISem compiler (`Gen/IfaceSound.lean`): its interface
-- lemmas against `archIface`, and the compiler's theorem on it, in the form M2.3's `fast_retire` takes
#audit_axioms LIFTRVSail.Gen.mem_read_cview
#audit_axioms LIFTRVSail.Gen.mem_write_cview
#audit_axioms LIFTRVSail.Gen.fastIface_sound
#audit_axioms LIFTRVSail.Gen.compileRun_arch
-- milestone G3: the 46 RV32I and M kinds as plain functions, generated by `isem_gen`, each proved equal
-- to the compiler's code of its term by `rfl`, checked by the kernel (`Gen/Funs.lean`)
#audit_axioms LIFTRVSail.Gen.gen_LUI.eq
#audit_axioms LIFTRVSail.Gen.gen_AUIPC.eq
#audit_axioms LIFTRVSail.Gen.gen_JAL.eq
#audit_axioms LIFTRVSail.Gen.gen_JALR.eq
#audit_axioms LIFTRVSail.Gen.gen_BEQ.eq
#audit_axioms LIFTRVSail.Gen.gen_BNE.eq
#audit_axioms LIFTRVSail.Gen.gen_BLT.eq
#audit_axioms LIFTRVSail.Gen.gen_BGE.eq
#audit_axioms LIFTRVSail.Gen.gen_BLTU.eq
#audit_axioms LIFTRVSail.Gen.gen_BGEU.eq
#audit_axioms LIFTRVSail.Gen.gen_LB.eq
#audit_axioms LIFTRVSail.Gen.gen_LH.eq
#audit_axioms LIFTRVSail.Gen.gen_LW.eq
#audit_axioms LIFTRVSail.Gen.gen_LBU.eq
#audit_axioms LIFTRVSail.Gen.gen_LHU.eq
#audit_axioms LIFTRVSail.Gen.gen_SB.eq
#audit_axioms LIFTRVSail.Gen.gen_SH.eq
#audit_axioms LIFTRVSail.Gen.gen_SW.eq
#audit_axioms LIFTRVSail.Gen.gen_ADDI.eq
#audit_axioms LIFTRVSail.Gen.gen_SLTI.eq
#audit_axioms LIFTRVSail.Gen.gen_SLTIU.eq
#audit_axioms LIFTRVSail.Gen.gen_XORI.eq
#audit_axioms LIFTRVSail.Gen.gen_ORI.eq
#audit_axioms LIFTRVSail.Gen.gen_ANDI.eq
#audit_axioms LIFTRVSail.Gen.gen_SLLI.eq
#audit_axioms LIFTRVSail.Gen.gen_SRLI.eq
#audit_axioms LIFTRVSail.Gen.gen_SRAI.eq
#audit_axioms LIFTRVSail.Gen.gen_ADD.eq
#audit_axioms LIFTRVSail.Gen.gen_SUB.eq
#audit_axioms LIFTRVSail.Gen.gen_SLL.eq
#audit_axioms LIFTRVSail.Gen.gen_SLT.eq
#audit_axioms LIFTRVSail.Gen.gen_SLTU.eq
#audit_axioms LIFTRVSail.Gen.gen_XOR.eq
#audit_axioms LIFTRVSail.Gen.gen_SRL.eq
#audit_axioms LIFTRVSail.Gen.gen_SRA.eq
#audit_axioms LIFTRVSail.Gen.gen_OR.eq
#audit_axioms LIFTRVSail.Gen.gen_AND.eq
#audit_axioms LIFTRVSail.Gen.gen_FENCE.eq
#audit_axioms LIFTRVSail.Gen.gen_MUL.eq
#audit_axioms LIFTRVSail.Gen.gen_MULH.eq
#audit_axioms LIFTRVSail.Gen.gen_MULHSU.eq
#audit_axioms LIFTRVSail.Gen.gen_MULHU.eq
#audit_axioms LIFTRVSail.Gen.gen_DIV.eq
#audit_axioms LIFTRVSail.Gen.gen_DIVU.eq
#audit_axioms LIFTRVSail.Gen.gen_REM.eq
#audit_axioms LIFTRVSail.Gen.gen_REMU.eq
-- milestone G3: the engine `gen` (`Gen/Step.lean`, `Gen/Sound.lean`, `EngineSound.lean`): every arm of its step
-- from the compiler's theorem and `semOf.sound`, its step as `Arch`'s driver step on the view, its loops,
-- and its contract
#audit_axioms LIFTRVSail.Gen.genFin_spec
#audit_axioms LIFTRVSail.Gen.genK_spec
#audit_axioms LIFTRVSail.Gen.armK_stop
#audit_axioms LIFTRVSail.Gen.immI_s
#audit_axioms LIFTRVSail.Gen.immS_s
#audit_axioms LIFTRVSail.Gen.immB_s
#audit_axioms LIFTRVSail.Gen.immJ_s
#audit_axioms LIFTRVSail.Gen.immU_z
#audit_axioms LIFTRVSail.Gen.immU_f
#audit_axioms LIFTRVSail.Gen.arm3
#audit_axioms LIFTRVSail.Gen.arm2
#audit_axioms LIFTRVSail.Gen.itype_gen
#audit_axioms LIFTRVSail.Gen.load_gen
#audit_axioms LIFTRVSail.Gen.jalr_gen
#audit_axioms LIFTRVSail.Gen.rtype_gen
#audit_axioms LIFTRVSail.Gen.mul_gen
#audit_axioms LIFTRVSail.Gen.div_gen
#audit_axioms LIFTRVSail.Gen.rem_gen
#audit_axioms LIFTRVSail.Gen.shift_gen
#audit_axioms LIFTRVSail.Gen.utype_gen
#audit_axioms LIFTRVSail.Gen.branch_gen
#audit_axioms LIFTRVSail.Gen.store_gen
#audit_axioms LIFTRVSail.Gen.jal_gen
#audit_axioms LIFTRVSail.Gen.fence_gen
#audit_axioms LIFTRVSail.Gen.genStepF_spec
#audit_axioms LIFTRVSail.Gen.genStepF_stop
#audit_axioms LIFTRVSail.Gen.genStep_view
#audit_axioms LIFTRVSail.Gen.genLoop_eq
#audit_axioms LIFTRVSail.Gen.genLoopStats_loop
#audit_axioms LIFTRVSail.Gen.genRunStats_run
#audit_axioms LIFTRVSail.genEngine_run
#audit_axioms LIFTRVSail.genEngine_sound
#audit_axioms LIFTRVSail.genEngine_run_view
#audit_axioms LIFTRVSail.genEngine_load_inv
-- the RTL link for `lift_run`'s engines (`RTL.lean`, milestone M3a)
#audit_axioms LIFTRVSail.lift_rtl_streams
-- milestone M4, C: `Arch` decodes and executes the compressed instructions (`Arch/Decode.lean`,
-- `Arch/Exec.lean`): each compressed instruction executes as its base instruction (`expandC`); every
-- parcel decodes to a compressed instruction, never to `C_UNSUPPORTED`, so `Arch`'s step never stops; the
-- frame of a step with a compressed store (`Proof/Frame.lean`)
#audit_axioms LIFTRVSail.Arch.ext_decode_compressed
#audit_axioms LIFTRVSail.Arch.execute_expandC
#audit_axioms LIFTRVSail.Proof.isC_expandC
#audit_axioms LIFTRVSail.Proof.execute_mem_base
#audit_axioms LIFTRVSail.Proof.execute_mem
#audit_axioms LIFTRVSail.Proof.isC_ext_decode_compressed
#audit_axioms LIFTRVSail.Proof.expandC_ext_decode
#audit_axioms LIFTRVSail.Proof.ext_decode_compressed_ne_store
#audit_axioms LIFTRVSail.Proof.ext_decode_compressed_ne_unsupported
#audit_axioms LIFTRVSail.Proof.run_hart_active_mem
#audit_axioms LIFTRVSail.Proof.run_hart_active_ne_unsupported
#audit_axioms LIFTRVSail.Proof.try_step_ne_unsupported
#audit_axioms LIFTRVSail.Proof.driverStep_isSome
-- milestone M4, C: G1 for the compressed instructions (`ISemTermsC.lean`): each one's term is its base
-- instruction's row (`expandC`); no new row, no new term
#audit_axioms LIFTRVSail.ISem.semOf_expandC_isSome
#audit_axioms LIFTRVSail.ISem.execute_C_eq_isem
-- milestone M4, C: no engine stops at a compressed instruction (`EngineSound.lean`)
#audit_axioms LIFTRVSail.runByStep_ne_unsupported
#audit_axioms LIFTRVSail.archRef_runN_ne_unsupported
#audit_axioms LIFTRVSail.engine_ne_unsupported
#audit_axioms LIFTRVSail.selectEngine_ne_unsupported
#audit_axioms LIFTRVSail.fastEngine_ne_unsupported
#audit_axioms LIFTRVSail.genEngine_ne_unsupported
-- milestone M5b, the engine cache (`Cache/Sound.lean`, `EngineSound.lean`): a fast step leaves `k`, so
-- HTIF's `done`, unchanged; the cache's reads, fills and drops; `CacheOK` kept by every step; one step of
-- `cache` is `Fast.stepF` under `CacheOK`; its run is `Fast.run`; its contract, from `fast`'s
#audit_axioms LIFTRVSail.Cache.stepF_eq
#audit_axioms LIFTRVSail.Cache.fin_next_k
#audit_axioms LIFTRVSail.Cache.slowF_ne_next
#audit_axioms LIFTRVSail.Cache.execF_next_k
#audit_axioms LIFTRVSail.Cache.stepF_next_k
#audit_axioms LIFTRVSail.Cache.stepF_next_done
#audit_axioms LIFTRVSail.Cache.key_of_word
#audit_axioms LIFTRVSail.Cache.word_of_key
#audit_axioms LIFTRVSail.Cache.cget_key
#audit_axioms LIFTRVSail.Cache.pageOf_grow
#audit_axioms LIFTRVSail.Cache.pageOf_modTable
#audit_axioms LIFTRVSail.Cache.cget_cset
#audit_axioms LIFTRVSail.Cache.cget_cclear
#audit_axioms LIFTRVSail.Cache.cget_cinval
#audit_axioms LIFTRVSail.Cache.cget_empty
#audit_axioms LIFTRVSail.Cache.cacheOK_empty
#audit_axioms LIFTRVSail.Cache.cacheOK_cset
#audit_axioms LIFTRVSail.Cache.cacheOK_store
#audit_axioms LIFTRVSail.Cache.cacheOK_wr8
#audit_axioms LIFTRVSail.Cache.cacheOK_wr16
#audit_axioms LIFTRVSail.Cache.cacheOK_wr32
#audit_axioms LIFTRVSail.Cache.forget_finC
#audit_axioms LIFTRVSail.Cache.cok_finC
#audit_axioms LIFTRVSail.Cache.execC_forget
#audit_axioms LIFTRVSail.Cache.execC_cok
#audit_axioms LIFTRVSail.Cache.missC_forget
#audit_axioms LIFTRVSail.Cache.missC_cok
#audit_axioms LIFTRVSail.Cache.stepC_sim
#audit_axioms LIFTRVSail.Cache.stepC_ok
#audit_axioms LIFTRVSail.Cache.loopC_eq
#audit_axioms LIFTRVSail.Cache.run_eq
#audit_axioms LIFTRVSail.Cache.loopCStats_loopC
#audit_axioms LIFTRVSail.Cache.runStats_run
#audit_axioms LIFTRVSail.cacheEngine_run
#audit_axioms LIFTRVSail.cacheEngine_sound
#audit_axioms LIFTRVSail.cacheEngine_run_view
#audit_axioms LIFTRVSail.cacheEngine_load_inv
#audit_axioms LIFTRVSail.cacheEngine_ne_unsupported
-- milestone M5c, the engine block (`Block/Step.lean`): a page's array is read within its bound; a run of
-- blocks ends (its budget goes down at each instruction)
#audit_axioms LIFTRVSail.Block.pageEnd_le
#audit_axioms LIFTRVSail.Block.lt_of_lt_pageEnd
#audit_axioms LIFTRVSail.Block.sub_one_lt
