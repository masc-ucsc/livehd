load("@rules_python//python:defs.bzl", "py_binary", "py_library")
load("//tools:regression.bzl", "cc_test", "py_test")
load("//tools:copt_default.bzl", "COPTS")

py_binary(
    name = "generate",
    srcs = ["generate.py"],
    legacy_create_init = 0,
)

_VIEWS = ["tech.lef", "cells.lef", "cells.lib", "cells.v", "wireframe.tech.lef", "wireframe.lef"]

[
    genrule(
        name = name,
        outs = [name + "/" + f for f in _VIEWS + ["lane.def", "lane.v", "lane.sdc"] + extra],
        cmd = "$(execpath :generate) $(RULEDIR)/" + name + " " + args,
        tools = [":generate"],
        visibility = ["//visibility:public"],
    )
    for name, args, extra in [
        ("base", "--profile base", []),
        ("mixed", "--profile mixed", ["grid.lef"]),
        ("renamed", "--profile mixed --seed 19", ["grid.lef"]),
        ("single", "--profile single", []),
        ("tall", "--profile tall", []),
        ("tracks", "--profile tracks", []),
    ]
]

py_binary(
    name = "generate_sized",
    srcs = [
        "generate.py",
        "sized.py",
    ],
    legacy_create_init = 0,
    main = "sized.py",
)

# A library as large as a real one, for the speed and quality of synthesis. No lane example.
genrule(
    name = "sized",
    outs = ["sized/" + f for f in _VIEWS + ["wireframe_dual.lef"]],
    cmd = "$(execpath :generate_sized) $(RULEDIR)/sized",
    tools = [":generate_sized"],
    visibility = ["//visibility:public"],
)

py_test(
    name = "sized_smoke",
    size = "small",
    srcs = ["sized_smoke.py"],
    data = [":sized", "//lhd"],
    legacy_create_init = 0,
)

py_test(
    name = "logic_smoke",
    size = "small",
    srcs = ["logic_smoke.py"],
    legacy_create_init = 0,
    args = ["bsyn"] + select({
        "//:without_abc": [],
        "//conditions:default": ["abc"],
    }),
    data = [":base", ":mixed", ":renamed", ":single", ":tall", "//lhd"],
)

cc_test(
    name = "views_smoke",
    size = "small",
    srcs = ["views_smoke.cpp"],
    copts = COPTS,
    data = [":base", ":mixed", ":renamed", ":single", ":sized", ":tall", ":tracks"],
    deps = [
        "//inou/lefdef:inou_lefdef",
        "//pass/liberty:liberty_dff",
        "//pass/liberty:timing_model",
        "@googletest//:gtest_main",
    ],
)

[
    py_test(
        name = case + "_smoke",
        size = "small",
        srcs = ["physical_smoke.py"],
        main = "physical_smoke.py",
        legacy_create_init = 0,
        args = [case, "bsyn"] + select({
            "//:without_abc": [],
            "//conditions:default": ["abc"],
        }),
        data = [":base", ":sized", "//lhd"] if case == "icg" else [":base", ":mixed", ":renamed", ":single", ":tall", ":tracks", "//lhd"],
        deps = [":catalog"] if case == "row_access" else [],
    )
    for case in ["rows", "row_access", "clocks", "icg", "startup", "supplies", "capacity"]
]

py_library(
    name = "catalog",
    testonly = True,
    srcs = ["generate.py"],
    visibility = ["//synth/ware:__pkg__"],
)
