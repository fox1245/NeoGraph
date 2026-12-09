#!/usr/bin/env python3
"""Smoke test for bench_refcas_r6_scale across pool, tree, parked cold-wake, and CLI guards."""
import json
import math
import os
import subprocess
import sys
import tempfile

TIMEOUT_S = 180


def run(exe, args):
    return subprocess.run([exe, *args], capture_output=True, text=True, timeout=TIMEOUT_S)


def parse_result(stdout):
    matches = [line for line in stdout.splitlines() if line.startswith("R6_RESULT ")]
    if len(matches) != 1:
        return None, f"expected 1 R6_RESULT line, got {len(matches)}"
    return json.loads(matches[0][len("R6_RESULT "):]), None


def common_mem_assertions(r):
    problems = []
    rss_peak = r.get("rss_peak_kb", 0)
    rss_runs = r.get("rss_after_runs_kb", 0)
    rss_trim = r.get("rss_after_trim_kb", 0)
    rss_td = r.get("rss_after_teardown_kb", 0)
    heap_runs = r.get("heap_after_runs_kb", 0)
    if rss_peak <= 0 or rss_runs <= 0:
        problems.append(f"invalid rss_peak={rss_peak} rss_runs={rss_runs}")
    if rss_peak < rss_runs:
        problems.append(f"rss_peak_kb ({rss_peak}) < rss_after_runs_kb ({rss_runs})")
    if rss_trim <= 0:
        problems.append(f"rss_after_trim_kb={rss_trim}")
    if rss_td <= 0:
        problems.append(f"rss_after_teardown_kb={rss_td}")
    if heap_runs <= 0:
        problems.append(f"heap_after_runs_kb={heap_runs}")
    if rss_runs + 1024 < rss_trim:
        problems.append(f"rss_after_runs_kb ({rss_runs}) unexpectedly below rss_after_trim_kb ({rss_trim})")
    return problems


def check_case(exe, name, args, assertions):
    done = run(exe, args)
    problems = []
    if done.returncode != 0:
        problems.append(f"exit code {done.returncode}")
    rec, parse_err = parse_result(done.stdout)
    if parse_err is not None:
        problems.append(parse_err)
    else:
        if rec.get("check_ok") is not True:
            problems.append(f"check_ok={rec.get('check_ok')!r} error={rec.get('error')!r}")
        for msg in common_mem_assertions(rec):
            problems.append(msg)
        for msg in assertions(rec):
            problems.append(msg)
    if problems:
        print(f"FAIL {name}: {'; '.join(problems)}")
        print(done.stdout[-2000:])
        print(done.stderr[-2000:])
        return False
    print(f"ok   {name}")
    return True


def check_refused(exe, name, args):
    bad = run(exe, args)
    if bad.returncode != 2:
        print(f"FAIL {name}: returned {bad.returncode} instead of 2")
        print(bad.stderr[-1000:])
        return False
    print(f"ok   {name}")
    return True


def main():
    if len(sys.argv) != 3:
        print("usage: refcas_r6_smoke.py <bench_refcas_r6_scale> <scratch directory>")
        return 2
    exe, scratch = sys.argv[1], sys.argv[2]
    os.makedirs(scratch, exist_ok=True)
    ok = True

    with tempfile.TemporaryDirectory(dir=scratch) as data_dir:
        ok = check_case(
            exe,
            "pool/memory/reprogram",
            [
                "--mode", "pool",
                "--store", "memory",
                "--runs", "20",
                "--distinct-programs", "4",
                "--history-steps", "2",
                "--reprogram-pct", "25",
                "--max-in-flight", "8",
                "--threads", "2",
            ],
            lambda r: [
                p for p in [
                    None if r.get("completed_runs") == 20 else f"completed={r.get('completed_runs')}",
                    None if r.get("reprogrammed_runs") == 5 else f"reprogrammed={r.get('reprogrammed_runs')}",
                    None if r.get("distinct_versions_admitted") == 9 else f"versions={r.get('distinct_versions_admitted')}",
                    None if r.get("reprogram_compile_p50_ms", 0) > 0 else "reprogram_compile_p50_ms<=0",
                    None if r.get("reprogram_replace_p50_ms", 0) > 0 else "reprogram_replace_p50_ms<=0",
                    None if r.get("peak_live_runs") == 8 else f"peak_live_runs={r.get('peak_live_runs')}",
                ] if p
            ],
        ) and ok

        ok = check_case(
            exe,
            "pool/sqlite/reprogram+ctx4k",
            [
                "--mode", "pool",
                "--store", "sqlite",
                "--program-store", "sqlite",
                "--write-format", "3",
                "--data-dir", data_dir,
                "--runs", "20",
                "--distinct-programs", "4",
                "--history-steps", "2",
                "--context-bytes", "4096",
                "--reprogram-pct", "25",
                "--max-in-flight", "8",
                "--threads", "2",
            ],
            lambda r: [
                p for p in [
                    None if r.get("completed_runs") == 20 else f"completed={r.get('completed_runs')}",
                    None if r.get("reprogrammed_runs") == 5 else f"reprogrammed={r.get('reprogrammed_runs')}",
                    None if r.get("distinct_versions_admitted") == 9 else f"versions={r.get('distinct_versions_admitted')}",
                    None if r.get("reprogram_compile_p50_ms", 0) > 0 else "reprogram_compile_p50_ms<=0",
                    None if r.get("reprogram_replace_p50_ms", 0) > 0 else "reprogram_replace_p50_ms<=0",
                    None if r.get("sqlite_total_bytes", 0) > 0 else "sqlite_total_bytes<=0",
                    None if r.get("sqlite_v3_rows", 0) > 0 else "sqlite_v3_rows<=0",
                    None if r.get("sqlite_total_rows", 0) >= r.get("sqlite_v3_rows", 0) > 0 else "sqlite_total_rows<v3",
                ] if p
            ],
        ) and ok

        ok = check_case(
            exe,
            "tree/memory/d2w3",
            [
                "--mode", "tree",
                "--store", "memory",
                "--depth", "2",
                "--width", "3",
                "--distinct-programs", "4",
                "--history-steps", "2",
                "--max-in-flight", "2",
                "--threads", "2",
            ],
            lambda r: [
                p for p in [
                    None if r.get("completed_runs") == 13 else f"completed={r.get('completed_runs')}",
                    None if r.get("distinct_versions_admitted") == 12 else f"versions={r.get('distinct_versions_admitted')}",
                    None if r.get("initial_versions_admitted") == 12 else f"init_v={r.get('initial_versions_admitted')}",
                    None if math.isclose(r.get("compile_per_version_ms", -1.0), r.get("compile_admit_ms", 0.0) / 12.0, rel_tol=1e-6, abs_tol=1e-6)
                    else f"compile_per_version_ms mismatch: {r.get('compile_per_version_ms')} vs {r.get('compile_admit_ms', 0.0) / 12.0}",
                    None if r.get("peak_live_runs") == 1 else f"peak_live_runs={r.get('peak_live_runs')}",
                ] if p
            ],
        ) and ok

        ok = check_case(
            exe,
            "tree/sqlite/d2w3",
            [
                "--mode", "tree",
                "--store", "sqlite",
                "--data-dir", data_dir,
                "--depth", "2",
                "--width", "3",
                "--distinct-programs", "4",
                "--history-steps", "2",
                "--max-in-flight", "2",
                "--threads", "2",
            ],
            lambda r: [
                p for p in [
                    None if r.get("completed_runs") == 13 else f"completed={r.get('completed_runs')}",
                    None if r.get("distinct_versions_admitted") == 12 else f"versions={r.get('distinct_versions_admitted')}",
                    None if math.isclose(r.get("compile_per_version_ms", -1.0), r.get("compile_admit_ms", 0.0) / 12.0, rel_tol=1e-6, abs_tol=1e-6)
                    else f"compile_per_version_ms mismatch",
                    None if r.get("sqlite_total_bytes", 0) > 0 else "sqlite_total_bytes<=0",
                    None if r.get("sqlite_v3_rows", 0) > 0 else "sqlite_v3_rows<=0",
                    None if r.get("sqlite_total_rows", 0) >= r.get("sqlite_v3_rows", 0) > 0 else "sqlite_total_rows<v3",
                ] if p
            ],
        ) and ok

        ok = check_case(
            exe,
            "parked/sqlite/cold-wake",
            [
                "--mode", "parked",
                "--store", "sqlite",
                "--program-store", "sqlite",
                "--data-dir", data_dir,
                "--runs", "12",
                "--wake-sample", "6",
                "--distinct-programs", "4",
                "--history-steps", "2",
                "--max-in-flight", "4",
                "--threads", "2",
            ],
            lambda r: [
                p for p in [
                    None if r.get("parked_runs") == 12 else f"parked={r.get('parked_runs')}",
                    None if r.get("woken_runs") == 6 else f"woken={r.get('woken_runs')}",
                    None if r.get("cold_wake_p50_ms", 0) > 0 else "cold_wake_p50_ms<=0",
                    None if r.get("rss_after_wake_kb", 0) > 0 else "rss_after_wake_kb<=0",
                    None if r.get("rss_after_wake_teardown_kb", 0) > 0 else "rss_after_wake_teardown_kb<=0",
                    None if r.get("sqlite_total_rows", 0) >= r.get("sqlite_v3_rows", 0) > 0 else "sqlite_total_rows<v3",
                ] if p
            ],
        ) and ok

        dup_args = [
            "--mode", "pool",
            "--store", "sqlite",
            "--program-store", "sqlite",
            "--data-dir", data_dir,
            "--runs", "4",
            "--distinct-programs", "2",
            "--history-steps", "1",
            "--max-in-flight", "2",
            "--threads", "1",
            "--cleanup", "0",
        ]
        ok = check_case(
            exe,
            "pool/sqlite/cleanup0-first",
            dup_args,
            lambda r: [None if r.get("completed_runs") == 4 else f"completed={r.get('completed_runs')}"] if r.get("completed_runs") != 4 else [],
        ) and ok
        ok = check_refused(exe, "duplicate --data-dir is refused", dup_args) and ok
        ok = check_refused(
            exe,
            "parked sqlite with memory program-store is refused",
            ["--mode", "parked", "--store", "sqlite", "--program-store", "memory", "--data-dir", data_dir],
        ) and ok

    ok = check_refused(exe, "invalid --mode is refused", ["--mode", "bogus"]) and ok
    ok = check_refused(exe, "tree with --reprogram-pct > 0 is refused", ["--mode", "tree", "--reprogram-pct", "10"]) and ok

    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
