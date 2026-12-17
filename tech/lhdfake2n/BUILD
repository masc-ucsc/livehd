load("@rules_python//python:defs.bzl", "py_binary", "py_library")
load("//tools:regression.bzl", "cc_test", "py_test")

py_binary(
    name = "generate",
    srcs = ["generate.py"],
    legacy_create_init = 0,
)

[
    genrule(
        name = name,
        outs = [name + "/" + f for f in ["tech.lef", "cells.lef", "cells.lib", "cells.v", "lane.def", "lane.v", "lane.sdc"]],
        cmd = "$(execpath :generate) $(RULEDIR)/" + name + " " + args,
        tools = [":generate"],
        visibility = ["//visibility:public"],
    )
    for name, args in [
        ("base", "--profile base"),
        ("mixed", "--profile mixed"),
        ("renamed", "--profile mixed --seed 19"),
        ("single", "--profile single"),
        ("tall", "--profile tall"),
        ("tracks", "--profile tracks"),
    ]
]

py_test(
    name = "logic_smoke",
    size = "small",
    srcs = ["logic_smoke.py"],
    legacy_create_init = 0,
    args = ["usyn", "bsyn"] + select({
        "//:without_abc": [],
        "//conditions:default": ["abc"],
    }),
    data = [":base", ":mixed", ":renamed", ":single", ":tall", "//lhd"],
)

cc_test(
    name = "views_smoke",
    size = "small",
    srcs = ["views_smoke.cpp"],
    data = [":base", ":mixed", ":renamed", ":single", ":tall", ":tracks"],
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
        args = [case, "usyn", "bsyn"] + select({
            "//:without_abc": [],
            "//conditions:default": ["abc"],
        }),
        data = [":base", ":mixed", ":renamed", ":single", ":tall", ":tracks", "//lhd"],
        deps = [":catalog"] if case == "rows" else [],
    )
    for case in ["rows", "clocks", "startup", "capacity"]
]

py_library(
    name = "catalog",
    testonly = True,
    srcs = ["generate.py"],
    visibility = ["//synth/ware:__pkg__"],
)
