"""A glibc riscv64-linux-gnu cc_toolchain, for cross-compiling from a Linux host.

Modelled on aarch64_toolchain_repo.bzl (the other glibc cross toolchain). The two
differences are the target triples/constraint and the sysroot include layout:

1. Debian/Ubuntu ship their riscv64 cross toolchain split across several packages
   (gcc-15-riscv64-linux-gnu, libc6-dev-riscv64-cross, ...) which, when unpacked
   into a prefix, put arch-specific headers under <prefix>/riscv64-linux-gnu/include
   and the generic ones under <prefix>/include. GCC reports those relative to its
   own directory, but the generic /usr/include it prints is the HOST's -- so we
   add the unpacked sysroot's include dirs explicitly.

2. `gcc -E -v` does not invoke the assembler, so this repository rule works even
   when the cross binutils need LD_LIBRARY_PATH (Debian keeps libopcodes/libbfd
   in a private dir). The compile actions need that path at build time; the
   riscv64 bazel config forwards LD_LIBRARY_PATH from the invoking environment
   with `--action_env=LD_LIBRARY_PATH` (no hardcoded path in .bazelrc).

The prefix comes from RISCV64_CROSS_COMPILE (e.g. .../bin/riscv64-linux-gnu-),
falling back to a riscv64-linux-gnu-gcc found on PATH. Both this repo rule and
the compile actions read it from the environment -- nothing here is tied to one
machine's unpack location. It is deliberately a separate variable from
CROSS_COMPILE so enabling RISC-V never changes the arm/aarch64 toolchains.

Typical use (adjust paths to where the toolchain is installed on YOUR host):

    export RISCV64_CROSS_COMPILE=/path/to/riscv64-cross/bin/riscv64-linux-gnu-
    export LD_LIBRARY_PATH=/path/to/riscv64-cross/lib/aarch64-linux-gnu  # only if needed
    bazel build --config=riscv64 --compilation_mode=opt //src/tui:edgeclaw
"""

load("@bazel_tools//tools/cpp:cc_toolchain_config_lib.bzl", "tool_path")
load("@rules_cc//cc/common:cc_common.bzl", "cc_common")
load(
    ":compilation_mode_features.bzl",
    "COMPILATION_MODE_ACTIONS",
    "COMPILATION_MODE_FEATURES",
    "COVERAGE_FEATURE",
)

def _normalize_path(path):
    parts = path.split("/")
    result = []
    for p in parts:
        if p == ".." and result:
            result.pop()
        elif p and p != ".":
            result.append(p)
    if not result:
        return "/"
    return "/" + "/".join(result)

def _parse_builtin_includes(stderr):
    dirs = []
    in_list = False
    for line in stderr.split("\n"):
        stripped = line.strip()
        if stripped == "#include <...> search starts here:":
            in_list = True
            continue
        if stripped == "End of search list.":
            break
        if in_list:
            normalized = _normalize_path(stripped)
            if stripped not in dirs:
                dirs.append(stripped)
            if normalized not in dirs:
                dirs.append(normalized)
    return dirs

def _get_sysroot_dirs(prefix):
    # prefix looks like <sysroot>/bin/riscv64-linux-gnu-. Everything above /bin/
    # is the unpacked Debian multiarch root. When the prefix has no /bin/ (a bare
    # PATH name) there is no prefix-local sysroot and GCC's own dirs suffice.
    i = prefix.rfind("/bin/")
    if i < 0:
        return []
    base_dir = prefix[:i] + "/"
    return [
        base_dir + "riscv64-linux-gnu/include",
        base_dir + "include",
    ]

def _generate_config_bzl(prefix, include_dirs, target_cpu, target_system_name, toolchain_identifier):
    tool_paths_entries = []
    for name in ["gcc", "g++", "ld", "ar", "cpp", "gcov", "nm", "objdump", "strip"]:
        tool_paths_entries.append(
            '        tool_path(name = "{}", path = prefix + "{}"),'.format(name, name),
        )
    tool_paths_str = "\n".join(tool_paths_entries)

    seen = {}
    unique_dirs = []
    for d in include_dirs:
        if d not in seen:
            seen[d] = True
            unique_dirs.append(d)

    include_entries = []
    for d in unique_dirs:
        include_entries.append('            "{}",'.format(d))
    include_dirs_str = "\n".join(include_entries)

    return """load("@bazel_tools//tools/cpp:cc_toolchain_config_lib.bzl", "tool_path", "action_config", "tool", "feature", "flag_set", "flag_group", "with_feature_set")
load("@rules_cc//cc/common:cc_common.bzl", "cc_common")

def _impl(ctx):
    prefix = "{prefix}"

    tool_paths = [
{tool_paths}
    ]

    action_configs = [
        action_config(
            action_name = "c++-compile",
            tools = [
                tool(path = prefix + "g++"),
            ],
        ),
        action_config(
            action_name = "c++-header-parsing",
            tools = [
                tool(path = prefix + "g++"),
            ],
        ),
        action_config(
            action_name = "c++-module-compile",
            tools = [
                tool(path = prefix + "g++"),
            ],
        ),
    ]

{all_compile_actions}
    features = [
{compilation_mode_features}
    ]

    return cc_common.create_cc_toolchain_config_info(
        ctx = ctx,
        toolchain_identifier = "{toolchain_identifier}",
        host_system_name = "local",
        target_system_name = "{target_system_name}",
        target_cpu = "{target_cpu}",
        target_libc = "unknown",
        compiler = "gcc",
        abi_version = "unknown",
        abi_libc_version = "unknown",
        tool_paths = tool_paths,
        action_configs = action_configs,
        features = features,
        cxx_builtin_include_directories = [
{include_dirs}
        ],
    )

riscv64_toolchain_config = rule(
    implementation = _impl,
    attrs = {{}},
)
""".format(prefix = prefix, tool_paths = tool_paths_str, include_dirs = include_dirs_str, target_cpu = target_cpu, target_system_name = target_system_name, toolchain_identifier = toolchain_identifier, all_compile_actions = COMPILATION_MODE_ACTIONS, compilation_mode_features = COMPILATION_MODE_FEATURES + COVERAGE_FEATURE)

def _riscv64_toolchain_repo_impl(rctx):
    prefix = rctx.os.environ.get("RISCV64_CROSS_COMPILE", "")
    cross = bool(prefix)

    if not prefix:
        gcc_bin = rctx.which("riscv64-linux-gnu-gcc")
        if not gcc_bin:
            fail("riscv64 toolchain not found: install riscv64-linux-gnu gcc/g++ " +
                 "(and libc6-dev-riscv64-cross), or set RISCV64_CROSS_COMPILE to " +
                 "the path prefix ending in 'riscv64-linux-gnu-'")
        prefix = str(gcc_bin)[:str(gcc_bin).rfind("/")] + "/"

    result = rctx.execute(
        [prefix + "gcc", "-dumpmachine"],
        environment = {"LC_ALL": "C"},
    )
    if result.return_code != 0 or "riscv64" not in result.stdout:
        fail("Not a riscv64 cross compiler at " + prefix + "gcc: " + result.stdout + result.stderr)

    result = rctx.execute(
        [prefix + "gcc", "-E", "-v", "-x", "c", "/dev/null"],
        environment = {"LC_ALL": "C"},
    )
    if result.return_code != 0:
        fail("Failed to query compiler: " + result.stderr)

    include_dirs = _parse_builtin_includes(result.stderr)
    if cross:
        include_dirs.extend(_get_sysroot_dirs(prefix))

    target_cpu = "riscv64"
    target_system_name = "riscv64-linux-gnu"
    toolchain_identifier = "riscv64-linux-gnu"

    rctx.file("riscv64_compiler_config.bzl", content = _generate_config_bzl(prefix, include_dirs, target_cpu, target_system_name, toolchain_identifier))

    target_compat = '''
        target_compatible_with = [
            "@platforms//os:linux",
            "@platforms//cpu:riscv64",
        ],'''

    rctx.file("BUILD", content = """load(":riscv64_compiler_config.bzl", "riscv64_toolchain_config")
load("@rules_cc//cc:defs.bzl", "cc_toolchain")

package(default_visibility = ["//visibility:public"])

riscv64_toolchain_config(name = "riscv64_config")

filegroup(name = "empty")

cc_toolchain(
    name = "riscv64_cc_toolchain",
    toolchain_config = ":riscv64_config",
    all_files = ":empty",
    compiler_files = ":empty",
    dwp_files = ":empty",
    linker_files = ":empty",
    objcopy_files = ":empty",
    strip_files = ":empty",
    supports_param_files = 0,
)

toolchain(
    name = "riscv64_linux_toolchain",
    exec_compatible_with = [
    ],{target_compat}
    toolchain = ":riscv64_cc_toolchain",
    toolchain_type = "@bazel_tools//tools/cpp:toolchain_type",
)
""".format(target_compat = target_compat))

riscv64_toolchain_repo = repository_rule(
    implementation = _riscv64_toolchain_repo_impl,
    environ = ["RISCV64_CROSS_COMPILE"],
)
