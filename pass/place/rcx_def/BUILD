load("@rules_cc//cc:defs.bzl", "cc_binary")
load("//tools:copt_default.bzl", "COPTS")

cc_binary(
    name = "rcx_def",
    srcs = ["rcx_def.cpp"],
    copts = COPTS,
    deps = [
        "//inou/lefdef:inou_lefdef",
        "//pass/place:rcx",
    ],
)
