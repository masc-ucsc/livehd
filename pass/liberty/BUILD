# This file is distributed under the BSD 3-Clause License. See LICENSE for details.

load("//tools:regression.bzl", "cc_test")
load("@rules_cc//cc:defs.bzl", "cc_library")
load("//tools:copt_default.bzl", "COPTS")

cc_library(
    name = "clock_function",
    srcs = ["clock_function.cpp"],
    hdrs = ["clock_function.hpp", "clock_topology.hpp"],
    copts = COPTS,
    visibility = ["//visibility:public"],
)

cc_library(
    name = "units",
    hdrs = ["units.hpp"],
)

cc_library(
    name = "scanner",
    hdrs = ["scanner.hpp"],
)

cc_library(
    name = "timing_model",
    srcs = ["timing_model.cpp"],
    hdrs = ["nldm.hpp", "timing_model.hpp"],
    copts = COPTS,
    deps = [":scanner", ":units"],
    visibility = ["//visibility:public"],
)

cc_test(
    name = "timing_model_test",
    size = "small",
    srcs = ["timing_model_test.cpp"],
    copts = COPTS,
    deps = [":timing_model", "@googletest//:gtest_main"],
)

# The DFF-cell picker's sources, hashed into //pass/synth:synth_salt: the pick
# (cell name, QN-as-Q polarity, drive ladder) is baked into every cached mapped
# body, so a change here must invalidate the incremental cache like a mapper
# change does.
filegroup(
    name = "liberty_dff_srcs",
    srcs = [
        "clock_function.cpp",
        "clock_function.hpp",
        "clock_topology.hpp",
        "liberty_dff.cpp",
        "liberty_dff.hpp",
        "liberty_stream.cpp",
        "liberty_stream.hpp",
        "liberty_text.cpp",
        "liberty_text.hpp",
        "scanner.hpp",
        "units.hpp",
    ],
    visibility = ["//pass/synth:__pkg__", "//pass/opentimer:__pkg__"],
)

# A Liberty file as text, a gzipped one decompressed (every reader of a
# Liberty goes through it, so a .gz library works wherever the mapper's does),
# and as a stream of cells (liberty_stream.hpp) for a reader that must not
# hold a multi-gigabyte library in memory.
cc_library(
    name = "liberty_text",
    srcs = ["liberty_stream.cpp", "liberty_text.cpp"],
    hdrs = ["liberty_stream.hpp", "liberty_text.hpp"],
    copts = COPTS,
    includes = ["."],
    visibility = ["//visibility:public"],
    deps = ["@zlib//:zlib"],
)

# The part of a Liberty ABC's reader looks at, written from the stream: what
# pass.abc hands ABC instead of the file (//pass/abc:abc_scl_test holds ABC
# reading it equal to ABC reading the file).
cc_library(
    name = "liberty_abc_view",
    srcs = ["liberty_abc_view.cpp"],
    hdrs = ["liberty_abc_view.hpp"],
    copts = COPTS,
    includes = ["."],
    visibility = ["//visibility:public"],
    deps = [":liberty_text"],
)

# The stream contract: the text a visitor sees does not depend on where the
# blocks cut the input, a library that states an attribute after a cell is read
# again whole, and an input that fails part way contributes nothing.
cc_test(
    name = "liberty_stream_test",
    size = "small",
    srcs = ["liberty_stream_test.cpp"],
    copts = COPTS,
    deps = [
        ":liberty_text",
        "@googletest//:gtest_main",
        "@zlib//:zlib",
    ],
)

# A list of Liberty files as one library group per inferred corner (synth.liberty=a.lib,b.lib,...).
cc_library(
    name = "liberty_merge",
    srcs = ["liberty_merge.cpp"],
    hdrs = ["liberty_merge.hpp"],
    copts = COPTS,
    includes = ["."],
    visibility = ["//visibility:public"],
    deps = [":scanner"],
)

cc_test(
    name = "liberty_merge_test",
    size = "small",
    srcs = ["liberty_merge_test.cpp"],
    copts = COPTS,
    deps = [
        ":liberty_merge",
        ":timing_model",
        "@googletest//:gtest_main",
    ],
)

# Liberty DFF-cell scan + model, shared with pass.abc (no Pass_plugin so it can be
# depended on without pulling the pass.liberty command registration).
cc_library(
    name = "liberty_dff",
    srcs = ["liberty_dff.cpp"],
    hdrs = ["liberty_dff.hpp"],
    copts = COPTS,
    includes = ["."],
    visibility = ["//visibility:public"],
    deps = [
        ":clock_function",
        ":liberty_text",
        ":scanner",
        ":units",
        "//graph",
    ],
)

# The DFF-cell parse/rank contract on synthetic Liberty text shaped like the
# PDKs pass.abc maps against (ASAP7 QN family, sky130 dfxtp/dfxbp), the negedge
# and clear/preset rejections, and the area ranking.
cc_test(
    name = "liberty_dff_test",
    size = "small",
    srcs = ["liberty_dff_test.cpp"],
    copts = COPTS,
    deps = [
        ":liberty_dff",
        "@googletest//:gtest_main",
    ],
)

cc_library(
    name = "pass_liberty",
    srcs = glob(
        ["*.cpp"],
        exclude = [
            "*test*.cpp",
            "liberty_abc_view.cpp",
            "liberty_dff.cpp",
            "liberty_merge.cpp",
            "liberty_stream.cpp",
            "liberty_text.cpp",
            "timing_model.cpp",
        ],
    ),
    hdrs = glob(
        ["*.hpp"],
        exclude = ["liberty_abc_view.hpp", "liberty_dff.hpp", "liberty_merge.hpp", "liberty_stream.hpp", "liberty_text.hpp", "timing_model.hpp"],
    ),
    copts = COPTS,
    includes = ["."],
    visibility = ["//visibility:public"],
    deps = [
        ":liberty_dff",
        ":liberty_text",
        "//graph",
        "//pass/common:pass",
        "@abc",
    ],
    alwayslink = True,  # static Pass_plugin registration
)

filegroup(
    name = "timing_model_sources",
    srcs = ["timing_model.cpp", "timing_model.hpp"],
    visibility = ["//visibility:public"],
)
