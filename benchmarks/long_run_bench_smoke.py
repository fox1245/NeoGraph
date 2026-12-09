#!/usr/bin/env python3
"""Smoke test of bench_program_long_run across all five scenarios and stores."""
import json
import os
import subprocess
import sys
import tempfile

STEPS = 20
SCENARIOS = ("commands", "context", "hooks", "catalog_fanout", "core_attempts")
TIMEOUT_S = 120


def run(exe, args):
    return subprocess.run([exe, *args], capture_output=True, text=True, timeout=TIMEOUT_S)


def result_lines(stdout, prefix):
    lines = []
    for line in stdout.splitlines():
        if line.startswith(prefix + " "):
            lines.append(json.loads(line[len(prefix) + 1:]))
    return lines


def check_run(exe, scenario, store, write_format, data_dir, threads=1, cleanup=1, steps=STEPS):
    args = [
        "--scenario", scenario,
        "--store", store,
        "--steps", str(steps),
        "--repetitions", "1",
        "--threads", str(threads),
        "--cleanup", str(cleanup),
    ]
    if store == "sqlite":
        args += ["--write-format", str(write_format), "--data-dir", data_dir]
    done = run(exe, args)
    name = f"{scenario}/{store}" + (f"/wf{write_format}" if store == "sqlite" else "") + f"/T{threads}"
    problems = []
    if done.returncode != 0:
        problems.append(f"exit code {done.returncode}")
    results = result_lines(done.stdout, "LONGRUN_RESULT")
    summaries = result_lines(done.stdout, "LONGRUN_SUMMARY")
    if len(results) != 1 or len(summaries) != 1:
        problems.append(f"{len(results)} result lines and {len(summaries)} summary lines")
    else:
        r, s = results[0], summaries[0]
        if r.get("check_ok") is not True:
            problems.append(f"check_ok {r.get('check_ok')!r}")
        if r.get("scenario") != scenario or r.get("store") != store or r.get("steps") != steps:
            problems.append("result does not name the requested run")
        if not isinstance(r.get("steps_per_sec"), (int, float)) or r["steps_per_sec"] <= 0:
            problems.append(f"steps_per_sec {r.get('steps_per_sec')!r}")
        if store == "sqlite" and (not isinstance(r.get("stored_bytes"), int) or r["stored_bytes"] <= 0):
            problems.append(f"stored_bytes {r.get('stored_bytes')!r}")
        if s.get("repetitions_ok") != 1:
            problems.append(f"repetitions_ok {s.get('repetitions_ok')!r}")
    if problems:
        print(f"FAIL {name}: {'; '.join(problems)}")
        print(done.stdout[-2000:])
        print(done.stderr[-2000:])
        return False
    print(f"ok   {name}")
    return True


def main():
    if len(sys.argv) != 3:
        print("usage: long_run_bench_smoke.py <bench_program_long_run> <scratch directory>")
        return 2
    exe, scratch = sys.argv[1], sys.argv[2]
    os.makedirs(scratch, exist_ok=True)
    ok = True
    with tempfile.TemporaryDirectory(dir=scratch) as data_dir:
        for scenario in SCENARIOS:
            ok = check_run(exe, scenario, "memory", 3, data_dir) and ok
            for wf in (2, 3):
                ok = check_run(exe, scenario, "sqlite", wf, data_dir) and ok
        ok = check_run(exe, "catalog_fanout", "memory", 3, data_dir, threads=2) and ok
        ok = check_run(exe, "core_attempts", "memory", 3, data_dir, threads=2) and ok

        with tempfile.TemporaryDirectory(dir=scratch) as dup_dir:
            first = run(exe, ["--scenario", "context", "--store", "sqlite", "--write-format", "3",
                              "--steps", str(STEPS), "--data-dir", dup_dir, "--cleanup", "0"])
            second = run(exe, ["--scenario", "context", "--store", "sqlite", "--write-format", "3",
                               "--steps", str(STEPS), "--data-dir", dup_dir, "--cleanup", "0"])
            if first.returncode != 0 or second.returncode != 2:
                print(f"FAIL repeated sqlite dir check (first={first.returncode}, second={second.returncode})")
                ok = False
            else:
                print("ok   repeated data directory is refused")

    bad = run(exe, ["--scenario", "invalid"])
    if bad.returncode != 2:
        print(f"FAIL unknown scenario was not refused (exit code {bad.returncode})")
        ok = False
    else:
        print("ok   unknown scenario is refused")
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
