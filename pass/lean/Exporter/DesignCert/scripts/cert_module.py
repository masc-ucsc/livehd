#!/usr/bin/env python3
"""The certificate half of an emitted `<Top>_Lgraph.lean`, as a module of its own.

    cert_module.py <Top>_Lgraph.lean <out.lean> [--rename <constant>=<new constant>] [--namespace <ns>]

A theorem file that names a design by its Lean literal (`sym_refmap ... emit:f1:<file> lit`)
imports the module that defines `<Top>_designCert`. lhd's file is that module, but it imports
`Compiler.CompileDesign` (Mathlib) and holds the compiler's theorems, whose checks run over the
whole design while the file builds (with `native_decide`, a 54k-node core's file was still
building after 71 min; they are kernel decisions now). The theorem file needs only the
definition. This writes it:

  * the text before the residual half, cut where `cert_cut.residual_cut` cuts (the boundary
    `make_sim_launcher.py` and `direct_sweep.py` use), so the definition is lhd's, byte for byte;
  * its import redirected to `Compiler.CertIOCodec` (Mathlib-free: it builds against
    `formal/lean/.olean-dev`);
  * `set_option compiler.extract_closed false` before it: the code generator's closed-term
    extraction searches each inner array literal against the rest of the term, quadratic in the
    design. On that core it was still in that search after 14 min; without it the whole code
    generation took 56 s, and the module 4 min and 6.3 GB. A theorem file's `#guard` evaluates
    the definition, so it must be compiled.

`--rename` renames the constant and `--namespace` puts it in a namespace: a copy under another
name, so that two designs with the same top name can be imported together (`litI:`/`litS:`).

The theorem file's guards tie whatever this writes to the certificate file (`renderCert` of the
constant is the file's bytes) and to the certificate sym_refmap checked (its design hash), so a
cut in the wrong place, or a wrong design, fails that file's build. A boundary that cannot be
located is an error here, never a guess.
"""
import argparse
import os
import re
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import cert_cut  # noqa: E402

IMPORT = "import LeanSemanticPrimitives.Compiler.CompileDesign\n"
CERT_RE = re.compile(r"^def\s+(\w+)_designCert\s*:\s*DesignCert", re.M)


def main():
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("src")
    ap.add_argument("out")
    ap.add_argument("--rename", help="<constant>=<new constant>")
    ap.add_argument("--namespace")
    a = ap.parse_args()
    text = open(a.src, encoding="utf-8").read()
    cut, why = cert_cut.residual_cut(text)
    if cut is None:
        sys.exit(f"{a.src}: {why}")
    kept = text[:cut].rstrip() + "\n"
    if kept.count(IMPORT) != 1:
        sys.exit(f"{a.src}: not exactly one `{IMPORT.strip()}` line")
    why = cert_cut.check_kept(kept, CERT_RE)
    if why:
        sys.exit(f"{a.src}: {why}")
    m = CERT_RE.search(kept)
    head = f"def {m.group(1)}_designCert : DesignCert :="
    if kept.count(head) != 1:
        sys.exit(f"{a.src}: not exactly one `{head}` line")
    kept = kept.replace(IMPORT, "import LeanSemanticPrimitives.Compiler.CertIOCodec\n")
    kept = kept.replace(head, "-- closed-term extraction is quadratic on a large array literal (cert_module.py)\n"
                        "set_option compiler.extract_closed false\n\n" + head)
    if a.rename:
        old, _, new = a.rename.partition("=")
        if not new or kept.count(f"def {old} : DesignCert :=") != 1:
            sys.exit(f"{a.src}: --rename {a.rename}: no `def {old} : DesignCert :=`")
        kept = kept.replace(f"def {old} : DesignCert :=", f"def {new} : DesignCert :=")
    if a.namespace:
        if kept.count("\nopen Compiler\n") != 1:
            sys.exit(f"{a.src}: --namespace: not exactly one `open Compiler` line")
        kept = kept.replace("\nopen Compiler\n", f"\nopen Compiler\n\nnamespace {a.namespace}\n", 1) \
            + f"\nend {a.namespace}\n"
    with open(a.out, "w", encoding="utf-8") as f:
        f.write(kept)


if __name__ == "__main__":
    main()
