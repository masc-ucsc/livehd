(isa
  (config (name toy) (reg-width 16) (addr-width 16) (exts) (params (param VECTOR 16 256)))
  (state
    (files
      (file
        r
        (width 16)
        (index-width 3)
        (size 7)
        (shared true)
        (map (fixed 0) (slot 0) (slot 1) (slot 2) (slot 3) (slot 4) (slot 5) (slot 6))))
    (scalars
      (scalar f (bv 3) (reset 0) (shared false))
      (scalar epc (bv 16) (reset 0) (shared false))
      (scalar cause (bv 4) (reset 0) (shared false))
      (scalar tval (bv 16) (reset 0) (shared false))
      (scalar irq (bv 1) (reset 0) (shared false)))
    (spaces (space mem 16))
    (effects (effect reti (args) (res (bv 16)) (result (sreg epc)) (upds) (shared false))))
  (decode
    (parcel 16)
    (length (rule 0xf000 0xf000 2))
    (length-default 1)
    (patterns
      (pattern
        ADD
        (parcels 1)
        (mask 0xf007)
        (bits 0x1000)
        (prio 0)
        (fields (field rd (11 9)) (field rs1 (8 6)) (field rs2 (5 3)))
        (asm))
      (pattern NOP (parcels 1) (mask 0xffff) (bits 0x1000) (prio 1) (fields) (asm))
      (pattern
        SUB
        (parcels 1)
        (mask 0xf007)
        (bits 0x2000)
        (prio 0)
        (fields (field rd (11 9)) (field rs1 (8 6)) (field rs2 (5 3)))
        (asm))
      (pattern
        AND
        (parcels 1)
        (mask 0xf007)
        (bits 0x3000)
        (prio 0)
        (fields (field rd (11 9)) (field rs1 (8 6)) (field rs2 (5 3)))
        (asm))
      (pattern LI (parcels 1) (mask 0xf100) (bits 0x4000) (prio 0) (fields (field rd (11 9)) (field imm (7 0))) (asm))
      (pattern LD (parcels 1) (mask 0xf03f) (bits 0x5000) (prio 0) (fields (field rd (11 9)) (field rs1 (8 6))) (asm))
      (pattern ST (parcels 1) (mask 0xfe07) (bits 0x6000) (prio 0) (fields (field rs1 (8 6)) (field rs2 (5 3))) (asm))
      (pattern BZ (parcels 1) (mask 0xfe00) (bits 0x7000) (prio 0) (fields (field off (8 0))) (asm))
      (pattern BNZ (parcels 1) (mask 0xfe00) (bits 0x8000) (prio 0) (fields (field off (8 0))) (asm))
      (pattern SYS (parcels 1) (mask 0xff00) (bits 0x9000) (prio 0) (fields (field imm (7 0))) (asm))
      (pattern RETI (parcels 1) (mask 0xffff) (bits 0xa000) (prio 0) (fields) (asm))
      (pattern JR (parcels 1) (mask 0xfe3f) (bits 0xb000) (prio 0) (fields (field rs1 (8 6))) (asm))
      (pattern WAIT (parcels 1) (mask 0xffff) (bits 0xc000) (prio 0) (fields) (asm))
      (pattern
        LIW
        (parcels 2)
        (mask 0xf1ff)
        (bits 0xf000)
        (prio 0)
        (fields (field rd (11 9)) (field imm (31 16)))
        (asm))
      (pattern
        JAL
        (parcels 2)
        (mask 0xf1ff)
        (bits 0xf001)
        (prio 0)
        (fields (field rd (11 9)) (field imm (31 16)))
        (asm))
      (pattern
        BEQ
        (parcels 2)
        (mask 0xfe07)
        (bits 0xf002)
        (prio 0)
        (fields (field rs1 (8 6)) (field rs2 (5 3)) (field imm (31 16)))
        (asm)))
    (illegal (enc 1 0xf000 0x0)))
  (semantics
    (kinds
      (kind
        ADD
        (fields (rd 3) (rs1 3) (rs2 3))
        (body
          (wreg
            r
            (fld rd)
            (extract 0 16 (bin add (zext 17 (reg r (fld rs1))) (zext 17 (reg r (fld rs2)))))
            (wsreg
              f
              (call
                flags
                (extract 0 16 (bin add (zext 17 (reg r (fld rs1))) (zext 17 (reg r (fld rs2)))))
                (bit 16 (bin add (zext 17 (reg r (fld rs1))) (zext 17 (reg r (fld rs2))))))
              ret))))
      (kind NOP (fields) (body ret))
      (kind
        SUB
        (fields (rd 3) (rs1 3) (rs2 3))
        (body
          (wreg
            r
            (fld rd)
            (bin sub (reg r (fld rs1)) (reg r (fld rs2)))
            (wsreg
              f
              (call flags (bin sub (reg r (fld rs1)) (reg r (fld rs2))) (cmp ult (reg r (fld rs1)) (reg r (fld rs2))))
              ret))))
      (kind
        AND
        (fields (rd 3) (rs1 3) (rs2 3))
        (body
          (wreg
            r
            (fld rd)
            (bin and (reg r (fld rs1)) (reg r (fld rs2)))
            (wsreg f (call flags (bin and (reg r (fld rs1)) (reg r (fld rs2))) (blit false)) ret))))
      (kind LI (fields (rd 3) (imm 8)) (body (wreg r (fld rd) (sext 16 (fld imm)) ret)))
      (kind LD (fields (rd 3) (rs1 3)) (body (load mem read 2 (reg r (fld rs1)) (wreg r (fld rd) (var 0) ret))))
      (kind ST (fields (rs1 3) (rs2 3)) (body (store mem write 2 (reg r (fld rs1)) (reg r (fld rs2)) ret)))
      (kind
        BZ
        (fields (off 9))
        (body
          (ite
            (cmp eq (extract 0 1 (sreg f)) (lit 1 1))
            (setpc (bin add pc (sext 16 (concat (fld off) (lit 1 0)))) ret)
            ret)))
      (kind
        BNZ
        (fields (off 9))
        (body
          (ite
            (cmp eq (extract 0 1 (sreg f)) (lit 1 1))
            ret
            (setpc (bin add pc (sext 16 (concat (fld off) (lit 1 0)))) ret))))
      (kind SYS (fields (imm 8)) (body (trapAt exc npc)))
      (kind RETI (fields) (body (eff reti () (setpc (var 0) ret))))
      (kind JR (fields (rs1 3)) (body (setpc (reg r (fld rs1)) ret)))
      (kind WAIT (fields) (body wait))
      (kind LIW (fields (rd 3) (imm 16)) (body (wreg r (fld rd) (fld imm) ret)))
      (kind JAL (fields (rd 3) (imm 16)) (body (wreg r (fld rd) npc (setpc (fld imm) ret))))
      (kind
        BEQ
        (fields (rs1 3) (rs2 3) (imm 16))
        (body (ite (cmp eq (reg r (fld rs1)) (reg r (fld rs2))) (setpc (fld imm) ret) ret))))
    (fns
      (fn
        flags
        (args (bv 16) bool)
        (res (bv 3))
        (body (concat (ofBool (var 1)) (concat (ofBool (bit 15 (var 0))) (ofBool (cmp eq (var 0) (lit 16 0)))))))))
  (control
    (fetch mem)
    (commit sequential)
    (cause-width 4)
    (causes (cause exc 1))
    (illegal exc)
    (faults (read exc) (write exc) (rmw exc) (fetch exc))
    (vector (param VECTOR))
    (entry (sreg epc (var 2)) (sreg cause (var 0)) (sreg tval (var 1)))
    (ret reti)
    (hooks (hook irq (cond (cmp eq (sreg irq) (lit 1 1))) (cause exc) (ack (sreg irq (lit 1 0))))))
  (platform
    (regions (region ram mem 0x0 0x8000 ram) (region exit mem 0xff00 0x2 exit) (region ctr mem 0xff10 0x2 counter))
    (reset-pc 0x0))
  (hints (hot r f) (plain-ram ram) (block-ends BZ BNZ SYS RETI JR JAL BEQ) (invalidates)))
