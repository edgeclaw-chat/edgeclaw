load("@rules_cc//cc:defs.bzl", "cc_library")

cc_library(
    name = "lua_runtime",
    srcs = ["edc_lua_runtime.c", "edc_lua_bindings.c"],
    hdrs = ["edc_lua_runtime.h"],
    includes = ["."],
    deps = [
        "@lua//:liblua",
        "//src/common:common",
        "@cjson//:cjson",
        "@libuv",
        "@log.c//:log.c",
        "@sds//:sds",
    ],
    linkstatic = True,
    visibility = ["//visibility:public"],
)
