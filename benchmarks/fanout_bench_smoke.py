#!/usr/bin/env python3
"""Smoke test of bench_program_fanout: one run per form, store and write format with F = 4.

It checks the benchmark's own result check and its exit code, never a time. The SQLite data directory is a new
directory under the scratch path that this script creates and removes.
"""
import json
import os
import subprocess
import sys
import tempfile

FANOUT = 4
FORMS = ("full", "matched")
STORES = ("memory", "sqlite")
WRITE_FORMATS = (2, 3)
TIMEOUT_S = 120
CORE_QUEUE_MEMBERS = 8  # --core-commit-queue of the run that names its caps (another number than the store's default)


def run(exe, args):
    return subprocess.run([exe, *args], capture_output=True, text=True, timeout=TIMEOUT_S)


def result_lines(stdout, prefix):
    lines = []
    for line in stdout.splitlines():
        if line.startswith(prefix + " "):
            lines.append(json.loads(line[len(prefix) + 1:]))
    return lines


PROGRAM_QUEUE_MEMBERS = 64  # --program-commit-queue of the queued run


def check_run(exe, form, store, write_format, data_dir, core_queue=None, program_queue=0,
              program_store="memory", payload_bytes=0):
    args = ["--form", form, "--store", store, "--program-store", program_store,
            "--fanout", str(FANOUT), "--repetitions", "1",
            "--write-format", str(write_format), "--threads", "2"]
    if store == "sqlite" or program_store == "sqlite":
        args += ["--data-dir", data_dir]
    if payload_bytes:
        args += ["--payload-bytes", str(payload_bytes)]
    if core_queue is not None:
        args += ["--core-commit-queue", str(core_queue)]
    if program_queue:
        args += ["--program-commit-queue", str(program_queue)]
    done = run(exe, args)
    name = (f"{form}/{store}/ps={program_store}/format {write_format}" +
            (f"/payload {payload_bytes}" if payload_bytes else "") +
            (f"/core commit queue {core_queue}" if core_queue is not None else "") +
            (f"/program commit queue {program_queue}" if program_queue else ""))
    problems = []
    if done.returncode != 0:
        problems.append(f"exit code {done.returncode}")
    results = result_lines(done.stdout, "DEPTH_RESULT")
    summaries = result_lines(done.stdout, "DEPTH_SUMMARY")
    if len(results) != 1 or len(summaries) != 1:
        problems.append(f"{len(results)} result lines and {len(summaries)} summary lines")
    else:
        r, s = results[0], summaries[0]
        if r.get("outcome") != "completed":
            problems.append(f"outcome {r.get('outcome')!r}")
        if r.get("check_ok") is not True:
            problems.append(f"check_ok {r.get('check_ok')!r}")
        if (r.get("fanout") != FANOUT or r.get("form") != form or r.get("store") != store or
                r.get("program_store") != program_store or s.get("program_store") != program_store):
            problems.append("the line does not name the requested run")
        # The Core store's queue: the store's own default unless the run names one, off for 0, and not a setting of
        # the in-memory store.
        queue = r.get("core_commit_queue")
        if store != "sqlite":
            if queue != "n/a":
                problems.append(f"core_commit_queue {queue!r}")
        elif core_queue == 0:
            if queue != "off":
                problems.append(f"core_commit_queue {queue!r}")
        elif not isinstance(queue, dict) or queue.get("store_default") is not (core_queue is None):
            problems.append(f"core_commit_queue {queue!r}")
        elif core_queue is not None and queue.get("max_batch_members") != core_queue:
            problems.append(f"core_commit_queue {queue!r}")
        elif not isinstance(queue.get("max_batch_members"), int) or queue["max_batch_members"] < 1:
            problems.append(f"core_commit_queue {queue!r}")
        if s.get("repetitions_ok") != 1:
            problems.append(f"repetitions_ok {s.get('repetitions_ok')!r}")
        if form == "full":
            if r.get("children_completed") != FANOUT or r.get("runs") != FANOUT + 1:
                problems.append(f"children_completed {r.get('children_completed')!r}, runs {r.get('runs')!r}")
        if store == "sqlite" or program_store == "sqlite":
            if not isinstance(r.get("stored_bytes"), int) or r["stored_bytes"] <= 0:
                problems.append(f"stored_bytes {r.get('stored_bytes')!r}")
        if program_store == "sqlite":
            if not isinstance(r.get("program_store_bytes"), int) or r["program_store_bytes"] <= 0:
                problems.append(f"program_store_bytes {r.get('program_store_bytes')!r}")
        queue = r.get("program_commit_queue")
        if program_queue and (not isinstance(queue, dict) or queue.get("max_batch_members") != program_queue):
            problems.append(f"program_commit_queue {queue!r}")
        if program_queue and not isinstance(r.get("program_commit_queue_batches"), dict):
            problems.append(f"program_commit_queue_batches {r.get('program_commit_queue_batches')!r}")
        if not program_queue and queue != "absent":
            problems.append(f"program_commit_queue {queue!r}")
    if problems:
        print(f"FAIL {name}: {'; '.join(problems)}")
        print(done.stdout[-2000:])
        print(done.stderr[-2000:])
        return False
    print(f"ok   {name}")
    return True


def main():
    if len(sys.argv) != 3:
        print("usage: fanout_bench_smoke.py <bench_program_fanout> <scratch directory>")
        return 2
    exe, scratch = sys.argv[1], sys.argv[2]
    os.makedirs(scratch, exist_ok=True)
    ok = True
    with tempfile.TemporaryDirectory(dir=scratch) as data_dir:
        for form in FORMS:
            for store in STORES:
                for write_format in WRITE_FORMATS:
                    ok = check_run(exe, form, store, write_format, data_dir) and ok
        # The matched form once more with caps named for the SQLite Core checkpoint store's commit queue, and once
        # with the queue off.
        ok = check_run(exe, "matched", "sqlite", 3, data_dir, core_queue=CORE_QUEUE_MEMBERS) and ok
        ok = check_run(exe, "matched", "sqlite", 3, data_dir, core_queue=0) and ok
        # The full form once more with the SQLite Program store's commit queue on.
        ok = check_run(exe, "full", "sqlite", 3, data_dir, program_queue=PROGRAM_QUEUE_MEMBERS) and ok
        # The full form with both stores' commit queues on.
        ok = check_run(exe, "full", "sqlite", 3, data_dir, core_queue=CORE_QUEUE_MEMBERS,
                       program_queue=PROGRAM_QUEUE_MEMBERS) and ok
        # Store-backed Program catalog/store combinations and payload transport ([8.O-T2]).
        ok = check_run(exe, "full", "memory", 3, data_dir, program_store="sqlite") and ok
        ok = check_run(exe, "full", "sqlite", 3, data_dir, program_store="sqlite", payload_bytes=1024) and ok
        ok = check_run(exe, "matched", "sqlite", 3, data_dir, program_store="sqlite") and ok
        # A second run into the same data directory would reuse a store: it must be refused (exit code 2).
        again = run(exe, ["--form", "matched", "--store", "sqlite", "--fanout", str(FANOUT),
                          "--write-format", "3", "--data-dir", data_dir])
        if again.returncode != 2:
            print(f"FAIL a repeated data directory was not refused (exit code {again.returncode})")
            ok = False
        else:
            print("ok   a repeated data directory is refused")
    refused = run(exe, ["--form", "sideways", "--fanout", str(FANOUT)])
    if refused.returncode != 2:
        print(f"FAIL an unknown form was not refused (exit code {refused.returncode})")
        ok = False
    else:
        print("ok   an unknown form is refused")
    refused_ps = run(exe, ["--form", "matched", "--fanout", str(FANOUT), "--program-store", "sideways"])
    if refused_ps.returncode != 2:
        print(f"FAIL an unknown program-store was not refused (exit code {refused_ps.returncode})")
        ok = False
    else:
        print("ok   an unknown program-store is refused")
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
