
cc_library(
    name = "lua_runtime",
    srcs = [
        "edc_lua_plugin.c",
        "edc_lua_runtime.c",
        "edc_lua_task_api.c",
    ],
    hdrs = [
        "edc_lua_plugin.h",
        "edc_lua_runtime.h",
        "edc_lua_task_api.h",
    ],
    includes = ["."],
    deps = [
        "@lua//:liblua",
        "//src/common:common",
        "//src/kernel:kernel",
        "//src/toolbox:toolbox",
        "@cjson//:cjson",
        "@libuv",
        "@log.c//:log.c",
        "@sds//:sds",
    ],
    linkstatic = True,
    visibility = ["//visibility:public"],
)
