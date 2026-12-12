#!/usr/bin/env python3
"""Run the existing CI gates locally; provision dependencies/services separately.

Every invocation requires a fresh --work-dir and an explicit --jobs count (a
number, or "auto" for the machine's CPU count).
CMake's existing options remain authoritative. No dependency installs, cleanup
or host policy changes are performed here. The install gate stages its own
prefix; the wheel gate delegates the existing declared bootstrap to cibuildwheel.
"""
from __future__ import annotations

import argparse
import atexit
import importlib.util
import json
import os
from pathlib import Path
import platform
import re
import shutil
import subprocess
import sys
import tarfile
import time
import tomllib

ROOT = Path(__file__).resolve().parents[1]
PROFILES = (
    "native-linux", "native-posix", "native-windows", "asan", "tsan",
    "msvc-asan", "grpc", "benchmark", "bench-ab", "quickjs-performance", "fuzz",
    "install", "sdist", "wheel", "runtime-archive",
)
ASAN_EXAMPLES = (
    "example_custom_graph", "example_send_command", "example_intent_routing",
    "example_state_management", "example_all_features", "example_subgraph",
    "example_checkpoint_hitl", "example_classifier_fanout",
    "example_async_concurrent_runs", "example_parallel_fanout", "example_plan_executor",
)
TSAN_EXAMPLES = (
    "example_classifier_fanout", "example_async_concurrent_runs",
    "example_parallel_fanout", "example_send_command", "example_plan_executor",
)
ASAN_CHUNK_SIZE = 16
ASAN_SPLIT_GTEST_TARGETS = (
    "neograph_program_tests",
    "neograph_postgres_v3_store_tests",
)
PR_SCOPE_EXCLUDE_LABELS = (
    "^(hygiene|negative-compile|resume-model|join-model|soundness|"
    "exhaustive|postgres|postgres-v3|postgres-v3-selftest)$"
)
PR_SCOPE_LINUX_EXCLUDE_LABELS = (
    "^(negative-compile|resume-model|join-model|soundness|exhaustive)$"
)
PR_SCOPE_EXCLUDE_NAMES = "^DecodeMemoOff[.]"
CCACHE_PCH_SLOPPINESS = "pch_defines,time_macros,include_file_ctime,include_file_mtime"
WINDOWS_SMOKE_TARGETS = (
    "neograph_host_loop_tests",
    "neograph_quickjs_tests",
    "neograph_quickjs_c_smoke",
    "neograph_plugin_tests",
    "neograph_tests",
)
WINDOWS_SMOKE_TEST_REGEX = (
    "^(HostLoop[.]|QuickJsRuntimeTest[.]|QuickJS[.]|"
    "neograph[.]plugin$|GraphCompiler[.]|CanonicalJsonTest[.])"
)


TIMINGS = []
# cibuildwheel downloads its Python installers and virtualenv before it builds anything. A
# transient upstream outage there is retried; a failure anywhere else is reported unchanged.
CIBW_DOWNLOAD_FAILURE = re.compile(r'cibuildwheel[\\/]util\.py", line \d+, in download')
TRANSIENT_NETWORK_ERROR = re.compile(
    r"HTTP Error 5\d\d|URLError|ConnectionResetError|RemoteDisconnected|IncompleteRead|TimeoutError")
CIBW_DOWNLOAD_RETRY_DELAYS = (30, 60)
SLOW_COMMAND_SECONDS = 20


def run(command, *, env=None, cwd=ROOT, capture=False, timeout=None):
    command = [str(arg) for arg in command]
    printable = subprocess.list2cmdline(command)
    print("+ " + printable, flush=True)
    started = time.monotonic()
    try:
        return subprocess.run(command, cwd=cwd, env=env, check=True, text=True,
                              stdout=subprocess.PIPE if capture else None,
                              stderr=subprocess.PIPE if capture else None, timeout=timeout)
    finally:
        elapsed = time.monotonic() - started
        TIMINGS.append((printable, elapsed))
        if elapsed >= SLOW_COMMAND_SECONDS:
            print(f"  [{elapsed:.0f}s] {printable[:80]}", flush=True)


def run_cibuildwheel(command, *, env):
    """Run cibuildwheel, retrying only a transient failure of its bootstrap download."""
    for delay in (*CIBW_DOWNLOAD_RETRY_DELAYS, None):
        printable = subprocess.list2cmdline([str(arg) for arg in command])
        print("+ " + printable, flush=True)
        started = time.monotonic()
        tail = []
        with subprocess.Popen([str(arg) for arg in command], cwd=ROOT, env=env, text=True,
                              stdout=subprocess.PIPE, stderr=subprocess.STDOUT) as process:
            for line in process.stdout:
                sys.stdout.write(line)
                tail = (tail + [line])[-200:]
            code = process.wait()
        TIMINGS.append((printable, time.monotonic() - started))
        if code == 0:
            return
        text = "".join(tail)
        if delay is None or not (CIBW_DOWNLOAD_FAILURE.search(text) and TRANSIENT_NETWORK_ERROR.search(text)):
            raise subprocess.CalledProcessError(code, command)
        print(f"cibuildwheel bootstrap download failed transiently; retrying in {delay}s", flush=True)
        time.sleep(delay)


def write_timing_summary(profile):
    """List the slow commands in the GitHub step summary so a lane's time is attributable."""
    path = os.environ.get("GITHUB_STEP_SUMMARY")
    slow = [(text, seconds) for text, seconds in TIMINGS if seconds >= SLOW_COMMAND_SECONDS]
    if not path or not slow:
        return
    lines = [f"### verify_ci {profile}: commands over {SLOW_COMMAND_SECONDS}s", "",
             "| seconds | command |", "|---:|---|"]
    lines += [f"| {seconds:.0f} | `{text[:110].replace('|', '/')}` |" for text, seconds in slow]
    try:
        with open(path, "a", encoding="utf-8") as summary:
            summary.write("\n".join(lines) + "\n")
    except OSError:
        pass


def jobs_count(value):
    if value == "auto":
        return os.cpu_count() or 1
    return int(value)


def require_tools(*names):
    for name in names:
        if not shutil.which(name):
            raise RuntimeError(f"Required tool not on PATH: {name}; provision it explicitly")


def require_python(*modules):
    for module in modules:
        if importlib.util.find_spec(module) is None:
            raise RuntimeError(f"Required Python dependency missing from {sys.executable}: {module}")


def require_platform(*systems):
    if platform.system() not in systems:
        raise RuntimeError(f"This profile requires {'/'.join(systems)}, not {platform.system()}")


def require_postgres():
    url = os.environ.get("NEOGRAPH_TEST_POSTGRES_URL")
    if not url:
        raise RuntimeError("NEOGRAPH_TEST_POSTGRES_URL is required; PG tests must not silently skip")
    require_tools("psql")
    env = os.environ.copy()
    env["PGCONNECT_TIMEOUT"] = "10"
    # URI expansion happens for the explicit dbname parameter, before libpq
    # supplies environment defaults; PGDATABASE must not hold a whole URI.
    print("+ psql -X -w --dbname <test-database> -v ON_ERROR_STOP=1 -Atc SELECT 1", flush=True)
    try:
        result = subprocess.run(["psql", "-X", "-w", "--dbname", url, "-v", "ON_ERROR_STOP=1",
                                 "-Atc", "SELECT 1"], env=env, cwd=ROOT, text=True,
                                stdout=subprocess.PIPE, stderr=subprocess.DEVNULL, timeout=20)
    except subprocess.TimeoutExpired:
        raise RuntimeError("Postgres prerequisite SELECT 1 timed out") from None
    if result.returncode:
        # libpq diagnostics can echo credential fragments from the URL (for
        # example an invalid percent-encoded password token), so none is forwarded.
        raise RuntimeError(f"Postgres prerequisite failed (psql exit {result.returncode}); "
                           "verify the service, database and NEOGRAPH_TEST_POSTGRES_URL privately")
    if result.stdout.strip() != "1":
        raise RuntimeError("Postgres prerequisite SELECT 1 did not return 1")


def definitions(**values):
    return [f"-D{key}={value}" for key, value in values.items()]


def minimal_options():
    # Same explicit optional-component boundary used by the old install gate.
    return definitions(**{f"NEOGRAPH_BUILD_{name}": "OFF" for name in (
        "ASYNC", "LLM", "MCP", "MCP_HTTP_SERVER", "A2A", "ACP", "ACP_HTTP_SERVER", "UTIL",
        "POSTGRES", "SQLITE", "GRPC_CLIENT", "GRPC", "PYBIND", "HARNESS_MCP_BINARY", "PROGRAM",
    )}, NEOGRAPH_USE_LIBCURL="OFF")


def toolchain_options():
    return definitions(**{name: os.environ[name] for name in
                          ("CMAKE_TOOLCHAIN_FILE", "VCPKG_INSTALLED_DIR") if os.environ.get(name)})


def configure(build, options, *, generator=None, source=ROOT):
    args = ["cmake", "-S", source, "-B", build]
    if generator:
        args += ["-G", generator]
    # Pin both discovery spellings: old pybind11 and FindPython3 consumers.
    args += definitions(Python_EXECUTABLE=sys.executable, Python3_EXECUTABLE=sys.executable,
                        PYTHON_EXECUTABLE=sys.executable)
    run(args + toolchain_options() + list(options))


def build_targets(build, jobs, *targets, prefix=()):
    # gtest_discover_tests executes freshly linked test binaries during the build, so a
    # sanitizer that needs a fixed address layout must wrap the build, not only ctest.
    args = [*prefix, "cmake", "--build", build, "--config", "Release", "--parallel", jobs]
    if targets:
        args += ["--target", *targets]
    run(args)


# Per-test timeout in seconds. A hung test then fails by name instead of consuming the job limit
# (a ParallelMap test hung for 45 minutes before the job was cancelled). The limits leave ample
# headroom for sharded native binaries and full suites on loaded hosted runners.
TEST_TIMEOUT = 1800
SANITIZER_TEST_TIMEOUT = 1200


def ctest(build, jobs, *options, env=None, prefix=(), timeout=TEST_TIMEOUT):
    run([*prefix, "ctest", "--test-dir", build, "-C", "Release", "--no-tests=error",
         "--output-on-failure", "--timeout", timeout, "--parallel", jobs, *options], env=env)


# Text that only a sanitizer prints. A failure of the parallel sanitizer run without it lost a
# race against the clock on a loaded runner (a Program wall-time budget, the per-test timeout),
# not a memory or UB check.
SANITIZER_REPORT = re.compile(r"ERROR: (AddressSanitizer|LeakSanitizer|ThreadSanitizer)|"
                              r"WARNING: ThreadSanitizer|runtime error:|"
                              r"SUMMARY: (AddressSanitizer|LeakSanitizer|UndefinedBehaviorSanitizer)")


def sanitizer_ctest(build, jobs, *options, env, prefix, timeout):
    """Run ctest in parallel, then run its failures once more one at a time.

    A failure is retried only when no test printed a sanitizer report; with one, the run
    fails as before. The retried tests are named, so a test that keeps needing the retry
    stays visible.
    """
    try:
        ctest(build, jobs, *options, env=env, prefix=prefix, timeout=timeout)
        return
    except subprocess.CalledProcessError:
        if jobs == 1:
            raise
    temporary = Path(build) / "Testing" / "Temporary"
    log = temporary / "LastTest.log"
    if not log.is_file() or SANITIZER_REPORT.search(log.read_text(errors="replace")):
        raise RuntimeError("the sanitizer ctest run failed with a sanitizer report; see the output above")
    failed = temporary / "LastTestsFailed.log"
    names = [line.split(":", 1)[-1] for line in failed.read_text().splitlines()] if failed.is_file() else []
    message = (f"{len(names)} test(s) failed in the parallel sanitizer run without a sanitizer "
               f"report and run again one at a time: {', '.join(names)}")
    print(f"::warning::{message}" if os.environ.get("GITHUB_ACTIONS") else f"warning: {message}",
          flush=True)
    ctest(build, 1, "--rerun-failed", env=env, prefix=prefix, timeout=timeout * 2)


def binary(build, name, subdir=""):
    base = build / subdir
    suffix = ".exe" if platform.system() == "Windows" else ""
    for candidate in (base / (name + suffix), base / "Release" / (name + suffix)):
        if candidate.is_file():
            return candidate
    raise RuntimeError(f"Required executable missing: {base / (name + suffix)}")


def python_env(build):
    env = os.environ.copy()
    env["PYTHONPATH"] = os.pathsep.join((str(build), str(ROOT / "bindings/python")))
    return env


def find_test_native_plugin(build):
    matches = sorted((build / "tests").glob("*neograph_test_native_plugin*.so"))
    if len(matches) != 1:
        raise RuntimeError(
            f"Expected one neograph_test_native_plugin module under {build / 'tests'}, found {matches}"
        )
    return matches[0]


def native(args):
    system = platform.system()
    shard_mode, shard_index, shard_total = (
        parse_native_shard(getattr(args, "shard", None))
        if args.profile == "native-linux"
        else ("all", 1, 1)
    )
    scope = getattr(args, "scope", "full")
    smoke_only = bool(getattr(args, "smoke_only", False))
    if args.profile == "native-linux":
        require_platform("Linux")
        if shard_mode in ("all", "python"):
            require_python("pytest", "pydantic", "certifi", "a2a", "acp", "uvicorn", "httpx")
        require_postgres()
    elif args.profile == "native-posix":
        require_platform("Linux", "Darwin")
    else:
        require_platform("Windows")
    options = definitions(CMAKE_BUILD_TYPE="Release", NEOGRAPH_BUILD_LLM="ON",
                          NEOGRAPH_BUILD_MCP="ON", NEOGRAPH_BUILD_UTIL="ON",
                          NEOGRAPH_BUILD_POSTGRES="OFF" if system == "Windows" else "ON",
                          NEOGRAPH_BUILD_PROGRAM="ON", NEOGRAPH_BUILD_QUICKJS_CONTROL="ON",
                          NEOGRAPH_BUILD_TESTS="ON", NEOGRAPH_BUILD_EXAMPLES="OFF",
                          NEOGRAPH_CTEST_BINARY_MODE="OFF" if smoke_only else "ON",
                          NEOGRAPH_USE_PCH="OFF" if system == "Windows" else "ON")
    if args.profile == "native-linux":
        # The ACP remote transports (experimental, off by default) and the MCP HTTP server
        # (off by default) are built and tested where their dependencies are known to be present.
        pybind_enabled = "OFF" if shard_mode == "ctest" else "ON"
        options += definitions(NEOGRAPH_BUILD_PYBIND=pybind_enabled, NEOGRAPH_BUILD_ACP_HTTP_SERVER="ON",
                               NEOGRAPH_BUILD_MCP_HTTP_SERVER="ON")
    generator = None
    if system == "Windows":
        # Ninja compiles files in parallel; the Visual Studio generator runs each project's
        # translation units serially (MSBuild /m parallelizes projects only), which made this
        # lane's build take 35 of its 45 minutes on a 4-vCPU runner.
        generator = args.generator or "Ninja"
        if generator == "Ninja":
            require_tools("cl", "ninja")  # an x64 MSVC environment, e.g. ilammy/msvc-dev-cmd
        else:
            options += ["-A", "x64"]
        options += definitions(NEOGRAPH_BUILD_SQLITE="OFF", NEOGRAPH_USE_LIBCURL="OFF")
    else:
        if shutil.which("ninja"):
            generator = "Ninja"
        if system == "Linux":
            if args.profile == "native-posix":
                options += definitions(NEOGRAPH_BUILD_SQLITE="ON")
            if shutil.which("ld.lld"):
                options += definitions(CMAKE_EXE_LINKER_FLAGS="-fuse-ld=lld",
                                       CMAKE_SHARED_LINKER_FLAGS="-fuse-ld=lld",
                                       CMAKE_MODULE_LINKER_FLAGS="-fuse-ld=lld")
    if args.ccache:
        if system == "Windows" and generator != "Ninja":
            raise RuntimeError("--ccache on native-windows requires the Ninja generator")
        require_tools("ccache")
        if system != "Windows":
            os.environ.setdefault("CCACHE_SLOPPINESS", CCACHE_PCH_SLOPPINESS)
        options += definitions(CMAKE_C_COMPILER_LAUNCHER="ccache", CMAKE_CXX_COMPILER_LAUNCHER="ccache")
    build = args.work_dir / "build"
    configure(build, options, generator=generator)
    if args.profile == "native-linux" and shard_mode == "python":
        build_targets(build, args.jobs, "_neograph", "neograph_test_native_plugin")
    elif system == "Windows" and smoke_only:
        build_targets(build, args.jobs, *WINDOWS_SMOKE_TARGETS)
    else:
        build_targets(build, args.jobs)
    env = os.environ.copy()
    if args.profile == "native-posix":
        # This lane intentionally proves PG compilation/linking without a service.
        env.pop("NEOGRAPH_TEST_POSTGRES_URL", None)
    if system == "Windows":
        ctest(build, 1, "-R", "^QuickJS[.]CEmbeddingSmoke$", env=env)
        if smoke_only:
            ctest(build, args.jobs, "-R", WINDOWS_SMOKE_TEST_REGEX, env=env)
        elif scope == "pr":
            ctest(build, args.jobs, "-LE", PR_SCOPE_EXCLUDE_LABELS, "-E", PR_SCOPE_EXCLUDE_NAMES, env=env)
        else:
            ctest(build, args.jobs, env=env)
    elif args.profile == "native-linux":
        # Python's ACP PG fixture shares the destructive native test database
        # without CTest's resource lock, and all pybind_* targets run via pytest
        # below. Run them only after native ctest finishes.
        if shard_mode in ("all", "ctest"):
            ctest_args = (
                ["-I", f"{shard_index},,{shard_total}"]
                if shard_mode == "ctest" and shard_total > 1
                else []
            )
            if scope == "pr":
                ctest(build, args.jobs, *ctest_args,
                      "-LE", PR_SCOPE_LINUX_EXCLUDE_LABELS,
                      "-E", "^(pybind_|DecodeMemoOff[.])", env=env)
            else:
                ctest(build, args.jobs, *ctest_args, "-E", "^pybind_", env=env)
        if shard_mode in ("all", "python"):
            py_env = python_env(build)
            py_env["NEOGRAPH_TEST_PLUGIN_PATH"] = str(find_test_native_plugin(build))
            run([sys.executable, "-m", "pytest", "-q", "bindings/python/tests/"], env=py_env)
            py_env.pop("NEOGRAPH_TEST_POSTGRES_URL", None)
            run([sys.executable, "-m", "pytest", "-q",
                 "bindings/python/tests/test_protocol_sdk_e2e.py::test_acp_streaming_and_durable_session_load"],
                env=py_env)
    else:
        if scope == "pr":
            ctest(build, args.jobs, "-LE", PR_SCOPE_EXCLUDE_LABELS, "-E", PR_SCOPE_EXCLUDE_NAMES, env=env)
        else:
            ctest(build, args.jobs, env=env)


def log_disk_usage(stage, path):
    usage = shutil.disk_usage(path)
    gib = 1024 ** 3
    print(f"[disk:{stage}] used={usage.used / gib:.1f}GiB free={usage.free / gib:.1f}GiB "
          f"total={usage.total / gib:.1f}GiB", flush=True)


def chunks(items, size):
    """Yield consecutive slices of length at most `size`."""
    for idx in range(0, len(items), size):
        yield items[idx:idx + size]


def parse_native_shard(spec):
    """Parse an optional native-linux shard selector into `(mode, index, total)`."""
    if spec is None:
        return ("all", 1, 1)
    if spec == "python":
        return ("python", 1, 1)
    if spec == "ctest":
        return ("ctest", 1, 1)
    match = re.fullmatch(r"ctest-(\d+)/(\d+)", spec)
    if match:
        shard_index, shard_total = int(match.group(1)), int(match.group(2))
        if 1 <= shard_index <= shard_total <= 16:
            return ("ctest", shard_index, shard_total)
    raise ValueError(
        f"Unsupported --shard value {spec!r} for native-linux; expected 'python', 'ctest', or 'ctest-<i>/<n>'"
    )


def parse_asan_shard(spec):
    """Parse an optional ASan shard selector into `(mode, index, total)`."""
    if spec is None:
        return ("all", 1, 1)
    if spec in ("core-python-examples", "core-examples", "python"):
        return (spec, 1, 1)
    match = re.fullmatch(r"gtest-(\d+)/(\d+)", spec)
    if match:
        shard_index, shard_total = int(match.group(1)), int(match.group(2))
        if 1 <= shard_index <= shard_total <= 16:
            return ("gtest", shard_index, shard_total)
    raise ValueError(
        f"Unsupported --shard value {spec!r}; expected 'core-examples', 'python', "
        "'core-python-examples', or 'gtest-<i>/<n>'"
    )


def run_asan_pytest(build, env):
    preload = []
    for library in ("libasan.so", "libstdc++.so"):
        location = run(["gcc", f"-print-file-name={library}"], capture=True).stdout.strip()
        if not Path(location).is_file():
            raise RuntimeError(f"Compiler did not resolve required preload library: {library}")
        preload.append(location)
    py_env = env.copy()
    py_env["LD_PRELOAD"] = ":".join(preload)
    py_env["PYTHONPATH"] = python_env(build)["PYTHONPATH"]
    py_env.setdefault("NEOGRAPH_TEST_PLUGIN_PATH", str(find_test_native_plugin(build)))
    py_env["ASAN_OPTIONS"] = "detect_leaks=1:halt_on_error=1:abort_on_error=0:print_suppressions=0"
    run([sys.executable, "-m", "pytest", "bindings/python/tests/", "-q"], env=py_env)


_NINJA_EXE_RE = re.compile(
    r"^(.+?):\s+(?:CXX|C)_EXECUTABLE_LINKER__(.+?)_(?:Debug|Release|RelWithDebInfo|MinSizeRel)$"
)


def ninja_executable_targets(build):
    """Return `(all_targets, exe_outputs)` for non-dependency executables in a Ninja build."""
    targets_out = run(["ninja", "-C", build, "-t", "targets", "all"], capture=True).stdout
    all_targets = set()
    exe_outputs = {}
    for line in targets_out.splitlines():
        if ":" not in line:
            continue
        all_targets.add(line.split(":", 1)[0].strip())
        match = _NINJA_EXE_RE.match(line.strip())
        if not match:
            continue
        out_rel_str, rule_target = match.group(1).strip(), match.group(2).strip()
        if out_rel_str.endswith(".cmake"):
            continue
        out_rel = Path(out_rel_str)
        if not out_rel.parts or out_rel.parts[0] == "_deps":
            continue
        target_name = out_rel.name if out_rel.name in all_targets else rule_target
        exe_outputs[target_name] = out_rel
    return all_targets, exe_outputs


def parse_gtest_includes(tests_ctest_file):
    """Map each discovered GTest executable name to its CTest include lines in order."""
    if not tests_ctest_file.is_file():
        raise RuntimeError(f"Missing CTest file: {tests_ctest_file}")
    includes = {}
    for raw in tests_ctest_file.read_text(encoding="utf-8", errors="replace").splitlines():
        line = raw.strip()
        if not line.startswith("include("):
            continue
        match = re.search(r'/([^/]+?)(?:\[\d+\]_include|_labels_\d+)\.cmake["\]]*\)$', line)
        if not match:
            raise RuntimeError(f"Unrecognized include line in {tests_ctest_file}: {line}")
        includes.setdefault(match.group(1), []).append(line)
    return includes


def parse_example_smoke_tests(examples_ctest_file):
    """Map each example/cookbook executable name to its registered offline smoke test names."""
    mapping = {}
    if not examples_ctest_file.is_file():
        return mapping
    for raw in examples_ctest_file.read_text(encoding="utf-8", errors="replace").splitlines():
        line = raw.strip()
        if not line.startswith("add_test("):
            continue
        name_match = re.match(r'^add_test\(\s*(?:\[=\[(.*?)\]=\]|"([^"]+)"|([^\s)]+))', line)
        if not name_match:
            raise RuntimeError(f"Unrecognized add_test line in {examples_ctest_file}: {line}")
        test_name = next(group for group in name_match.groups() if group is not None)
        if test_name == "examples.index":
            continue
        exe_match = re.search(r'(?:"--exe"|--exe)\s+(?:\[=\[(.*?)\]=\]|"([^"]+)"|([^\s)]+))', line)
        if not exe_match:
            raise RuntimeError(f"Example smoke test {test_name!r} missing --exe argument in {examples_ctest_file}")
        exe_path = next(group for group in exe_match.groups() if group is not None)
        mapping.setdefault(Path(exe_path).name, []).append(test_name)
    return mapping


def _unlink_objects(directory):
    if directory.is_dir():
        for artifact in directory.rglob("*"):
            if artifact.is_file() and not artifact.is_symlink() and artifact.suffix in (".o", ".dwo"):
                artifact.unlink()


def unlink_target_artifacts(build, target_name, out_rel, *, remove_gtest_cmake=False):
    """Delete one target's executable, per-target `.o`/`.dwo`, and optional GTest discovery file."""
    exe_path = build / out_rel
    if exe_path.is_file() and not exe_path.is_symlink():
        exe_path.unlink()
    _unlink_objects(exe_path.parent / "CMakeFiles" / f"{target_name}.dir")
    if out_rel.parent == Path("."):
        _unlink_objects(build / "examples" / "CMakeFiles" / f"{target_name}.dir")
    if remove_gtest_cmake:
        tests_dir = build / "tests"
        prefix = f"{target_name}["
        if tests_dir.is_dir():
            for entry in tests_dir.iterdir():
                if (entry.is_file() and not entry.is_symlink()
                        and entry.name.startswith(prefix) and entry.name.endswith("]_tests.cmake")):
                    entry.unlink()


def sanitizer(args):
    require_platform("Linux")
    build = args.work_dir / "build"
    asan = args.profile == "asan"
    shard_mode, shard_index, shard_total = parse_asan_shard(getattr(args, "shard", None))
    generator = "Ninja" if (asan and shutil.which("ninja")) else None
    if getattr(args, "shard", None) and not (asan and generator == "Ninja"):
        raise RuntimeError("--shard requires asan with the Ninja generator")
    is_python_only = asan and shard_mode == "python"
    options = definitions(CMAKE_BUILD_TYPE="Debug",
                          NEOGRAPH_BUILD_TESTS="ON",
                          NEOGRAPH_BUILD_EXAMPLES="OFF" if is_python_only else "ON",
                          NEOGRAPH_BUILD_BENCHMARKS="OFF",
                          NEOGRAPH_BUILD_ACP_HTTP_SERVER="ON",
                          NEOGRAPH_BUILD_POSTGRES="ON" if asan else "OFF",
                          NEOGRAPH_USE_PCH="ON")
    env = os.environ.copy()
    if asan:
        if shard_mode in ("all", "core-python-examples", "python"):
            require_python("pytest", "pydantic", "certifi")
            require_tools("gcc")
        require_postgres()
        suppression = ROOT / "tests/lsan_suppressions.txt"
        if re.search(r"^\s*leak:.*(?:neograph::|NeoGraph)", suppression.read_text(), re.MULTILINE):
            raise RuntimeError("LSan suppressions must never match NeoGraph symbols")
        flags = "-fsanitize=address,undefined -fno-omit-frame-pointer -O1 -ffunction-sections -fdata-sections"
        link_flags = "-fsanitize=address,undefined -Wl,--gc-sections"
        if shutil.which("ld.lld"):
            link_flags += " -fuse-ld=lld"
        # Line tables (-g1 -gsplit-dwarf), section GC, lld, and 2-way link pooling keep full
        # symbolized reports while avoiding GNU ld OOM and multi-binary debug duplication.
        pybind_on = "ON" if shard_mode in ("all", "core-python-examples", "python") else "OFF"
        jarvis_on = "OFF" if is_python_only else "ON"
        options += definitions(NEOGRAPH_BUILD_COOKBOOK_JARVIS=jarvis_on, NEOGRAPH_JARVIS_FORCE_MOCK="ON",
                               NEOGRAPH_BUILD_PROGRAM="ON", NEOGRAPH_BUILD_QUICKJS_CONTROL="ON",
                               NEOGRAPH_BUILD_PYBIND=pybind_on, CMAKE_C_FLAGS=flags, CMAKE_CXX_FLAGS=flags,
                               CMAKE_C_FLAGS_DEBUG="-g1 -gsplit-dwarf",
                               CMAKE_CXX_FLAGS_DEBUG="-g1 -gsplit-dwarf",
                               CMAKE_EXE_LINKER_FLAGS=link_flags,
                               CMAKE_SHARED_LINKER_FLAGS=link_flags,
                               CMAKE_MODULE_LINKER_FLAGS=link_flags)
        if generator == "Ninja":
            options += definitions(CMAKE_JOB_POOLS="link=2", CMAKE_JOB_POOL_LINK="link")
        env.update(ASAN_OPTIONS="detect_leaks=1:halt_on_error=1:abort_on_error=0:strict_init_order=1",
                   UBSAN_OPTIONS="print_stacktrace=1:halt_on_error=1",
                   LSAN_OPTIONS=f"suppressions={suppression}:exitcode=23")
        prefix = ()
    else:
        require_tools("setarch")
        options += definitions(CMAKE_CXX_FLAGS="-fsanitize=thread -fno-omit-frame-pointer -O1 -g",
                               CMAKE_EXE_LINKER_FLAGS="-fsanitize=thread")
        env.pop("NEOGRAPH_TEST_POSTGRES_URL", None)
        env["TSAN_OPTIONS"] = ("halt_on_error=0:second_deadlock_stack=1:exitcode=66:"
                               f"suppressions={ROOT / 'tests/tsan_suppressions.txt'}")
        prefix = ("setarch", platform.machine(), "-R")
    if args.ccache:
        require_tools("ccache")
        os.environ.setdefault("CCACHE_SLOPPINESS", CCACHE_PCH_SLOPPINESS)
        env.setdefault("CCACHE_SLOPPINESS", CCACHE_PCH_SLOPPINESS)
        options += definitions(CMAKE_C_COMPILER_LAUNCHER="ccache", CMAKE_CXX_COMPILER_LAUNCHER="ccache")
    configure(build, options, generator=generator)
    if asan and generator == "Ninja" and is_python_only:
        build_targets(build, args.jobs, "_neograph", "neograph_test_native_plugin", prefix=prefix)
        env["NEOGRAPH_TEST_PLUGIN_PATH"] = str(find_test_native_plugin(build))
        run_asan_pytest(build, env)
        return
    if asan and generator == "Ninja":
        all_ninja_targets, exe_outputs = ninja_executable_targets(build)
        gtest_includes = parse_gtest_includes(build / "tests" / "CTestTestfile.cmake")
        gtest_targets = sorted(gtest_includes)
        missing_gtest_exes = [target for target in gtest_targets if target not in exe_outputs]
        if missing_gtest_exes:
            raise RuntimeError(f"GTest targets missing from Ninja executable map: {missing_gtest_exes}")
        test_exe_names = sorted(
            name for name, rel in exe_outputs.items() if rel.parts and rel.parts[0] == "tests"
        )
        non_gtest_test_targets = sorted(set(test_exe_names) - set(gtest_targets))
        wave1_examples = [
            target for target in (
                "example_program_plan_intake",
                "example_harness_mcp_server",
                "neograph_harness_mcp",
                "cookbook_program_chatbot",
                "example_acp_server",
                "example_mcp_server",
            )
            if target in all_ninja_targets
        ]
        example_smoke_map = parse_example_smoke_tests(build / "examples" / "CTestTestfile.cmake")
        all_smoke_tests = {name for names in example_smoke_map.values() for name in names}
        wave1_set = set(wave1_examples)
        wave2_targets = sorted(
            name for name in exe_outputs
            if re.fullmatch(r"(example_[A-Za-z0-9_]+|cookbook_[A-Za-z0-9_]+)", name)
            and name not in wave1_set
        )
        missing_examples = set(ASAN_EXAMPLES) - (set(wave2_targets) | wave1_set)
        if missing_examples:
            raise RuntimeError(f"Expected ASAN_EXAMPLES missing from Ninja targets: {sorted(missing_examples)}")

        run_phase1_and_examples = shard_mode in ("all", "core-python-examples", "core-examples")
        run_pytest = shard_mode in ("all", "core-python-examples")
        run_gtest = shard_mode in ("all", "gtest")
        ran_smoke_tests = set()
        ran_asan_examples = set()
        keep_for_phase2 = {"neograph_record_v3_dictionary_trainer"}

        # Build, test, and unlink in bounded phases (and optional CI shards) so static ASan
        # binaries stay within runner disk limits and serialized Postgres tests stay parallelized.
        if run_phase1_and_examples:
            log_disk_usage("asan-phase1-start", build)
            phase1_targets = [
                *non_gtest_test_targets,
                *(("_neograph", "neograph_test_native_plugin") if run_pytest else ()),
                *wave1_examples,
            ]
            build_targets(build, args.jobs, *phase1_targets, prefix=prefix)
            log_disk_usage("asan-phase1-built", build)
            sanitizer_ctest(
                build, args.jobs, "-E", "BIG_|valgrind|^pybind_|^(example|cookbook)[.]|_NOT_BUILT$",
                env=env, prefix=prefix, timeout=SANITIZER_TEST_TIMEOUT)
            if run_pytest:
                run_asan_pytest(build, env)
            w1_smoke = [name for target in wave1_examples for name in example_smoke_map.get(target, ())]
            if w1_smoke:
                w1_regex = "^(" + "|".join(re.escape(name) for name in w1_smoke) + ")$"
                sanitizer_ctest(build, args.jobs, "-L", "examples-offline", "-R", w1_regex,
                                env=env, prefix=prefix, timeout=SANITIZER_TEST_TIMEOUT)
                ran_smoke_tests.update(w1_smoke)
            for target in wave1_examples:
                if target in ASAN_EXAMPLES:
                    run([*prefix, build / exe_outputs[target]], env=env, timeout=90)
                    ran_asan_examples.add(target)

            for target in non_gtest_test_targets + wave1_examples:
                if (target not in keep_for_phase2 or not run_gtest) and target in exe_outputs:
                    unlink_target_artifacts(build, target, exe_outputs[target])
            for py_dir in (build, build / "neograph_engine", build / "bindings" / "python"):
                if py_dir.is_dir():
                    for so_file in py_dir.glob("_neograph*.so"):
                        if so_file.is_file() and not so_file.is_symlink():
                            so_file.unlink()
            _unlink_objects(build / "bindings" / "python" / "CMakeFiles")
            log_disk_usage("asan-phase1-cleaned", build)

        if run_gtest:
            if shard_total > 1:
                split_targets = [target for target in ASAN_SPLIT_GTEST_TARGETS if target in gtest_includes]
                split_set = set(split_targets)
                regular_all = [target for target in gtest_targets if target not in split_set]
                regular_targets = [
                    target for idx, target in enumerate(regular_all) if idx % shard_total == shard_index - 1
                ]
            else:
                split_targets = []
                regular_targets = gtest_targets

            print(
                f"[asan-shard:{args.shard or 'all'}] split={split_targets} regular={len(regular_targets)}",
                flush=True,
            )
            log_disk_usage("asan-gtest-start", build)
            chunk_dir = build / "_asan_chunk_ctest"
            for target in split_targets:
                build_targets(build, args.jobs, target, prefix=prefix)
                shutil.rmtree(chunk_dir, ignore_errors=True)
                chunk_dir.mkdir(parents=True, exist_ok=True)
                (chunk_dir / "CTestTestfile.cmake").write_text(
                    "\n".join(gtest_includes[target]) + "\n", encoding="utf-8"
                )
                sanitizer_ctest(
                    chunk_dir, args.jobs, "-I", f"{shard_index},,{shard_total}",
                    "-E", "BIG_|valgrind|^pybind_", env=env, prefix=prefix, timeout=SANITIZER_TEST_TIMEOUT)
                unlink_target_artifacts(build, target, exe_outputs[target], remove_gtest_cmake=True)
                log_disk_usage(f"asan-split-{target}", build)
            for idx, group in enumerate(chunks(regular_targets, ASAN_CHUNK_SIZE), 1):
                build_targets(build, args.jobs, *group, prefix=prefix)
                shutil.rmtree(chunk_dir, ignore_errors=True)
                chunk_dir.mkdir(parents=True, exist_ok=True)
                chunk_lines = [line for target in group for line in gtest_includes[target]]
                (chunk_dir / "CTestTestfile.cmake").write_text("\n".join(chunk_lines) + "\n", encoding="utf-8")
                sanitizer_ctest(chunk_dir, args.jobs, "-E", "BIG_|valgrind|^pybind_",
                                env=env, prefix=prefix, timeout=SANITIZER_TEST_TIMEOUT)
                for target in group:
                    unlink_target_artifacts(build, target, exe_outputs[target], remove_gtest_cmake=True)
                log_disk_usage(f"asan-gtest-chunk-{idx}", build)
            shutil.rmtree(chunk_dir, ignore_errors=True)
            for trainer in keep_for_phase2:
                if trainer in exe_outputs:
                    unlink_target_artifacts(build, trainer, exe_outputs[trainer])
            _unlink_objects(build / "tests" / "CMakeFiles")

        if run_phase1_and_examples:
            for idx, group in enumerate(chunks(wave2_targets, ASAN_CHUNK_SIZE), 1):
                build_targets(build, args.jobs, *group, prefix=prefix)
                group_smoke = [name for target in group for name in example_smoke_map.get(target, ())]
                if group_smoke:
                    group_regex = "^(" + "|".join(re.escape(name) for name in group_smoke) + ")$"
                    sanitizer_ctest(build, args.jobs, "-L", "examples-offline", "-R", group_regex,
                                    env=env, prefix=prefix, timeout=SANITIZER_TEST_TIMEOUT)
                    ran_smoke_tests.update(group_smoke)
                for target in group:
                    if target in ASAN_EXAMPLES:
                        run([*prefix, build / exe_outputs[target]], env=env, timeout=90)
                        ran_asan_examples.add(target)
                for target in group:
                    unlink_target_artifacts(build, target, exe_outputs[target])
                log_disk_usage(f"asan-examples-chunk-{idx}", build)

            missing_smoke = all_smoke_tests - ran_smoke_tests
            if missing_smoke:
                raise RuntimeError(f"Offline example smoke tests missed by chunked ASan run: {sorted(missing_smoke)}")
            missing_asan = set(ASAN_EXAMPLES) - ran_asan_examples
            if missing_asan:
                raise RuntimeError(f"ASAN_EXAMPLES missed by chunked ASan run: {sorted(missing_asan)}")
    else:
        build_targets(build, args.jobs, prefix=prefix)
        # pybind_* tests run separately below with the interpreter preload boundary.
        # The tests share no state (each takes its own temporary directories, ports and
        # PostgreSQL schemas), so the ASan run uses every job; one at a time it took
        # 79 minutes, more than half of the job. On a slow runner a few timing-bound tests can
        # still miss their budget in parallel, so failures without a sanitizer report get one
        # serial retry.
        # SoundnessAgreement.VerdictsMatchTheReferenceOnEveryHarnessGraph is a purely single-threaded
        # combinatorial verifier (covered in full by native Release and ASan+UBSan+LSan) near 900s under -O1 TSan.
        sanitizer_ctest(
            build, args.jobs if asan else min(args.jobs, 2), "-E",
            "BIG_|valgrind|^pybind_" if asan else "BIG_|valgrind|^SoundnessAgreement[.]VerdictsMatchTheReferenceOnEveryHarnessGraph$",
            env=env, prefix=prefix,
            timeout=SANITIZER_TEST_TIMEOUT if asan else TEST_TIMEOUT)
        for example in ASAN_EXAMPLES if asan else TSAN_EXAMPLES:
            run([*prefix, binary(build, example)], env=env, timeout=90)
        if asan:
            run_asan_pytest(build, env)


# The tests of the MSVC AddressSanitizer job. CoroutineLocalDestructionTest is the probe of the toolchain and runs first.
MSVC_ASAN_PROBE_REGEX = "^CoroutineLocalDestructionTest[.]"
MSVC_ASAN_TEST_REGEX = ("^(QuickJS[.]|QuickJsRuntimeTest[.]|ProgramCompilerTest[.]JavaScript|"
                        "ProgramRuntimeTest[.]JavaScript|ProgramCatalogTest[.]JavaScript)")
# Tests that depend on the destruction of coroutine locals during exception unwinding, one name per line.
MSVC_ASAN_UNWIND_DEPENDENT_TESTS = ROOT / "scripts" / "msvc_asan_unwind_dependent_tests.txt"


def read_test_names(path):
    """The test names of a list file: one per line, blank lines and lines that start with # skipped."""
    names = []
    for line in Path(path).read_text(encoding="utf-8").splitlines():
        name = line.strip()
        if not name or name.startswith("#"):
            continue
        if name in names:
            raise RuntimeError(f"{path} lists {name} twice")
        names.append(name)
    return names


def exact_names_pattern(names):
    """A ctest regular expression that matches exactly the given test names."""
    return "^(" + "|".join(re.escape(name) for name in names) + ")$"


def ctest_test_names(build, regex):
    """The names of the tests that ctest selects with `regex`, from its structured listing."""
    listing = run(["ctest", "--test-dir", build, "-C", "Release", "-N", "-R", regex,
                   "--show-only=json-v1"], capture=True)
    return [test["name"] for test in json.loads(listing.stdout)["tests"]]


def msvc_asan(args):
    require_platform("Windows")
    require_tools("cl", "ninja")
    compiler = subprocess.run(["cl"], stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
    version = re.search(r"\b(19\.\d+\.\d+)\b", compiler.stdout)
    if version is None or tuple(map(int, version[1].split("."))) < (19, 50, 0):
        raise RuntimeError("MSVC ASan requires VS 2026 compatible MSVC >=19.50; 19.44 coroutine ASan is unsafe")
    # MSVC 19.52 <optional> ASan poisoning triggers false-positive use-after-poison under /O2
    # speculative reads of disengaged storage (Microsoft STL issue #6291). _DISABLE_OPTIONAL_ANNOTATION
    # disables only <optional> container annotations while preserving all other ASan/STL checks.
    options = minimal_options() + definitions(CMAKE_BUILD_TYPE="Release", NEOGRAPH_BUILD_MCP_CLIENT="OFF",
        NEOGRAPH_BUILD_MCP_SERVER="OFF", NEOGRAPH_BUILD_PROGRAM="ON", NEOGRAPH_BUILD_QUICKJS_CONTROL="ON",
        NEOGRAPH_BUILD_TESTS="ON", NEOGRAPH_BUILD_EXAMPLES="OFF", NEOGRAPH_BUILD_BENCHMARKS="OFF",
        CMAKE_C_FLAGS="/fsanitize=address /Zi",
        CMAKE_CXX_FLAGS="/fsanitize=address /Zi /D_DISABLE_OPTIONAL_ANNOTATION",
        CMAKE_EXE_LINKER_FLAGS="/INCREMENTAL:NO /DEBUG")
    build = args.work_dir / "build"
    configure(build, options, generator="Ninja")
    build_targets(build, args.jobs, "neograph_program_tests", "neograph_quickjs_tests", "neograph_quickjs_c_smoke")
    if not ctest_test_names(build, MSVC_ASAN_PROBE_REGEX):
        raise RuntimeError("The toolchain probe CoroutineLocalDestructionTest is not built")
    unwind_dependent = read_test_names(MSVC_ASAN_UNWIND_DEPENDENT_TESTS)
    # The probe: does a coroutine's local get destroyed when the coroutine ends by an exception? Whether it does is
    # a property of the toolchain, so its failure is not the job's.
    try:
        ctest(build, 1, "-R", MSVC_ASAN_PROBE_REGEX, timeout=SANITIZER_TEST_TIMEOUT)
        destroys_locals_on_unwind = True
    except subprocess.CalledProcessError:
        destroys_locals_on_unwind = False
    if destroys_locals_on_unwind:
        if unwind_dependent:
            raise RuntimeError(
                "The toolchain destroys a coroutine's locals when it ends by an exception, so the exclusions of "
                f"{MSVC_ASAN_UNWIND_DEPENDENT_TESTS.name} are stale and must be removed: " + ", ".join(unwind_dependent))
        ctest(build, 1, "-R", MSVC_ASAN_TEST_REGEX, timeout=SANITIZER_TEST_TIMEOUT)
        return
    selected = set(ctest_test_names(build, MSVC_ASAN_TEST_REGEX))
    unknown = [name for name in unwind_dependent if name not in selected]
    if unknown:
        raise RuntimeError(f"{MSVC_ASAN_UNWIND_DEPENDENT_TESTS.name} lists tests this job does not run: " +
                           ", ".join(unknown))
    print("The toolchain does not destroy a coroutine's locals when it ends by an exception "
          "(CoroutineLocalDestructionTest fails). Excluded from this run: " +
          (", ".join(unwind_dependent) if unwind_dependent else "none"), flush=True)
    exclusion = ["-E", exact_names_pattern(unwind_dependent)] if unwind_dependent else []
    ctest(build, 1, "-R", MSVC_ASAN_TEST_REGEX, *exclusion, timeout=SANITIZER_TEST_TIMEOUT)


def archive_commit(ref, work_dir, name):
    """The tree of a commit exported beside the build directories: (commit, source directory).

    git archive leaves the checkout without another worktree.
    """
    commit = run(["git", "rev-parse", "--verify", ref + "^{commit}"], capture=True).stdout.strip()
    archive = work_dir / (name + ".tar")
    source = work_dir / name
    run(["git", "archive", "--format=tar", "-o", archive, commit])
    source.mkdir()
    with tarfile.open(archive) as tree:
        if hasattr(tarfile, "data_filter"):
            tree.extractall(source, filter="data")
        else:
            tree.extractall(source)
    archive.unlink()
    return commit, source


def configured_targets(build):
    """Names of the targets a configured build directory can build."""
    if "CMAKE_GENERATOR:INTERNAL=Ninja" in (build / "CMakeCache.txt").read_text(errors="replace"):
        listing = run(["ninja", "-C", build, "-t", "targets", "all"], capture=True).stdout
    else:
        listing = run(["cmake", "--build", build, "--target", "help"], capture=True).stdout
    return set(re.findall(r"^(?:\.\.\. )?([^\s:]+)", listing, re.MULTILINE))


def bench_ab(args):
    """The benchmarks of benchmarks/ci_ab_gates.json on this build and a base build, side by side."""
    require_platform("Linux")
    require_tools("git")
    from run_ci_ab_gates import load_gates
    document, _ = load_gates()
    targets = list(dict.fromkeys(workload["target"] for workload in document["workloads"]))
    options = definitions(CMAKE_BUILD_TYPE="Release", NEOGRAPH_BUILD_BENCHMARKS="ON", NEOGRAPH_BUILD_PROGRAM="ON",
        NEOGRAPH_BUILD_POSTGRES="OFF", NEOGRAPH_BUILD_TESTS="OFF", NEOGRAPH_BUILD_EXAMPLES="OFF")
    head = args.work_dir / "head"
    configure(head, options)
    build_targets(head, args.jobs, *targets)
    comparison = []
    if args.base == "head":
        # An A/A run: the head against itself, to measure the noise of this machine.
        comparison = ["--base-dir", head]
    elif args.base:
        base_commit, source = archive_commit(args.base, args.work_dir, "base-source")
        base = args.work_dir / "base"
        configure(base, options, source=source)
        # An older base may lack a benchmark; the runner reports its cases as having no base.
        present = [target for target in targets if target in configured_targets(base)]
        absent = [target for target in targets if target not in present]
        if absent:
            print(f"base {base_commit[:12]} has no target {', '.join(absent)}", flush=True)
        build_targets(base, args.jobs, *present)
        comparison = ["--base-dir", base, "--base-commit", base_commit]
    if args.calibrate:
        comparison += ["--calibrate", args.calibrate]
    run([sys.executable, ROOT / "scripts/run_ci_ab_gates.py", "--head-dir", head, *comparison,
         "--output", args.work_dir / "bench-ab.json"])


def quickjs_performance(args):
    require_platform("Linux")
    require_tools("git")
    checkout = run(["git", "rev-parse", "--show-toplevel"], capture=True).stdout.strip()
    if Path(checkout).resolve() != ROOT:
        raise RuntimeError("QuickJS's immutable provenance gate requires this source root to be a Git checkout")
    # The old matrix's two fresh configurations and its immutable runner/thresholds.
    options = minimal_options() + definitions(CMAKE_BUILD_TYPE="Release", NEOGRAPH_BUILD_TESTS="OFF",
        NEOGRAPH_BUILD_BENCHMARKS="ON", NEOGRAPH_BUILD_PROGRAM="ON", NEOGRAPH_BUILD_EXAMPLES="OFF",
        NEOGRAPH_BUILD_MCP_CLIENT="OFF", NEOGRAPH_BUILD_MCP_SERVER="OFF")
    disabled = args.work_dir / "quickjs-disabled"
    enabled = args.work_dir / "quickjs-enabled"
    configure(disabled, options + definitions(NEOGRAPH_BUILD_QUICKJS_CONTROL="OFF"))
    build_targets(disabled, args.jobs, "bench_core_quickjs_probe")
    configure(enabled, options + definitions(NEOGRAPH_BUILD_QUICKJS_CONTROL="ON"))
    build_targets(enabled, args.jobs, "bench_core_quickjs_probe", "bench_quickjs_primitives", "bench_quickjs_control")
    comparison = []
    if args.base:
        # The base commit's own tree and benchmarks, built beside the head's
        # and measured on this machine (#476).
        base_commit, source = archive_commit(args.base, args.work_dir, "quickjs-base-source")
        base = args.work_dir / "quickjs-base"
        configure(base, options + definitions(NEOGRAPH_BUILD_QUICKJS_CONTROL="ON"), source=source)
        build_targets(base, args.jobs, "bench_quickjs_primitives", "bench_quickjs_control")
        comparison = ["--base-primitive-binary", binary(base, "bench_quickjs_primitives"),
                      "--base-control-binary", binary(base, "bench_quickjs_control"),
                      "--base-commit", base_commit]
    run([sys.executable, ROOT / "scripts/run_quickjs_performance.py",
         "--primitive-binary", binary(enabled, "bench_quickjs_primitives"),
         "--control-binary", binary(enabled, "bench_quickjs_control"),
         "--core-enabled-binary", binary(enabled, "bench_core_quickjs_probe"),
         "--core-disabled-binary", binary(disabled, "bench_core_quickjs_probe"),
         *comparison,
         "--output", args.work_dir / "quickjs-performance.json"])


def simple_native(args):
    build = args.work_dir / "build"
    if args.profile == "grpc":
        options = definitions(NEOGRAPH_BUILD_TESTS="ON", NEOGRAPH_BUILD_GRPC="ON", NEOGRAPH_BUILD_A2A="OFF",
            NEOGRAPH_BUILD_ACP="OFF", NEOGRAPH_BUILD_POSTGRES="OFF", NEOGRAPH_BUILD_SQLITE="OFF",
            NEOGRAPH_USE_LIBCURL="OFF", NEOGRAPH_BUILD_EXAMPLES="OFF")
        configure(build, options)
        build_targets(build, args.jobs, "neograph_grpc_graph_contract_tests", "neograph_grpc_client_tests")
        ctest(build, args.jobs, "-R", "^neograph\\.(grpc_graph_contract|grpc_client)$")
    elif args.profile == "benchmark":
        require_platform("Linux")
        configure(build, definitions(CMAKE_BUILD_TYPE="Release", NEOGRAPH_BUILD_BENCHMARKS="ON",
                                     NEOGRAPH_BUILD_POSTGRES="OFF", NEOGRAPH_BUILD_TESTS="OFF"))
        build_targets(build, args.jobs, "bench_async_http", "bench_async_fanout", "bench_neograph")
        run([sys.executable, ROOT / "scripts/check_ci_benchmarks.py", build])
    elif args.profile == "fuzz":
        require_platform("Linux")
        require_tools("clang", "clang++")
        configure(build, definitions(CMAKE_BUILD_TYPE="Debug", CMAKE_C_COMPILER="clang", CMAKE_CXX_COMPILER="clang++",
            NEOGRAPH_BUILD_TESTS="ON", NEOGRAPH_BUILD_FUZZ="ON", NEOGRAPH_BUILD_EXAMPLES="OFF",
            NEOGRAPH_BUILD_BENCHMARKS="OFF", NEOGRAPH_BUILD_POSTGRES="OFF"))
        build_targets(build, args.jobs, "fuzz_graph_compile")
        # libFuzzer writes new corpus members: never mutate the source corpus.
        corpus = args.work_dir / "corpus"
        shutil.copytree(ROOT / "tests/fuzz/corpus/graph_compile", corpus)
        run([binary(build, "fuzz_graph_compile", "tests/fuzz"), "-max_total_time=60", "-timeout=10", "-seed=42", corpus],
            cwd=args.work_dir)
    else:
        require_tools("ninja")
        configure(build, minimal_options() + definitions(CMAKE_BUILD_TYPE="Release", BUILD_SHARED_LIBS="ON",
            NEOGRAPH_BUILD_TESTS="OFF", NEOGRAPH_BUILD_EXAMPLES="OFF", SP_BUILD_TESTS="OFF",
            SP_BUILD_CANARY="OFF", SP_BUILD_RUNTIME_TESTS="ON"), generator="Ninja")
        build_targets(build, args.jobs, "sp_native_archive_portability_tests")
        ctest(build / "_deps/neograph_schemaprovider-build", args.jobs, "-R", "^native_archive_portability$")


def packaging(args):
    if args.profile == "sdist":
        require_python("build", "twine", "scikit_build_core", "pybind11", "ninja")
        tag = args.release_tag
        if tag:
            version = re.search(r'^version\s*=\s*"([^"\n]+)"', (ROOT / "pyproject.toml").read_text(), re.MULTILINE)
            if version is None or tag != "v" + version[1]:
                raise RuntimeError("Release tag does not match pyproject.toml project.version")
        destination = args.work_dir / "dist"
        run([sys.executable, "-m", "build", "--sdist", "--no-isolation", "--outdir", destination, ROOT])
        archives = list(destination.glob("*.tar.gz"))
        if len(archives) != 1:
            raise RuntimeError("Expected exactly one source distribution")
        run([sys.executable, "-m", "twine", "check", *archives])
    else:
        require_python("cibuildwheel")
        if not args.arch:
            raise RuntimeError("wheel requires --arch (x86_64/aarch64/arm64/AMD64)")
        env = os.environ.copy()
        env["CIBW_ARCHS"] = args.arch
        if args.python:
            env["CIBW_BUILD"] = f"{args.python}-*"
        env["CMAKE_BUILD_PARALLEL_LEVEL"] = str(args.jobs)
        if platform.system() == "Linux":
            passed = env.get("CIBW_ENVIRONMENT_PASS_LINUX", "").split()
            env["CIBW_ENVIRONMENT_PASS_LINUX"] = " ".join(dict.fromkeys([*passed, "CMAKE_BUILD_PARALLEL_LEVEL"]))
        elif platform.system() == "Darwin":
            # Preserve the existing repair tool and floors without depending on
            # GitHub's source-dist/source directory layout when invoked locally.
            # The floor is the one pyproject.toml gives cibuildwheel for macOS.
            floor = tomllib.loads((ROOT / "pyproject.toml").read_text(encoding="utf-8"))[
                "tool"]["cibuildwheel"]["macos"]["environment"]["MACOSX_DEPLOYMENT_TARGET"]
            env["CIBW_REPAIR_WHEEL_COMMAND_MACOS"] = (
                f'python "{ROOT / "cmake/repair-macos-wheel.py"}" --require-archs {{delocate_archs}} '
                f'--require-target-macos-version {floor} -w "{{dest_dir}}" "{{wheel}}"')
        elif platform.system() == "Windows":
            require_tools("cl", "vcpkg")
            vcpkg_root = Path(env.get("VCPKG_INSTALLATION_ROOT") or env.get("VCPKG_ROOT") or
                              Path(shutil.which("vcpkg")).parent).resolve()
            toolchain = vcpkg_root / "scripts/buildsystems/vcpkg.cmake"
            if not toolchain.is_file():
                raise RuntimeError(f"Required vcpkg toolchain missing: {toolchain}")
            installed = args.work_dir / "vcpkg-installed"
            downloads = args.work_dir / "vcpkg-downloads"
            downloads.mkdir()
            env["VCPKG_INSTALLATION_ROOT"] = vcpkg_root.as_posix()
            env["VCPKG_INSTALLED_DIR"] = installed.as_posix()
            env["NEOGRAPH_WHEEL_VCPKG_MANIFEST_DIR"] = (ROOT / "cmake/windows-wheel").as_posix()
            env["VCPKG_DOWNLOADS"] = downloads.as_posix()
            # vcpkg's openssl.exe looks for its configuration under a fixed
            # C:\Program Files\Common Files\SSL that does not exist, so `openssl req`
            # (the TLS test fixtures) fails unless the shipped config is named explicitly.
            env["OPENSSL_CONF"] = (installed / "x64-windows/tools/openssl/openssl.cnf").as_posix()
            env["PATH"] = os.pathsep.join((str(installed / "x64-windows/tools/openssl"),
                                           str(installed / "x64-windows/bin"), env["PATH"]))
        if getattr(args, "smoke", False):
            smoke_runner = (
                "import os, subprocess, sys; "
                "env = os.environ.copy(); "
                "env.pop('LD_LIBRARY_PATH', None); "
                "env.pop('DYLD_LIBRARY_PATH', None); "
                "env.pop('PYTHONPATH', None); "
                "subprocess.run([sys.executable, '-m', 'pytest', '-q', *sys.argv[1:4]], env=env, check=True)"
            )
            smoke_tests = (
                '"{package}/bindings/python/tests/test_smoke.py" '
                '"{package}/bindings/python/tests/test_grpc_client.py" '
                '"{package}/bindings/python/tests/test_native_plugin.py"'
            )
            if platform.system() == "Linux":
                env["CIBW_TEST_COMMAND_LINUX"] = (
                    f'python -c "{smoke_runner}; '
                    "subprocess.run([sys.executable, '-I', sys.argv[4], '--package', sys.argv[5]], "
                    'env=env, check=True)" '
                    f'{smoke_tests} "{{package}}/cmake/test-wheel-lgpl-replacement.py" "{{package}}"'
                )
            elif platform.system() == "Darwin":
                env["CIBW_TEST_COMMAND_MACOS"] = (
                    f'python -c "{smoke_runner}; '
                    "subprocess.run([sys.executable, '-I', sys.argv[4]], env=env, check=True)\" "
                    f'{smoke_tests} "{{package}}/cmake/test-macos-wheel-relocation.py"'
                )
            elif platform.system() == "Windows":
                env["CIBW_TEST_COMMAND_WINDOWS"] = f'python -c "{smoke_runner}" {smoke_tests}'
        run_cibuildwheel([sys.executable, "-m", "cibuildwheel", ROOT, "--output-dir", args.work_dir / "wheelhouse"], env=env)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("profile", choices=PROFILES)
    parser.add_argument("--work-dir", required=True, type=Path, help="Fresh owned output directory; never cleaned automatically")
    parser.add_argument("--jobs", required=True, type=jobs_count, help="parallel build jobs: a number or auto")
    parser.add_argument("--ccache", action="store_true",
                        help="native-linux, native-posix, native-windows, asan, tsan, install: use explicitly provisioned ccache")
    parser.add_argument("--shard", help="asan or native-linux: run a subset shard")
    parser.add_argument("--scope", choices=("full", "pr"), default="full",
                        help="native-linux, native-posix, native-windows: full suite or PR-scoped subset")
    parser.add_argument("--smoke-only", action="store_true",
                        help="native-windows: build and run targeted smoke targets only")
    parser.add_argument("--smoke", action="store_true",
                        help="wheel: run smoke tests instead of the full Python suite")
    parser.add_argument("--shared", action="store_true", help="install: shared-library mode")
    mode = parser.add_mutually_exclusive_group()
    mode.add_argument("--core-only", action="store_true", help="install: Core-only consumer")
    mode.add_argument("--program", action="store_true", help="install: Program C++ and C ABI consumers")
    parser.add_argument("--quickjs", action="store_true", help="install: include private-symbol and second-engine collision checks")
    parser.add_argument("--release-tag", help="sdist: enforce v<project.version>")
    parser.add_argument("--arch", choices=("x86_64", "aarch64", "arm64", "AMD64"), help="wheel: exact cibuildwheel matrix architecture")
    parser.add_argument("--generator", help="native-windows: CMake generator (default Ninja; for example \"Visual Studio 17 2022\")")
    parser.add_argument("--python", help="wheel: build only this CPython tag, for example cp312 (default: every tag in pyproject.toml)")
    parser.add_argument("--base", help="quickjs-performance, bench-ab: also build this commit and compare each case with it on this machine; bench-ab also takes head, which compares the build with itself")
    parser.add_argument("--calibrate", type=int, metavar="ROUNDS", help="bench-ab: compare ROUNDS times without reruns and report each ratio (needs --base)")
    args = parser.parse_args()
    atexit.register(write_timing_summary, args.profile)
    if args.jobs < 1:
        parser.error("--jobs must be positive")
    if args.quickjs and not args.program:
        parser.error("--quickjs requires --program")
    if any((args.shared, args.core_only, args.program, args.quickjs)) and args.profile != "install":
        parser.error("consumer switches apply only to install")
    if args.ccache and args.profile not in ("native-linux", "native-posix", "native-windows", "asan", "tsan", "install"):
        parser.error("--ccache applies only to native-linux, native-posix, native-windows, asan, tsan and install")
    if args.shard and args.profile not in ("asan", "native-linux"):
        parser.error("--shard applies only to asan and native-linux")
    if args.shard:
        try:
            if args.profile == "asan":
                parse_asan_shard(args.shard)
            else:
                parse_native_shard(args.shard)
        except ValueError as err:
            parser.error(str(err))
    if args.scope != "full" and args.profile not in ("native-linux", "native-posix", "native-windows"):
        parser.error("--scope applies only to native-linux, native-posix and native-windows")
    if args.smoke_only and args.profile != "native-windows":
        parser.error("--smoke-only applies only to native-windows")
    if args.smoke and args.profile != "wheel":
        parser.error("--smoke applies only to wheel")
    if args.arch and args.profile != "wheel" or args.release_tag and args.profile != "sdist":
        parser.error("--arch applies to wheel; --release-tag applies to sdist")
    if args.generator and args.profile != "native-windows":
        parser.error("--generator applies to native-windows")
    if args.base and args.profile not in ("quickjs-performance", "bench-ab"):
        parser.error("--base applies to quickjs-performance and bench-ab")
    if args.base == "head" and args.profile != "bench-ab":
        parser.error("--base head applies to bench-ab")
    if args.calibrate and (args.profile != "bench-ab" or not args.base):
        parser.error("--calibrate applies to bench-ab and needs --base")
    if args.python and (args.profile != "wheel" or not re.fullmatch(r"cp3\d{1,2}", args.python)):
        parser.error("--python applies to wheel and must look like cp312")
    args.work_dir = args.work_dir.resolve()
    if args.work_dir == ROOT or ROOT.is_relative_to(args.work_dir):
        parser.error("--work-dir must not be the source root or its ancestor")
    args.work_dir.mkdir(parents=True, exist_ok=False)
    if args.profile not in ("sdist", "wheel"):
        require_tools("cmake", "ctest")
    if args.profile.startswith("native-"):
        native(args)
    elif args.profile in ("asan", "tsan"):
        sanitizer(args)
    elif args.profile == "msvc-asan":
        msvc_asan(args)
    elif args.profile == "quickjs-performance":
        quickjs_performance(args)
    elif args.profile == "bench-ab":
        bench_ab(args)
    elif args.profile == "install":
        from check_install_consumer import check_install
        check_install(args)
    elif args.profile in ("sdist", "wheel"):
        packaging(args)
    else:
        simple_native(args)


if __name__ == "__main__":
    try:
        main()
    except (OSError, RuntimeError, subprocess.SubprocessError) as error:
        print(f"CI gate failed: {error}", file=sys.stderr)
        raise SystemExit(1)
