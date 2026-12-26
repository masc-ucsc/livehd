# This file is distributed under the BSD 3-Clause License. See LICENSE for details.

load("//tools:regression.bzl", "py_test")

# Quality-of-result checks: synthesis should match or beat a known result. They
# carry the `qor` tag, so no default selection (plain, frontend, backend or
# all) runs them. Run them with `bazel test -c opt --config=qor //synth/qor:all`.
# See README.md.

# Reverse-mapped cases: one `revmap-<case>` test per revmap/<case>.prp, with
# <case>.v (reference mapping) and <case>.sdc beside it. A new case is three
# new files; this file does not change.
[py_test(
    name = "revmap-" + f[len("revmap/"):-len(".prp")],
    srcs = ["revmap_check.py"],
    args = ["synth/qor/" + f],
    data = [
        f,
        f[:-len(".prp")] + ".v",
        f[:-len(".prp")] + ".sdc",
        "//lhd",
        "//tech/lhdfake2n:base",
    ],
    legacy_create_init = 0,
    main = "revmap_check.py",
    tags = ["qor"],
) for f in glob(["revmap/*.prp"])]
