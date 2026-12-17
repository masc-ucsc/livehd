load("//tools:regression.bzl", "sh_test")
load("@rules_shell//shell:sh_binary.bzl", "sh_binary")


filegroup(
    name = "fixtures",
    srcs = glob(["*.prp", "*.def"]) + ["benchmarks.json", "hierarchy_hints.json", "fake.lef", "fake.lib", "macros.v", "timing.sdc"],
)

sh_binary(
    name = "run",
    srcs = ["run.py"],
    data = [":fixtures", "generate.py", "render.py", "//lhd:lhd"],
)

# Exercise every physical stage and handoff on every topology. These checks
# require legal placement, not optimization convergence; keep the optimization
# budget and replicated logic bounded. The run binary retains the full
# benchmark fixtures and longer measurement settings. Exercise the default
# routing feedback on the small mesh; the larger cases check placement handoffs.
[
    sh_test(
        name = case,
        size = "small",
        srcs = ["run.py"],
        args = [
            "--case",
            case,
            "--iterations",
            "20",
            "--logic-depth",
            "1" if case in ["mesh_6x6", "ring_32"] else "2",
        ] + (["--tile-bits", "8"] if case in ["mesh_6x6", "ring_32"] else []) + (
            ["--set", "synth.place.utilization=0.30"] if case == "mesh_2x2" else ["--set", "synth.place.legroute=false"]
        ),
        data = [":fixtures", "generate.py", "render.py", "//lhd:lhd"],
        # the small mesh tests legroute on a fixed utilization; the larger cases (a whole flow each, 17 to 23 s) run under
        # --config=all or --test_tag_filters=pnr-full
        tags = ["placement"] + ([] if case == "mesh_2x2" else ["pnr-full"]),
    )
    for case in ["mesh_2x2", "mesh_4x4", "ring_32", "hierarchy_4x4", "mesh_6x6"]
]

sh_test(
    name = "regularity_checks",
    size = "small",
    srcs = ["regularity_checks.py"],
    data = [":fixtures", "generate.py", "render.py"],
)

filegroup(
    name = "hint_fixtures",
    srcs = ["fake.lef", "fake.lib", "macros.v"],
    visibility = ["//pass/place:__pkg__"],
)
