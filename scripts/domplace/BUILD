# This file is distributed under the BSD 3-Clause License. See LICENSE for details.
# The matched three-arm runner and the run views it shares
# with the domplace smokes.
load("//tools:regression.bzl", "sh_test")
exports_files(
    ["domplace_view.py"],
    visibility = ["//visibility:public"],
)

# The runner's dry-run plan on the in-repo physical fixture, a real run of
# arms 1 and 3 on both core modes, and a warm rerun.
sh_test(
    name = "arms_smoke",
    size = "small",
    timeout = "short",
    srcs = ["arms_smoke.py"],
    data = [
        "arms.py",
        "domplace_view.py",
        "//inou/lefdef:test_data",
        "//lhd",
    ],
)
