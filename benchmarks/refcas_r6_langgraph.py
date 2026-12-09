#!/usr/bin/env python3
"""Matched async LangGraph benchmark companion for Track 7 [7.O-R6].

Supports:
  - pool mode: N heterogeneous multi-node graphs (2..4 nodes + conditional loop over S history steps)
  - parked mode: N heterogeneous graphs with interrupt_before=["deploy"] + cold reopen resume sample
  - stores: memory (InMemorySaver), sqlite (AsyncSqliteSaver), postgres (AsyncPostgresSaver)
"""
from __future__ import annotations

import argparse
import asyncio
import ctypes
import gc
import json
import math
import operator
import os
from pathlib import Path
import shutil
import sqlite3
import sys
import time
from typing import Annotated, Any, TypedDict


def read_memory_stats() -> dict[str, int]:
    rss_kb = 0
    peak_rss_kb = 0
    try:
        with open("/proc/self/status", "r", encoding="utf-8") as f:
            for line in f:
                if line.startswith("VmRSS:"):
                    rss_kb = int(line.split()[1])
                elif line.startswith("VmHWM:"):
                    peak_rss_kb = int(line.split()[1])
    except OSError:
        pass
    return {"rss_kb": rss_kb, "peak_rss_kb": peak_rss_kb}


def trim_allocator() -> None:
    gc.collect()
    try:
        ctypes.CDLL("libc.so.6").malloc_trim(0)
    except OSError:
        pass


def percentile_ms(samples: list[float], q: float) -> float:
    if not samples:
        return 0.0
    s = sorted(samples)
    idx = q * (len(s) - 1)
    lo = int(math.floor(idx))
    hi = int(math.ceil(idx))
    frac = idx - lo
    return s[lo] * (1.0 - frac) + s[hi] * frac


def quote_sqlite_ident(ident: str) -> str:
    return '"' + ident.replace('"', '""') + '"'


def make_context_payload(num_bytes: int) -> list[dict[str, str]]:
    if num_bytes <= 0:
        return []
    words = [
        "plan", "tool", "result", "file", "search", "answer", "step", "context",
        "model", "token", "budget", "child", "branch", "merge", "review", "patch",
        "test", "cache", "index", "query", "node", "graph", "state", "write",
    ]
    out = []
    x = 88172645463325252
    total = 0
    i = 0
    while total < num_bytes:
        chunks = []
        length = 0
        while length < 512:
            x = (x * 6364136223846793005 + 1442695040888963407) & ((1 << 64) - 1)
            w = words[(x >> 33) % len(words)]
            chunks.append(w)
            length += len(w) + 1
        out.append({"role": "assistant" if (i % 2) else "user", "content": " ".join(chunks)})
        total += 540
        i += 1
    return out


class R6State(TypedDict):
    path: str
    step: int
    target_steps: int
    ctx: list[dict[str, str]]
    value: str
    history: Annotated[list[str], operator.add]


def build_graphs(
    distinct_programs: int,
    history_steps: int,
    parked_mode: bool,
    checkpointer: Any,
) -> list[Any]:
    from langgraph.graph import END, START, StateGraph

    _ = history_steps
    graphs = []
    for tpl in range(distinct_programs):
        g = StateGraph(R6State)
        if parked_mode:
            def make_draft(t: int):
                async def draft(state: R6State) -> dict[str, Any]:
                    p = state["path"]
                    s = state["step"]
                    return {
                        "value": f"draft:{p}",
                        "history": [f"{p}#draft_t{t}:{s}"],
                        "step": s + 1,
                    }
                return draft

            def make_deploy(t: int):
                async def deploy(state: R6State) -> dict[str, Any]:
                    p = state["path"]
                    return {
                        "value": f"ok:{p}",
                        "history": [f"{p}#deploy_t{t}"],
                    }
                return deploy

            g.add_node("draft", make_draft(tpl))
            g.add_node("deploy", make_deploy(tpl))
            g.add_edge(START, "draft")
            g.add_edge("draft", "deploy")
            g.add_edge("deploy", END)
            graphs.append(g.compile(checkpointer=checkpointer, interrupt_before=["deploy"]))
        else:
            chain_len = 2 + (tpl % 3)
            names = [f"n{k}_t{tpl}" for k in range(chain_len)]

            for k, node_name in enumerate(names):
                is_last = (k == chain_len - 1)

                def make_node(t: int, nm: str, bump: bool):
                    _ = t

                    async def fn(state: R6State) -> dict[str, Any]:
                        p = state["path"]
                        s = state["step"]
                        upd: dict[str, Any] = {
                            "value": f"ok:{p}",
                            "history": [f"{p}#{nm}:{s}"],
                        }
                        if bump:
                            upd["step"] = s + 1
                        return upd
                    return fn

                g.add_node(node_name, make_node(tpl, node_name, is_last))

            g.add_edge(START, names[0])
            for k in range(chain_len - 1):
                g.add_edge(names[k], names[k + 1])

            def route_step(state: R6State) -> str:
                return "loop" if state["step"] < state["target_steps"] else "done"

            g.add_conditional_edges(
                names[-1],
                route_step,
                {"loop": names[0], "done": END},
            )
            graphs.append(g.compile(checkpointer=checkpointer))
    return graphs


def verify_postgres_schema_empty(pg_url: str) -> None:
    import psycopg
    try:
        with psycopg.connect(pg_url) as conn:
            row = conn.execute(
                "SELECT COUNT(*)::bigint FROM pg_tables WHERE schemaname = 'public';"
            ).fetchone()
    except Exception as exc:
        raise SystemExit(f"refused: PostgreSQL schema check failed: {exc}") from exc
    existing = int(row[0]) if row else 0
    if existing > 0:
        raise SystemExit(
            f"refused: PostgreSQL public schema is not empty before run ({existing} tables exist)"
        )


async def open_checkpointer(store: str, data_dir: Path | None, pg_url: str | None, threads: int):
    if store == "memory":
        from langgraph.checkpoint.memory import InMemorySaver
        return InMemorySaver(), None, None
    if store == "sqlite":
        import aiosqlite
        from langgraph.checkpoint.sqlite.aio import AsyncSqliteSaver
        assert data_dir is not None
        db_path = data_dir / "lg_r6.db"
        conn = await aiosqlite.connect(str(db_path), timeout=60.0)
        try:
            await conn.execute("PRAGMA journal_mode=WAL;")
            await conn.execute("PRAGMA synchronous=FULL;")
            await conn.commit()
            saver = AsyncSqliteSaver(conn)
            await saver.setup()
            return saver, conn, db_path
        except Exception:
            await conn.close()
            raise
    if store == "postgres":
        from langgraph.checkpoint.postgres.aio import AsyncPostgresSaver
        from psycopg_pool import AsyncConnectionPool
        assert pg_url is not None
        pool = AsyncConnectionPool(
            conninfo=pg_url,
            min_size=max(2, threads),
            max_size=max(4, threads * 2),
            open=False,
            kwargs={"autocommit": True, "prepare_threshold": 0},
        )
        await pool.open()
        try:
            saver = AsyncPostgresSaver(pool)
            await saver.setup()
            return saver, pool, None
        except Exception:
            await pool.close()
            raise
    raise ValueError(f"unsupported store: {store}")


async def close_backend(store: str, handle: Any) -> None:
    if handle is None:
        return
    if store in ("sqlite", "postgres"):
        await handle.close()


def collect_storage(store: str, db_path: Path | None, pg_url: str | None) -> tuple[int, int]:
    if store == "sqlite" and db_path is not None:
        total_bytes = 0
        for suffix in ("", "-wal", "-shm"):
            p = Path(str(db_path) + suffix)
            if p.exists():
                total_bytes += p.stat().st_size
        rows = 0
        ro = sqlite3.connect(f"file:{db_path}?mode=ro", uri=True)
        try:
            cur = ro.execute(
                "SELECT name FROM sqlite_master WHERE type='table' AND name NOT LIKE 'sqlite_%';"
            )
            for (tname,) in cur.fetchall():
                rows += ro.execute(f"SELECT COUNT(*) FROM {quote_sqlite_ident(tname)};").fetchone()[0]
        finally:
            ro.close()
        return total_bytes, int(rows)
    if store == "postgres" and pg_url is not None:
        import psycopg
        from psycopg import sql
        total_bytes = 0
        rows = 0
        with psycopg.connect(pg_url) as conn:
            total_bytes = conn.execute(
                "SELECT coalesce(SUM(pg_total_relation_size(c.oid)), 0)::bigint "
                "FROM pg_class c JOIN pg_namespace n ON n.oid = c.relnamespace "
                "WHERE n.nspname = 'public' AND c.relkind IN ('r', 'p');"
            ).fetchone()[0]
            tbls = conn.execute(
                "SELECT tablename FROM pg_tables WHERE schemaname = 'public';"
            ).fetchall()
            for (tname,) in tbls:
                q = sql.SQL("SELECT COUNT(*)::bigint FROM {}.{};").format(
                    sql.Identifier("public"),
                    sql.Identifier(tname),
                )
                rows += conn.execute(q).fetchone()[0]
        return int(total_bytes), int(rows)
    return 0, 0


async def run_benchmark(args: argparse.Namespace) -> dict[str, Any]:
    mem_start = read_memory_stats()

    pg_url = os.environ.get(args.postgres_url_env) if args.store == "postgres" else None
    if args.store == "postgres":
        if not pg_url:
            raise SystemExit(f"refused: environment variable {args.postgres_url_env} is not set")
        verify_postgres_schema_empty(pg_url)

    data_dir: Path | None = None
    if args.store == "sqlite":
        if not args.data_dir:
            raise SystemExit("refused: --store sqlite requires --data-dir")
        parent = Path(args.data_dir)
        parent.mkdir(parents=True, exist_ok=True)
        leaf = (
            f"lg-{args.mode}-n{args.runs}-k{args.max_in_flight}-t{args.threads}"
            f"-m{args.distinct_programs}-s{args.history_steps}-ctx{args.context_bytes}"
        )
        data_dir = parent / leaf
        if data_dir.exists():
            raise SystemExit(f"refused: data dir already exists: {data_dir}")
        data_dir.mkdir()

    backend_handle: Any = None
    wake_handle: Any = None
    try:
        t_c0 = time.perf_counter_ns()
        saver, backend_handle, db_path = await open_checkpointer(args.store, data_dir, pg_url, args.threads)
        graphs = build_graphs(args.distinct_programs, args.history_steps, args.mode == "parked", saver)
        t_c1 = time.perf_counter_ns()
        compile_ms = (t_c1 - t_c0) / 1e6
        mem_after_compile = read_memory_stats()

        shared_ctx = make_context_payload(args.context_bytes)
        sample_indices: list[int] = []
        if args.mode == "parked" and args.wake_sample > 0:
            count = min(args.wake_sample, args.runs)
            stride = max(1, args.runs // count)
            for idx in range(0, args.runs, stride):
                if len(sample_indices) < count:
                    sample_indices.append(idx)
        sample_set = set(sample_indices)
        sampled_records: dict[int, tuple[str, int, str]] = {}

        next_idx = 0
        live_count = 0
        peak_live = 0
        completed_runs = 0
        parked_runs = 0
        errors: list[str] = []

        async def worker() -> None:
            nonlocal next_idx, live_count, peak_live, completed_runs, parked_runs
            while True:
                idx = next_idx
                if idx >= args.runs:
                    return
                next_idx += 1

                tpl = idx % args.distinct_programs
                thread_id = f"lg-r{idx}"
                path = f"p{idx}"
                cfg = {"configurable": {"thread_id": thread_id}}
                init_state = {
                    "path": path,
                    "step": 0,
                    "target_steps": args.history_steps,
                    "ctx": shared_ctx,
                    "value": "",
                    "history": [],
                }
                live_count += 1
                if live_count > peak_live:
                    peak_live = live_count
                try:
                    res = await graphs[tpl].ainvoke(init_state, config=cfg)
                    if args.mode == "parked":
                        if res.get("value") != f"draft:{path}":
                            raise AssertionError(f"unexpected parked value {res!r}")
                        parked_runs += 1
                        if idx in sample_set:
                            sampled_records[idx] = (thread_id, tpl, path)
                    else:
                        if res.get("value") != f"ok:{path}" or res.get("step") != args.history_steps:
                            raise AssertionError(f"unexpected result {res!r}")
                        completed_runs += 1
                except Exception as exc:
                    if len(errors) < 5:
                        errors.append(f"idx={idx}: {exc}")
                finally:
                    live_count -= 1

        max_inflight = args.runs if args.max_in_flight == 0 else max(1, min(args.max_in_flight, args.runs))
        t_r0 = time.perf_counter_ns()
        await asyncio.gather(*(asyncio.create_task(worker()) for _ in range(max_inflight)))
        t_r1 = time.perf_counter_ns()
        run_wall_ms = (t_r1 - t_r0) / 1e6

        mem_after_runs = read_memory_stats()
        trim_allocator()
        mem_after_trim = read_memory_stats()
        stored_bytes, stored_rows = collect_storage(args.store, db_path, pg_url)

        # Teardown runtime/checkpointer state before post-teardown RSS and cold reopen.
        del graphs
        del saver
        await close_backend(args.store, backend_handle)
        backend_handle = None
        trim_allocator()
        mem_after_teardown = read_memory_stats()

        woken_runs = 0
        wake_lat_ms: list[float] = []
        wake_total_ms = 0.0
        mem_after_wake = {"rss_kb": 0, "peak_rss_kb": 0}
        mem_after_wake_teardown = {"rss_kb": 0, "peak_rss_kb": 0}
        if args.mode == "parked" and args.wake_sample > 0 and args.store != "memory" and not errors:
            wake_saver, wake_handle, _ = await open_checkpointer(args.store, data_dir, pg_url, args.threads)
            wake_graphs = build_graphs(args.distinct_programs, args.history_steps, True, wake_saver)
            tw0 = time.perf_counter_ns()
            for idx in sample_indices:
                tid, tpl, expected_path = sampled_records[idx]
                try:
                    w0 = time.perf_counter_ns()
                    res = await wake_graphs[tpl].ainvoke(None, config={"configurable": {"thread_id": tid}})
                    w1 = time.perf_counter_ns()
                    if res.get("value") != f"ok:{expected_path}":
                        if len(errors) < 5:
                            errors.append(f"cold wake mismatch {tid}: {res!r}")
                    else:
                        woken_runs += 1
                        wake_lat_ms.append((w1 - w0) / 1e6)
                except Exception as exc:
                    if len(errors) < 5:
                        errors.append(f"cold wake exception {tid}: {exc}")
            tw1 = time.perf_counter_ns()
            wake_total_ms = (tw1 - tw0) / 1e6
            mem_after_wake = read_memory_stats()
            del wake_graphs
            del wake_saver
            await close_backend(args.store, wake_handle)
            wake_handle = None
            trim_allocator()
            mem_after_wake_teardown = read_memory_stats()

        peak_rss_kb = max(
            m["peak_rss_kb"]
            for m in (
                mem_start,
                mem_after_compile,
                mem_after_runs,
                mem_after_trim,
                mem_after_teardown,
                mem_after_wake,
                mem_after_wake_teardown,
            )
        )
        denom = max(1, parked_runs if args.mode == "parked" else completed_runs)
        check_ok = (len(errors) == 0) and (
            (parked_runs == args.runs and (args.store == "memory" or args.wake_sample == 0 or woken_runs == len(sample_indices)))
            if args.mode == "parked"
            else (completed_runs == args.runs)
        )
        return {
            "check_ok": check_ok,
            "error": errors[0] if errors else "",
            "framework": "langgraph",
            "mode": args.mode,
            "store": args.store,
            "runs": args.runs,
            "max_in_flight": args.max_in_flight,
            "threads": args.threads,
            "distinct_programs": args.distinct_programs,
            "history_steps": args.history_steps,
            "context_bytes": args.context_bytes,
            "wake_sample": args.wake_sample,
            "completed_runs": completed_runs,
            "parked_runs": parked_runs,
            "woken_runs": woken_runs,
            "peak_live_runs": peak_live,
            "compile_admit_ms": compile_ms,
            "run_wall_ms": run_wall_ms,
            "ms_per_run": run_wall_ms / denom,
            "runs_per_sec": (1000.0 * denom / run_wall_ms) if run_wall_ms > 0 else 0.0,
            "cold_wake_p50_ms": percentile_ms(wake_lat_ms, 0.50),
            "cold_wake_p95_ms": percentile_ms(wake_lat_ms, 0.95),
            "cold_wake_p99_ms": percentile_ms(wake_lat_ms, 0.99),
            "cold_wake_total_ms": wake_total_ms,
            "rss_start_kb": mem_start["rss_kb"],
            "rss_after_compile_kb": mem_after_compile["rss_kb"],
            "rss_peak_kb": peak_rss_kb,
            "rss_after_runs_kb": mem_after_runs["rss_kb"],
            "rss_after_trim_kb": mem_after_trim["rss_kb"],
            "rss_after_teardown_kb": mem_after_teardown["rss_kb"],
            "rss_after_wake_kb": mem_after_wake["rss_kb"],
            "rss_after_wake_teardown_kb": mem_after_wake_teardown["rss_kb"],
            "stored_bytes": stored_bytes,
            "stored_rows": stored_rows,
        }
    finally:
        await close_backend(args.store, wake_handle)
        await close_backend(args.store, backend_handle)
        if args.cleanup and data_dir is not None and data_dir.exists():
            shutil.rmtree(data_dir, ignore_errors=True)


def parse_args() -> argparse.Namespace:
    p = argparse.ArgumentParser(description="Async LangGraph benchmark for Track 7 [7.O-R6]")
    p.add_argument("--mode", choices=["pool", "parked"], default="pool")
    p.add_argument("--store", choices=["memory", "sqlite", "postgres"], default="memory")
    p.add_argument("--runs", type=int, default=100)
    p.add_argument("--max-in-flight", type=int, default=64)
    p.add_argument("--threads", type=int, default=4)
    p.add_argument("--distinct-programs", type=int, default=16)
    p.add_argument("--history-steps", type=int, default=4)
    p.add_argument("--context-bytes", type=int, default=0)
    p.add_argument("--wake-sample", type=int, default=50)
    p.add_argument("--data-dir", default="")
    p.add_argument("--postgres-url-env", default="NEOGRAPH_R6_POSTGRES_URL")
    p.add_argument("--cleanup", type=int, default=1)
    args = p.parse_args()
    if args.runs < 1:
        raise SystemExit("refused: --runs must be >= 1")
    if args.max_in_flight < 0:
        raise SystemExit("refused: --max-in-flight must be >= 0")
    if args.threads < 1:
        raise SystemExit("refused: --threads must be >= 1")
    if args.distinct_programs < 1:
        raise SystemExit("refused: --distinct-programs must be >= 1")
    if args.history_steps < 1:
        raise SystemExit("refused: --history-steps must be >= 1")
    if args.context_bytes < 0:
        raise SystemExit("refused: --context-bytes must be >= 0")
    if args.wake_sample < 0:
        raise SystemExit("refused: --wake-sample must be >= 0")
    if args.cleanup not in (0, 1):
        raise SystemExit("refused: --cleanup must be 0 or 1")
    return args


def main() -> int:
    try:
        args = parse_args()
        out = asyncio.run(run_benchmark(args))
    except SystemExit as exc:
        if isinstance(exc.code, int):
            return exc.code
        sys.stderr.write(f"{exc.code}\n")
        return 2
    print("R6_LG_RESULT " + json.dumps(out))
    return 0 if out["check_ok"] else 1


if __name__ == "__main__":
    sys.exit(main())
