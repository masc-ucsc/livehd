(module
  dbl
  (params)
  (files)
  (scalars)
  (effects)
  (patterns
    (pattern
      DBL
      (parcels 1)
      (mask 0xf007)
      (bits 0x1000)
      (prio 0)
      (fields (field rd (11 9)) (field rs1 (8 6)) (field rs2 (5 3)))
      (asm)))
  (illegal)
  (kinds
    (kind
      DBL
      (fields (rd 3) (rs1 3) (rs2 3))
      (body (wreg r (fld rd) (bin add (reg r (fld rs1)) (reg r (fld rs1))) ret))))
  (fns)
  (causes)
  (hooks))
