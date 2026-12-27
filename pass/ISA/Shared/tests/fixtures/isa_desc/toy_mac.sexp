(module
  mac
  (params (param MAC_SHIFT 4 0))
  (files)
  (scalars (scalar acc (bv 16) (reset 0) (shared false)))
  (effects)
  (patterns
    (pattern
      MAC
      (parcels 1)
      (mask 0xf007)
      (bits 0xd000)
      (prio 0)
      (fields (field rd (11 9)) (field rs1 (8 6)) (field rs2 (5 3)))
      (asm)))
  (illegal)
  (kinds
    (kind
      MAC
      (fields (rd 3) (rs1 3) (rs2 3))
      (body
        (wsreg
          acc
          (bin add (sreg acc) (sh lshr (bin mul (reg r (fld rs1)) (reg r (fld rs2))) (param MAC_SHIFT)))
          (wreg
            r
            (fld rd)
            (bin add (sreg acc) (sh lshr (bin mul (reg r (fld rs1)) (reg r (fld rs2))) (param MAC_SHIFT)))
            ret)))))
  (fns)
  (causes)
  (hooks))
