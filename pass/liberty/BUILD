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

cc_test(
    name = "clock_function_test",
    size = "small",
    srcs = ["clock_function_test.cpp"],
    copts = COPTS,
    deps = [
        ":clock_function",
        "@googletest//:gtest_main",
    ],
)

cc_library(
    name = "units",
    hdrs = ["units.hpp"],
)

cc_library(
    name = "scanner",
    hdrs = ["liberty_memo.hpp", "scanner.hpp", "text_scan.hpp"],
)

cc_library(
    name = "liberty_expression",
    srcs = ["liberty_expression.cpp"],
    hdrs = ["liberty_expression.hpp"],
    deps = [":scanner"],
    visibility = ["//visibility:public"],
    copts = COPTS,
)

cc_library(
    name = "timing_model",
    srcs = ["timing_model.cpp"],
    hdrs = ["nldm.hpp", "timing_model.hpp"],
    copts = COPTS,
    deps = [":liberty_expression", ":scanner", ":units"],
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
        "liberty_expression.cpp",
        "liberty_expression.hpp",
        "liberty_memo.hpp",
        "liberty_stream.cpp",
        "liberty_stream.hpp",
        "liberty_text.cpp",
        "liberty_text.hpp",
        "scanner.hpp",
        "text_scan.hpp",
        "units.hpp",
    ],
    visibility = ["//pass/route:__pkg__", "//pass/synth:__pkg__", "//pass/opentimer:__pkg__"],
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
    deps = [":liberty_expression", ":scanner", "//core", "@zlib//:zlib"],
)

# A library without the tables no reader here takes anything from (CCS, LVF,
# noise): what the kernel hands every reader of a library of gigabytes.
cc_library(
    name = "liberty_slim",
    srcs = ["liberty_slim.cpp"],
    hdrs = ["liberty_slim.hpp"],
    copts = COPTS,
    includes = ["."],
    visibility = ["//visibility:public"],
    deps = [":liberty_expression", ":liberty_text", ":scanner"],
)

# The slim contract: only the listed groups go, however the blocks cut the
# input, and every scan and the NLDM reader answer the same from the slim copy
# as from the file (LHD_SLIM_LIBS holds a PDK library to it).
cc_test(
    name = "liberty_slim_test",
    size = "small",
    srcs = ["liberty_slim_test.cpp"],
    copts = COPTS,
    data = ["//inou/prp:abc_tests"],
    deps = [
        ":liberty_dff",
        ":liberty_slim",
        ":liberty_text",
        ":timing_model",
        "@googletest//:gtest_main",
    ],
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
    deps = [":liberty_expression", ":scanner"],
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
        ":liberty_expression",
        ":liberty_text",
        ":scanner",
        ":units",
        "//graph",
    ],
)

# The DFF-cell parse/rank contract on synthetic Liberty text covers
# true, inverted and complementary outputs, the negedge
# and clear/preset rejections, and the area ranking.
cc_test(
    name = "liberty_dff_test",
    size = "small",
    srcs = ["liberty_dff_test.cpp"],
    copts = COPTS,
    deps = [
        ":liberty_dff",
        ":liberty_text",
        ":scanner",
        "//core",
        "@googletest//:gtest_main",
    ],
)

cc_library(
    name = "pass_liberty",
    srcs = ["pass_liberty.cpp"],
    hdrs = ["pass_liberty.hpp"],
    copts = COPTS,
    includes = ["."],
    visibility = ["//visibility:public"],
    deps = [
        ":clock_function",
        ":liberty_dff",
        ":liberty_text",
        "//graph",
        "//pass/common:pass",
    ],
    alwayslink = True,  # static Pass_plugin registration
)

filegroup(
    name = "timing_model_sources",
    srcs = ["liberty_expression.cpp", "liberty_expression.hpp", "liberty_memo.hpp", "nldm.hpp", "timing_model.cpp", "timing_model.hpp"],
    visibility = ["//visibility:public"],
)
