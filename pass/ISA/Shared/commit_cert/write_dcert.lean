/- write_dcert.lean <module> <constant> <out.dcert>: render a certificate literal to its DCERT4 text
(`Compiler.CertIO.renderCert`), so the `.dcert` file and the literal agree by construction. Run with
`lean --run`, against `.olean-dev` and the literal's compiled module. -/
import Lean
import LeanSemanticPrimitives.Compiler.CertIOCodec
open Lean Compiler

unsafe def main (args : List String) : IO UInt32 := do
  match args with
  | [m, c, out] =>
    initSearchPath (← findSysroot)
    let env ← importModules #[{ module := m.toName }] {} (trustLevel := 1024)
    let d ← IO.ofExcept (env.evalConst DesignCert {} c.toName)
    IO.FS.writeBinFile out (CertIO.renderCert d)
    IO.println s!"write_dcert: {c} -> {out} ({(CertIO.renderCert d).size} bytes)"
    return 0
  | _ => IO.eprintln "usage: write_dcert <module> <constant> <out.dcert>"; return 2
