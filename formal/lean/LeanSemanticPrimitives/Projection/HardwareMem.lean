/-
# Memory-aware hardware dispatch, in the SAME backend

A separate module so the original memory-free `hwS` and every theorem about it
stay byte-identical while this route is being proved.  Nothing here edits
`HardwareInterpreter`; `hwMemS` is built FROM `hwS` by adding functions, and the
whole program is resolved afresh by `resolveProgram`, so no pre-resolved numeric
function id is reused.

## What this increment does, precisely

* `srcValM` answers the two memory source forms and DELEGATES every other form to
  the original `srcVal`, so the scalar cases and the SHL/SRA/Sext work behind
  them are untouched:
    - `memImg i _ _`   -> the i-th encoded image of the state's memory list, or
      the ABSENT image (`[]`, zero-width zero) when the list is shorter --
      matching `sourceValue`'s `s.mems[idx]?.getD (fun _ => mk_bv 0 0)`;
    - `memConst _ dw ct` -> first-order initialised words built from `ct` with a
      zero default, so the word count is `contents.size` and the contents are
      preserved -- matching the reference bound, which is NOT `2 ^ aw`.
* `applyOpM` dispatches the real opcodes 26 (`Op_MemRead`), 27 (`Op_MemWrite`)
  and 28 (`Op_MemWriteBE`) to the corresponding object primitives, and 29
  (`Op_MemLoad n`) and 30 (`Op_MemToBus n`, decision #2) to the object
  functions `memLoadO` / `memToBusO` (each with a second alternative for a tree
  image, `loadR` / `packR`, built from the memory primitives), reading operands in certificate dependency
  order and taking the node width and the payload (`byte_w`, the entry count
  `n`) from the certificate; every other opcode DELEGATES to the original
  `applyOp`.

## What is STAGED and not claimed

`main` and `mkSources` are NOT rewired here: the memory-bearing state/result
encoding and the per-memory clock-controlled commit inside `main` are the next
increment.  So this module gives the SOURCE and OPERATOR dispatch only.  No
whole-step, adequacy or support credit follows from it, `SourceSupported`,
`OpSupported` and `memFree` are untouched, and the public route still refuses
memory-bearing designs.
-/
import LeanSemanticPrimitives.Projection.HardwareInterpreter
import LeanSemanticPrimitives.Projection.MemImage

namespace Projection
namespace HwMem
open Surface Compiler Projection.Hw

@[inline] private def R (x : String) : SExp := .ref x
@[inline] private def C (f : String) (as : List SExp) : SExp := .call f as
@[inline] private def P (p : Prim) (as : List SExp) : SExp := .prim p as

/-- The absent image, as an SExp: no words, zero-width zero default. -/
def absentImgE : SExp := .mk memImgTag [nil, P .bvMk [int 0, int 0]]

/-- `memAt(ms, i)` -- the i-th image, or the absent image when the list is
shorter.  This is `s.mems[idx]?.getD (fun _ => mk_bv 0 0)` in the object
language. -/
def fMemAt : SFun :=
  { name := "memAt", params := ["ms", "i"], inline := true
  , body := .ite (P .isNil [R "ms"]) absentImgE
              (.ite (P .eqI [R "i", int 0])
                 (P .hd [R "ms"])
                 (C "memAt" [P .tl [R "ms"], P .subI [R "i", int 1]])) }

/-- `romWords(ct, dw)` -- the ROM's initialised words, one `BV` per content
entry.  The length is the CONTENT count, so `contents.size` is preserved. -/
def fRomWords : SFun :=
  { name := "romWords", params := ["ct", "dw"], inline := true
  , body := .ite (P .isNil [R "ct"]) nil
              (cons (P .bvMk [R "dw", P .hd [R "ct"]])
                    (C "romWords" [P .tl [R "ct"], R "dw"])) }

/-- `srcValM(sd, inp, fq, ms)` -- the two memory source forms, everything else
delegated to the original `srcVal`. -/
def fSrcValM : SFun :=
  { name := "srcValM", params := ["sd", "inp", "fq", "ms"], inline := true
  , body :=
      .switch (R "sd")
        [ (tagSrcMemImg, ["i", "aw", "dw"], C "memAt" [R "ms", R "i"])
        , (tagSrcMemConst, ["aw", "dw", "ct"],
            .mk memImgTag [C "romWords" [R "ct", R "dw"], P .bvMk [R "dw", int 0]])
        , (tagSrcInput, ["idx", "w"],  C "srcVal" [R "sd", R "inp", R "fq"])
        , (tagSrcConst, ["w", "v"],    C "srcVal" [R "sd", R "inp", R "fq"])
        , (tagSrcFlopQ, ["idx", "w"],  C "srcVal" [R "sd", R "inp", R "fq"])
        , (tagSrcFlopQA, ["idx", "w", "ri", "rv", "al"],
                                       C "srcVal" [R "sd", R "inp", R "fq"]) ] }

/-- `applyOpM(op, w, deps, env, n)` -- opcodes 26 and 28 to the memory
primitives, in certificate dependency order, with the node width and the
payload; everything else delegated to the original `applyOp`. -/
private def fApplyOpM : SFun :=
  { name := "applyOpM", params := ["op", "w", "deps", "env", "n"], inline := true
  , body := .switch (R "op")
      [(tagOp, ["code", "pay"],
        .ite (P .eqI [R "code", int 26])
          -- Op_MemRead [mem, addr, enable] -> bv
          (P .memRead
            [ R "w"
            , C "slot" [R "env", R "n", P .hd [R "deps"]]
            , C "slot" [R "env", R "n", P .hd [P .tl [R "deps"]]]
            , C "slot" [R "env", R "n", P .hd [P .tl [P .tl [R "deps"]]]] ])
        (.ite (P .eqI [R "code", int 27])
          -- Op_MemWrite [mem, addr, data, enable] -> mem.  The PLAIN write:
          -- the enable is the whole operand under `bv_nonzero`, and the datum
          -- is stored raw.  Not a call into the byte-enabled write.
          (P .memWrite
            [ C "slot" [R "env", R "n", P .hd [R "deps"]]
            , C "slot" [R "env", R "n", P .hd [P .tl [R "deps"]]]
            , C "slot" [R "env", R "n", P .hd [P .tl [P .tl [R "deps"]]]]
            , C "slot" [R "env", R "n", P .hd [P .tl [P .tl [P .tl [R "deps"]]]]] ])
        (.ite (P .eqI [R "code", int 28])
          -- Op_MemWriteBE byte_w [mem, addr, data, byte_enable] -> mem
          (P .memWriteBE
            [ R "w"
            , C "slot" [R "env", R "n", P .hd [R "deps"]]
            , C "slot" [R "env", R "n", P .hd [P .tl [R "deps"]]]
            , C "slot" [R "env", R "n", P .hd [P .tl [P .tl [R "deps"]]]]
            , C "slot" [R "env", R "n", P .hd [P .tl [P .tl [P .tl [R "deps"]]]]]
            , R "pay" ])
        (.ite (P .eqI [R "code", int 29])
          -- Op_MemLoad n [mem, bus, enable] -> mem (decision #2)
          (C "memLoadO"
            [ R "w", R "pay"
            , C "slot" [R "env", R "n", P .hd [R "deps"]]
            , C "slot" [R "env", R "n", P .hd [P .tl [R "deps"]]]
            , C "slot" [R "env", R "n", P .hd [P .tl [P .tl [R "deps"]]]] ])
        (.ite (P .eqI [R "code", int 30])
          -- Op_MemToBus n [mem] -> bv (decision #2)
          (C "memToBusO" [R "w", R "pay", C "slot" [R "env", R "n", P .hd [R "deps"]]])
          (C "applyOp" [R "op", R "w", R "deps", R "env", R "n"]))))))] }

/-! ## The whole-cycle caller layer

`mkSourcesM` calls `srcValM` and threads the memory-image list; `evalNodesM`
calls `applyOpM`; `memNexts` builds the per-memory next state, each image
committed on ITS OWN clock -- `m.nextImg`'s slot when `firesAt edges m.clock`,
the EXACT prior image otherwise.  `mainM` is the new entry, consuming
`encDesign`, `encEdges`, `encInput` and the full `StateM` encoding, and producing
the memory-bearing result.

The scalar and flop helpers (`lenL`, `nthD`, `slot`, `nz`, `mkOutputs`,
`flopNexts`, `firesAt`, `capture`, every operator case) are REUSED unchanged, so
the SHL/SRA/Sext work and the clock/reset/async logic behind them are the same
code the memory-free route runs.

SLOT/VALUE KINDS.  A memory slot carries an encoded IMAGE, a scalar slot carries
a `BV`.  `mkOutputs` coerces its slot with the scalar reading, so an output whose
slot names a MEMORY would be mis-read.  That is not silently assumed away: it is
an explicit shape premise on admitted designs, recorded in the obligations, and
no design is admitted yet. -/

private def fMkSourcesM : SFun :=
  { name := "mkSourcesM", params := ["srcs", "inp", "fq", "ms", "acc"], inline := true
  , body := .ite (P .isNil [R "srcs"]) (R "acc")
              (C "mkSourcesM"
                 [ P .tl [R "srcs"], R "inp", R "fq", R "ms"
                 , cons (C "srcValM" [P .hd [R "srcs"], R "inp", R "fq", R "ms"])
                        (R "acc") ]) }

private def fEvalNodeM : SFun :=
  { name := "evalNodeM", params := ["nd", "env", "n"], inline := true
  , body := .switch (R "nd")
              [(tagNode, ["op", "w", "deps", "org"],
                C "applyOpM" [R "op", R "w", R "deps", R "env", R "n"])] }

private def fEvalNodesM : SFun :=
  { name := "evalNodesM", params := ["nodes", "env", "n"], inline := true
  , body := .ite (P .isNil [R "nodes"]) (R "env")
              (C "evalNodesM"
                 [ P .tl [R "nodes"]
                 , cons (C "evalNodeM" [P .hd [R "nodes"], R "env", R "n"]) (R "env")
                 , P .addI [R "n", int 1] ]) }

/-! ### A memory's commit table (DCERT3, decision #9)

A memory on more than one clock carries a commit table. Each function below
mirrors ONE definition of `Compiler.MemDomains` / `srcMemNext`, so each proof is
structural: `bitAt` is `Nat.testBit`, `log2O` is `Nat.log2`, `spanO` is the
`domSpan` fold, `inDomO` is `inDom`, and `allFireO` / `firedIsO` walk
`List.range domSpan` from `k` on. -/

/-- `bitAt(m, k)` -- bit `k` of `m` (`Nat.testBit`, for `m, k ≥ 0`). -/
def fBitAt : SFun :=
  { name := "bitAt", params := ["m", "k"], inline := true
  , body := .ite (P .eqI [R "k", int 0])
              (P .eqI [P .modI [R "m", int 2], int 1])
              (C "bitAt" [P .divI [R "m", int 2], P .subI [R "k", int 1]]) }

/-- `log2O(n)` -- `Nat.log2`. -/
def fLog2O : SFun :=
  { name := "log2O", params := ["n"], inline := true
  , body := .ite (P .ltI [R "n", int 2]) (int 0)
              (P .addI [C "log2O" [P .divI [R "n", int 2]], int 1]) }

/-- `spanO(a, cms)` -- `domSpan`: the fold `max a (mask.log2 + 1)` over the
table, from `a`. -/
def fSpanO : SFun :=
  { name := "spanO", params := ["a", "cms"], inline := true
  , body := .ite (P .isNil [R "cms"]) (R "a")
              (.switch (P .hd [R "cms"])
                [(tagCommit, ["mask", "nxt"],
                  lets [("b", P .addI [C "log2O" [R "mask"], int 1])]
                    (C "spanO" [.ite (P .leI [R "a", R "b"]) (R "b") (R "a"),
                                P .tl [R "cms"]]))]) }

/-- `anyBit(cms, k)` -- some table entry's mask has bit `k`. -/
def fAnyBit : SFun :=
  { name := "anyBit", params := ["cms", "k"], inline := true
  , body := .ite (P .isNil [R "cms"]) (bool false)
              (.switch (P .hd [R "cms"])
                [(tagCommit, ["mask", "nxt"],
                  .ite (C "bitAt" [R "mask", R "k"]) (bool true)
                       (C "anyBit" [P .tl [R "cms"], R "k"]))]) }

/-- `inDomO(ck, cms, k)` -- `inDom`: clock `k` is one of the memory's. -/
def fInDomO : SFun :=
  { name := "inDomO", params := ["ck", "cms", "k"], inline := true
  , body := .ite (P .eqI [R "k", R "ck"]) (bool true) (C "anyBit" [R "cms", R "k"]) }

/-- `allFireO(edges, ck, cms, k, sp)` -- `allFire`, from clock `k` up to `sp`:
every clock of the memory fired. -/
def fAllFireO : SFun :=
  { name := "allFireO", params := ["edges", "ck", "cms", "k", "sp"], inline := true
  , body := .ite (P .ltI [R "k", R "sp"])
              (.ite (.ite (C "inDomO" [R "ck", R "cms", R "k"])
                          (C "firesAt" [R "edges", R "k"]) (bool true))
                    (C "allFireO" [R "edges", R "ck", R "cms", P .addI [R "k", int 1], R "sp"])
                    (bool false))
              (bool true) }

/-- `firedIsO(edges, ck, cms, mask, k, sp)` -- `firedIs`, from clock `k` up to
`sp`: the clocks that fired are exactly the mask's. -/
def fFiredIsO : SFun :=
  { name := "firedIsO", params := ["edges", "ck", "cms", "mask", "k", "sp"], inline := true
  , body := .ite (P .ltI [R "k", R "sp"])
              (lets [("f", .ite (C "inDomO" [R "ck", R "cms", R "k"])
                                (C "firesAt" [R "edges", R "k"]) (bool false))]
                (.ite (.ite (C "bitAt" [R "mask", R "k"]) (R "f") (P .notB [R "f"]))
                      (C "firedIsO" [R "edges", R "ck", R "cms", R "mask",
                                     P .addI [R "k", int 1], R "sp"])
                      (bool false)))
              (bool true) }

/-- `pickO(edges, ck, cms, rest, sp, env, n, held)` -- the image of the first
entry of `rest` whose clock set fired exactly (`find? firedIs`); `held` when
none.

It returns the IMAGE, reading `slot` at each entry's own (static) index. Returning
the chosen INDEX instead would make it dynamic (it depends on the edges), and
binding-time analysis gives `slot` one signature for every call site, so every
`slot` read in the program would turn dynamic and the specializer could no
longer unfold it. -/
def fPickO : SFun :=
  { name := "pickO", params := ["edges", "ck", "cms", "rest", "sp", "env", "n", "held"]
  , inline := true
  , body := .ite (P .isNil [R "rest"]) (R "held")
              (.switch (P .hd [R "rest"])
                [(tagCommit, ["mask", "nxt"],
                  .ite (C "firedIsO" [R "edges", R "ck", R "cms", R "mask", int 0, R "sp"])
                       (C "slot" [R "env", R "n", R "nxt"])
                       (C "pickO" [R "edges", R "ck", R "cms", P .tl [R "rest"], R "sp",
                                   R "env", R "n", R "held"]))]) }

/-! ### Whole-array operators (decision #2)

`Op_MemLoad n` loads entries `0 .. n-1` of an image from one bus and
`Op_MemToBus n` packs them into one bus (`cert_mem_load`, `cert_mem_to_bus`).
Each recursion is bounded by the STATIC entry count `n` (the index is tested
against `n` before the dynamic word list is), so the specializer unfolds it `n`
times and no further. -/

/-- `pow2O(k)` -- `2 ^ k` for `k ≥ 0`. -/
def fPow2O : SFun :=
  { name := "pow2O", params := ["k"], inline := true
  , body := .ite (P .leI [R "k", int 0]) (int 1)
              (P .mulI [int 2, C "pow2O" [P .subI [R "k", int 1]]]) }

/-- `loadW(ws, rest, i, n, dw, p)` -- the loaded word list: from index `i`, while
`i < n`, word `i` becomes the low `dw` bits of `rest` (the bus shifted right by
`i * dw`, `p = 2 ^ dw`); from `n` on the words are unchanged. -/
def fLoadW : SFun :=
  { name := "loadW", params := ["ws", "rest", "i", "n", "dw", "p"], inline := true
  , body := .ite (P .ltI [R "i", R "n"])
              (.ite (P .isNil [R "ws"]) nil
                 (cons (P .bvMk [R "dw", R "rest"])
                       (C "loadW" [P .tl [R "ws"], P .divI [R "rest", R "p"],
                                   P .addI [R "i", int 1], R "n", R "dw", R "p"])))
              (R "ws") }

/-- `memLoadO(w, n, img, bus, en)` -- `Op_MemLoad n`: when the enable is nonzero,
the image with entries `0 .. n-1` loaded from the bus (`w`-bit entries); else
the image itself. -/
def fMemLoadO : SFun :=
  { name := "memLoadO", params := ["w", "n", "img", "bus", "en"], inline := true
  , body := .ite (C "nz" [R "en"])
              (.switch (R "img")
                [(memImgTag, ["ws", "df"],
                  .mk memImgTag
                    [C "loadW" [R "ws", P .bvUint [R "bus"], int 0, R "n", R "w",
                                C "pow2O" [R "w"]],
                     R "df"]),
                 -- a tree image (`memTreeTag`): the same words loaded through the plain
                 -- write primitive, `loadR`
                 (memTreeTag, ["tr", "df", "nn", "hh"],
                  C "loadR" [R "img", int 0, R "n", R "w", C "pow2O" [R "w"],
                             P .bvUint [R "bus"], R "nn"])])
              (R "img") }

/-- `packW(ws, df, i, n, p)` -- entries `i .. n-1` (a missing word reads `df`),
each cut by `p = 2 ^ d`, packed with entry `i` lowest (Horner form). -/
def fPackW : SFun :=
  { name := "packW", params := ["ws", "df", "i", "n", "p"], inline := true
  , body := .ite (P .ltI [R "i", R "n"])
              (.ite (P .isNil [R "ws"])
                 (P .addI [P .modI [P .bvUint [R "df"], R "p"],
                           P .mulI [R "p", C "packW" [R "ws", R "df", P .addI [R "i", int 1],
                                                       R "n", R "p"]]])
                 (P .addI [P .modI [P .bvUint [P .hd [R "ws"]], R "p"],
                           P .mulI [R "p", C "packW" [P .tl [R "ws"], R "df",
                                                       P .addI [R "i", int 1], R "n", R "p"]]]))
              (int 0) }

/-- `memToBusO(w, n, img)` -- `Op_MemToBus n`: entries `0 .. n-1`, each `w / n`
bits, as one `w`-bit bus, entry 0 lowest. -/
def fMemToBusO : SFun :=
  { name := "memToBusO", params := ["w", "n", "img"], inline := true
  , body := .switch (R "img")
              [(memImgTag, ["ws", "df"],
                P .bvMk [R "w", C "packW" [R "ws", R "df", int 0, R "n",
                                           C "pow2O" [P .divI [R "w", R "n"]]]]),
               -- a tree image (`memTreeTag`): the same entries read through the read
               -- primitive, `packR`
               (memTreeTag, ["tr", "df", "nn", "hh"],
                P .bvMk [R "w", C "packR" [R "img", int 0, R "n",
                                           C "pow2O" [P .divI [R "w", R "n"]],
                                           P .divI [R "w", R "n"]]])] }

/-- `loadR(img, i, n, dw, p, rest, nn)` -- `loadW` on a TREE image (`memLoadO`'s tree case):
while `i < n` and `i < nn` (the tree's word count), word `i` becomes the low `dw` bits of `rest`
(the bus shifted right by `i * dw`, `p = 2 ^ dw`), written with the plain write primitive at
address `i` (an `i + 1`-bit address, which holds `i`) under enable 1. From there on the image is
unchanged. -/
def fLoadR : SFun :=
  { name := "loadR", params := ["img", "i", "n", "dw", "p", "rest", "nn"], inline := true
  , body := .ite (P .ltI [R "i", R "n"])
              (.ite (P .ltI [R "i", R "nn"])
                (C "loadR"
                  [.prim .memWrite [R "img", P .bvMk [P .addI [R "i", int 1], R "i"],
                                    P .bvMk [R "dw", R "rest"], P .bvMk [int 1, int 1]],
                   P .addI [R "i", int 1], R "n", R "dw", R "p", P .divI [R "rest", R "p"],
                   R "nn"])
                (R "img"))
              (R "img") }

/-- `packR(img, i, n, p, d)` -- `packW` on a TREE image (`memToBusO`'s tree case): entries
`i .. n-1`, each read with the read primitive at `d` bits (address `i`, an `i + 1`-bit address;
a missing word reads the default), cut by `p = 2 ^ d`, packed with entry `i` lowest. -/
def fPackR : SFun :=
  { name := "packR", params := ["img", "i", "n", "p", "d"], inline := true
  , body := .ite (P .ltI [R "i", R "n"])
              (P .addI
                [P .modI [P .bvUint [.prim .memRead [R "d", R "img",
                                                     P .bvMk [P .addI [R "i", int 1], R "i"],
                                                     P .bvMk [int 1, int 1]]], R "p"],
                 P .mulI [R "p", C "packR" [R "img", P .addI [R "i", int 1], R "n", R "p",
                                            R "d"]]])
              (int 0) }

/-- `heldO(aimg, env, n, ms, idx)` -- what a memory keeps on a step it does not
commit (`srcMemHeld`): the stored image, or with an ASYNCHRONOUS whole-array
reset (`asyncImg`, decision #2) the image at that slot. `aimg` is the encoded
`Option Nat` -- static, so the test unfolds. -/
def fHeldO : SFun :=
  { name := "heldO", params := ["aimg", "env", "n", "ms", "idx"], inline := true
  , body := .ite (P .isNil [R "aimg"]) (C "memAt" [R "ms", R "idx"])
              (C "slot" [R "env", R "n", P .hd [R "aimg"]]) }

/-- One memory's next image (`srcMemNext`). With no commit table: `m.nextImg`'s
slot when its own clock fires, the held image (`heldO`: the exact prior image,
or an asynchronous reset's image) when quiet. With one: that slot when ALL its
clocks fired, the entry naming exactly the clocks that fired, else the held
image. -/
private def fMemNext : SFun :=
  { name := "memNext", params := ["m", "edges", "env", "n", "ms", "idx"], inline := true
  , body := .switch (R "m")
              [(tagMemory, ["aw", "dw", "nxt", "ck", "init", "cms", "aimg", "depth"],
                .ite (P .isNil [R "cms"])
                  (.ite (C "firesAt" [R "edges", R "ck"])
                        (C "slot" [R "env", R "n", R "nxt"])
                        (C "heldO" [R "aimg", R "env", R "n", R "ms", R "idx"]))
                  (lets [("sp", C "spanO" [P .addI [R "ck", int 1], R "cms"])]
                    (.ite (C "allFireO" [R "edges", R "ck", R "cms", int 0, R "sp"])
                          (C "slot" [R "env", R "n", R "nxt"])
                          (C "pickO" [R "edges", R "ck", R "cms", R "cms", R "sp",
                                      R "env", R "n",
                                      C "heldO" [R "aimg", R "env", R "n", R "ms", R "idx"]]))))] }

private def fMemNexts : SFun :=
  { name := "memNexts", params := ["mems", "edges", "env", "n", "ms", "idx"], inline := true
  , body := .ite (P .isNil [R "mems"]) nil
              (cons (C "memNext"
                       [P .hd [R "mems"], R "edges", R "env", R "n", R "ms", R "idx"])
                    (C "memNexts"
                       [P .tl [R "mems"], R "edges", R "env", R "n", R "ms",
                        P .addI [R "idx", int 1]])) }

/-- The memory-aware whole cycle. -/
private def fMainM : SFun :=
  { name := "mainM", params := ["d", "edges", "inp", "st"], inline := false
  , body :=
      .switch (R "d")
        [(tagDesign, ["srcs", "nodes", "outs", "flops", "mems", "clks"],
          .switch (R "st")
            [(StateM.tagStateM, ["fq", "ms"],
              lets
                [ ("nsrc", C "lenL" [R "srcs"])
                , ("nnod", C "lenL" [R "nodes"])
                , ("nall", P .addI [R "nsrc", R "nnod"])
                , ("env0", C "mkSourcesM" [R "srcs", R "inp", R "fq", R "ms", nil])
                , ("env",  C "evalNodesM" [R "nodes", R "env0", R "nsrc"])
                , ("os",   C "mkOutputs" [R "outs", R "env", R "nall"])
                , ("nf",   C "flopNexts"
                             [R "flops", R "edges", R "env", R "nall", R "fq", int 0])
                , ("nm",   C "memNexts"
                             [R "mems", R "edges", R "env", R "nall", R "ms", int 0])
                ]
                (.mk StateM.tagResultM
                   [.mk StateM.tagStateM [R "nf", R "nm"], R "os"]))])] }

/-- The memory-aware program: the original `hwS` with the new functions ADDED.  No
existing function is edited, so the memory-free route is literally the same
code, and `resolveProgram` assigns every id afresh. -/
def hwMemS : SProgram :=
  { funs := hwS.funs ++ [fMemAt, fRomWords, fSrcValM, fApplyOpM,
                         fMkSourcesM, fEvalNodeM, fEvalNodesM, fMemNext, fMemNexts, fMainM,
                         -- the commit table (decision #9), after `mainM` so no id moves
                         fBitAt, fLog2O, fSpanO, fAnyBit, fInDomO, fAllFireO, fFiredIsO, fPickO,
                         -- the whole-array operators (decision #2), after them
                         fPow2O, fLoadW, fMemLoadO, fPackW, fMemToBusO,
                         -- the asynchronous reset's held image (decision #2)
                         fHeldO,
                         -- the whole-array operators on a tree image, after them
                         fLoadR, fPackR]
  , entry := "mainM" }

def hwMemResolved : Except String (Program × List Bool) := resolveProgram hwMemS

def hwMemP : Program := match hwMemResolved with | .ok (p, _) => p | .error _ => ⟨[], 0⟩
def hwMemInl : List Bool := match hwMemResolved with | .ok (_, i) => i | .error _ => []

/-- The resolved index of a function, by name -- used to call the new dispatch
entries directly.  `none` would mean the program failed to resolve. -/
def idOf (n : String) : Option Nat := Surface.idxOf (hwMemS.funs.map SFun.name) n

end HwMem
end Projection
