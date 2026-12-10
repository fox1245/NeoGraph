"""Tests for SQLiteHookJournal, SQLiteToolEffectBroker, ToolEffectGrantIdentity, and GraphEngine entry points."""

from __future__ import annotations

import asyncio
import gc
import json
import uuid

import pytest
import neograph_engine as ng

pytestmark = pytest.mark.skipif(
    not getattr(ng, "_HAVE_SQLITE", False),
    reason="neograph_engine was built without SQLite support",
)


class _RecordingWriteTool(ng.Tool):
    def __init__(self, log_path):
        super().__init__()
        self._log_path = log_path

    def get_name(self) -> str:
        return "record_effect"

    def get_definition(self) -> ng.ChatTool:
        return ng.ChatTool(
            name="record_effect",
            description="Record one external effect.",
            parameters={
                "type": "object",
                "properties": {"tag": {"type": "string"}},
                "required": ["tag"],
            },
        )

    def execute(self, arguments) -> str:
        with open(self._log_path, "a", encoding="utf-8") as fh:
            fh.write(json.dumps(arguments, sort_keys=True) + "\n")
        return f"recorded:{arguments.get('tag', '')}"


class _SlottedTool:
    __slots__ = ()

    def get_name(self) -> str:
        return "slotted_tool"

    def get_definition(self) -> ng.ChatTool:
        return ng.ChatTool(name="slotted_tool", description="slotted", parameters={"type": "object"})

    def execute(self, arguments) -> str:
        return "ok"


class _DispatchSetupNode(ng.GraphNode):
    def __init__(self, name: str):
        super().__init__()
        self._name = name

    def get_name(self) -> str:
        return self._name

    def run(self, input):
        tag = input.state.get("tag") or "default"
        if input.state.get("ask_first") and input.ctx.resume_value is None:
            raise ng.NodeInterrupt({"ask": tag}, reason="confirm tool batch")
        return [ng.ChannelWrite("messages", [{
            "role": "assistant",
            "content": "",
            "tool_calls": [{
                "id": f"tc-{tag}",
                "name": "record_effect",
                "arguments": json.dumps({"tag": tag}),
            }],
        }])]


class _WriteNode(ng.GraphNode):
    def __init__(self, name: str):
        super().__init__()
        self._name = name

    def get_name(self) -> str:
        return self._name

    def run(self, _input):
        return [ng.ChannelWrite("value", "ok")]


def _compile_tool_graph(tool, tmp_path, *, checkpoint_db_name="checkpoints.sqlite3"):
    ng.NodeFactory.register_type(
        "broker_setup_node",
        lambda name, _cfg, _ctx: _DispatchSetupNode(name),
    )
    definition = {
        "name": "tool-effect-graph",
        "channels": {
            "messages": {"reducer": "append"},
            "tag": {"reducer": "overwrite", "initial": "alpha"},
            "ask_first": {"reducer": "overwrite", "initial": False},
        },
        "nodes": {
            "setup": {"type": "broker_setup_node"},
            "tools": {"type": "tool_dispatch"},
        },
        "edges": [
            {"from": ng.START_NODE, "to": "setup"},
            {"from": "setup", "to": "tools"},
            {"from": "tools", "to": ng.END_NODE},
        ],
    }
    store = ng.SqliteCheckpointStore(str(tmp_path / checkpoint_db_name))
    engine = ng.GraphEngine.compile(definition, ng.NodeContext(tools=[tool]), store=store)
    return engine, store


def test_sqlite_hook_journal_persists_across_reopen(tmp_path):
    ng.NodeFactory.register_type(
        "sqlite_hook_write",
        lambda name, _cfg, _ctx: _WriteNode(name),
    )
    definition = {
        "name": "sqlite-hook-graph",
        "channels": {"value": {"reducer": "overwrite"}},
        "nodes": {"work": {"type": "sqlite_hook_write"}},
        "edges": [
            {"from": ng.START_NODE, "to": "work"},
            {"from": "work", "to": ng.END_NODE},
        ],
    }
    data = ng.HookDefinitionData()
    data.phase = ng.HookPhase.CheckpointPublished
    data.target_id = "audit_sink"
    data.delivery = ng.HookDelivery.BlockingMandatory
    data.failure_mode = ng.HookFailureMode.FailClosed
    data.idempotency = ng.HookIdempotency.Idempotent
    data.effect = ng.ToolEffectClass.ReadOnly
    mapper = ng.HookInputMapper()
    mapper.kind = ng.HookInputMapperKind.Template
    mapper.value_template = {"kind": "cp"}
    data.input_mapper = mapper
    hook_def = ng.HookDefinition.create(data)

    db_path = str(tmp_path / "hooks.sqlite3")
    journal = ng.SQLiteHookJournal(db_path)
    seen = []
    runtime = ng.create_hook_runtime(
        [hook_def],
        {"audit_sink": lambda args, etype, _edata: seen.append((args, etype))},
        journal=journal,
    )
    engine = ng.GraphEngine.compile(definition, ng.NodeContext(), store=ng.InMemoryCheckpointStore())
    engine.set_hook_runtime(runtime)
    meta = ng.RunMetadata(run_id="hook-run-1", owner_scope="tenant:hooks")
    res = engine.run(ng.RunConfig(thread_id="hook-run-1"), meta)
    assert res.output["channels"]["value"]["value"] == "ok"
    assert seen
    assert journal.pending() == []
    assert journal.reconciliation_required() == []

    # Trigger fail-closed failure and confirm persistent journal state survives reopen.
    fail_journal = ng.SQLiteHookJournal(str(tmp_path / "hooks-fail.sqlite3"))
    fail_rt = ng.create_hook_runtime(
        [hook_def],
        {"audit_sink": lambda *_args: (_ for _ in ()).throw(RuntimeError("sink offline"))},
        journal=fail_journal,
    )
    engine2 = ng.GraphEngine.compile(definition, ng.NodeContext(), store=ng.InMemoryCheckpointStore())
    engine2.set_hook_runtime(fail_rt)
    with pytest.raises(ng.HookBoundaryBlocked) as raised:
        engine2.run(
            ng.RunConfig(thread_id="hook-fail-1"),
            ng.RunMetadata(run_id="hook-fail-1", owner_scope="tenant:hooks"),
        )
    reopened = ng.SQLiteHookJournal(str(tmp_path / "hooks-fail.sqlite3"))
    entry = reopened.get(raised.value.invocation_id)
    assert entry is not None
    assert entry.target_id == "audit_sink"
    assert entry.state in (ng.HookExecutionState.Failed, ng.HookExecutionState.ReconciliationRequired)


def test_sqlite_tool_effect_broker_order_agnostic_identity_and_single_execution(tmp_path):
    ledger = tmp_path / "effects.jsonl"
    broker_db = str(tmp_path / "broker.sqlite3")
    tool = _RecordingWriteTool(ledger)

    # Order A: compile engine BEFORE creating broker.
    engine, _store = _compile_tool_graph(tool, tmp_path)
    broker = ng.SQLiteToolEffectBroker(broker_db, {tool: "exec/record-effect/v1"})

    grant1 = ng.ToolEffectGrantIdentity(
        operation_id="op-sync",
        grant_id="grant-1",
        attempt=1,
    )
    meta = ng.RunMetadata(run_id="run-sync-1", owner_scope="tenant:tools")
    cfg = ng.RunConfig(thread_id="thread-sync-1", input={"tag": "once"})

    r1 = engine.run(cfg, meta, tool_effect_broker=broker, tool_effect_grant=grant1)
    msgs1 = [m for m in r1.output["channels"]["messages"]["value"] if m.get("role") == "tool"]
    assert len(msgs1) == 1
    assert msgs1[0].get("tool_status") == "succeeded"
    assert msgs1[0].get("content") == "recorded:once"
    assert ledger.read_text(encoding="utf-8").splitlines() == ['{"tag": "once"}']

    # Second run replaying the same thread_id / task slot under advancing attempt must NOT re-execute.
    grant2 = ng.ToolEffectGrantIdentity(
        operation_id="op-sync",
        grant_id="grant-1",
        attempt=2,
    )
    events = []
    r2 = engine.run_stream(
        cfg,
        lambda ev: events.append(ev),
        meta,
        tool_effect_broker=broker,
        tool_effect_grant=grant2,
    )
    msgs2 = [m for m in r2.output["channels"]["messages"]["value"] if m.get("role") == "tool"]
    assert len(msgs2) == 1
    assert msgs2[0].get("content") == "recorded:once"
    assert len(ledger.read_text(encoding="utf-8").splitlines()) == 1
    assert events

    # Missing grant must fail closed.
    cfg_bad = ng.RunConfig(thread_id="thread-no-grant", input={"tag": "bad"})
    bad = engine.run(
        cfg_bad,
        ng.RunMetadata(run_id="run-no-grant", owner_scope="tenant:tools"),
        tool_effect_broker=broker,
    )
    bad_msgs = [m for m in bad.output["channels"]["messages"]["value"] if m.get("role") == "tool"]
    assert bad_msgs[0].get("tool_status") == "rejected"
    assert len(ledger.read_text(encoding="utf-8").splitlines()) == 1

    # Unbound foreign tool must fail closed.
    foreign = _RecordingWriteTool(ledger)
    engine_foreign, _ = _compile_tool_graph(foreign, tmp_path, checkpoint_db_name="foreign.sqlite3")
    rej = engine_foreign.run(
        ng.RunConfig(thread_id="thread-foreign", input={"tag": "foreign"}),
        ng.RunMetadata(run_id="run-foreign", owner_scope="tenant:tools"),
        tool_effect_broker=broker,
        tool_effect_grant=ng.ToolEffectGrantIdentity(operation_id="op", grant_id="g"),
    )
    rej_msgs = [m for m in rej.output["channels"]["messages"]["value"] if m.get("role") == "tool"]
    assert rej_msgs[0].get("tool_status") == "rejected"
    assert len(ledger.read_text(encoding="utf-8").splitlines()) == 1


def test_sqlite_tool_effect_broker_resume_and_async_entrypoints(tmp_path):
    ledger = tmp_path / "async_effects.jsonl"
    broker_db = str(tmp_path / "async_broker.sqlite3")
    tool = _RecordingWriteTool(ledger)

    # Order B: create broker BEFORE compiling engine; drop external tool ref before async runs.
    broker = ng.SQLiteToolEffectBroker(broker_db, [(tool, "exec/record-effect/v1")])
    engine, store = _compile_tool_graph(tool, tmp_path, checkpoint_db_name="async_cp.sqlite3")
    del tool
    gc.collect()

    grant = ng.ToolEffectGrantIdentity(operation_id="op-async", grant_id="grant-a", attempt=1)
    meta_hitl = ng.RunMetadata(run_id="run-hitl", owner_scope="tenant:tools")
    cfg_hitl = ng.RunConfig(
        thread_id="thread-hitl",
        input={"tag": "hitl", "ask_first": True},
    )

    paused = engine.run(cfg_hitl, meta_hitl, tool_effect_broker=broker, tool_effect_grant=grant)
    assert paused.status == ng.RunStatus.Interrupted

    resumed = engine.resume(
        "thread-hitl",
        "yes",
        metadata=ng.RunMetadata(run_id="run-hitl", owner_scope="tenant:tools"),
        tool_effect_broker=broker,
        tool_effect_grant=grant,
    )
    assert resumed.status == ng.RunStatus.Completed
    assert len(ledger.read_text(encoding="utf-8").splitlines()) == 1

    paused_async = engine.run(
        ng.RunConfig(thread_id="thread-hitl-async", input={"tag": "hitl-async", "ask_first": True}),
        ng.RunMetadata(run_id="run-hitl-async", owner_scope="tenant:tools"),
        tool_effect_broker=broker,
        tool_effect_grant=ng.ToolEffectGrantIdentity(operation_id="op-async-r", grant_id="g", attempt=1),
    )
    assert paused_async.status == ng.RunStatus.Interrupted

    # Check async entrypoints and resume_from / resume_from_async with checkpoint.
    paused_cp_id = paused.checkpoint_id

    async def _run_all():
        r_run = await engine.run_async(
            ng.RunConfig(thread_id="thread-a1", input={"tag": "a1"}),
            ng.RunMetadata(run_id="run-a1", owner_scope="tenant:tools"),
            tool_effect_broker=broker,
            tool_effect_grant=ng.ToolEffectGrantIdentity(operation_id="op-a1", grant_id="g", attempt=1),
        )
        stream_events = []
        r_stream = await engine.run_stream_async(
            ng.RunConfig(thread_id="thread-a2", input={"tag": "a2"}),
            lambda ev: stream_events.append(ev),
            ng.RunMetadata(run_id="run-a2", owner_scope="tenant:tools"),
            tool_effect_broker=broker,
            tool_effect_grant=ng.ToolEffectGrantIdentity(operation_id="op-a2", grant_id="g", attempt=1),
        )
        r_res_async = await engine.resume_async(
            "thread-hitl-async",
            "yes-async",
            metadata=ng.RunMetadata(run_id="run-hitl-async", owner_scope="tenant:tools"),
            tool_effect_broker=broker,
            tool_effect_grant=ng.ToolEffectGrantIdentity(operation_id="op-async-r", grant_id="g", attempt=1),
        )
        r_rf_async = await engine.resume_from_async(
            ng.RunConfig(thread_id="thread-hitl"),
            paused_cp_id,
            "yes-again",
            ng.RunMetadata(run_id="run-hitl", owner_scope="tenant:tools"),
            tool_effect_broker=broker,
            tool_effect_grant=ng.ToolEffectGrantIdentity(operation_id="op-async", grant_id="grant-a", attempt=2),
        )
        return r_run, r_stream, stream_events, r_res_async, r_rf_async

    r_run, r_stream, stream_events, r_res_async, r_rf_async = asyncio.run(_run_all())
    assert r_run.status == ng.RunStatus.Completed
    assert r_stream.status == ng.RunStatus.Completed
    assert stream_events
    assert r_res_async.status == ng.RunStatus.Completed
    assert r_rf_async.status == ng.RunStatus.Completed

    # Synchronous resume_from on exact checkpoint ID.
    r_rf = engine.resume_from(
        ng.RunConfig(thread_id="thread-hitl"),
        paused_cp_id,
        "yes-sync",
        ng.RunMetadata(run_id="run-hitl", owner_scope="tenant:tools"),
        tool_effect_broker=broker,
        tool_effect_grant=ng.ToolEffectGrantIdentity(operation_id="op-async", grant_id="grant-a", attempt=3),
    )
    assert r_rf.status == ng.RunStatus.Completed
    # 1 from resume, 1 from run_async(a1), 1 from run_stream_async(a2), 1 from resume_async; resume_from replays slot.
    assert len(ledger.read_text(encoding="utf-8").splitlines()) == 4


def test_slotted_python_tool_rejected_cleanly_for_sqlite_broker(tmp_path):
    slotted = _SlottedTool()
    with pytest.raises(TypeError, match="__slots__"):
        ng.SQLiteToolEffectBroker(
            str(tmp_path / "slotted.sqlite3"),
            [(slotted, f"exec/{uuid.uuid4().hex}")],
        )


def test_nested_sync_run_with_broker_inside_async_run_does_not_deadlock(tmp_path):
    ledger = tmp_path / "nested_effects.jsonl"
    broker_db = str(tmp_path / "nested_broker.sqlite3")
    tool = _RecordingWriteTool(ledger)
    broker = ng.SQLiteToolEffectBroker(broker_db, [(tool, "exec/record-effect/v1")])
    inner_engine, _ = _compile_tool_graph(tool, tmp_path, checkpoint_db_name="inner_cp.sqlite3")

    class _NestedCallerNode(ng.GraphNode):
        def __init__(self, name: str):
            super().__init__()
            self._name = name

        def get_name(self) -> str:
            return self._name

        def run(self, _input):
            res = inner_engine.run(
                ng.RunConfig(thread_id="inner-sync-thread", input={"tag": "nested"}),
                ng.RunMetadata(run_id="inner-sync-run", owner_scope="tenant:tools"),
                tool_effect_broker=broker,
                tool_effect_grant=ng.ToolEffectGrantIdentity(
                    operation_id="op-nested", grant_id="grant-nested", attempt=1
                ),
            )
            msgs = [m for m in res.output["channels"]["messages"]["value"] if m.get("role") == "tool"]
            return [ng.ChannelWrite("nested_out", msgs[0].get("content"))]

    ng.NodeFactory.register_type(
        "nested_broker_caller",
        lambda name, _cfg, _ctx: _NestedCallerNode(name),
    )
    outer_def = {
        "name": "outer-async-graph",
        "channels": {"nested_out": {"reducer": "overwrite", "initial": ""}},
        "nodes": {"caller": {"type": "nested_broker_caller"}},
        "edges": [
            {"from": ng.START_NODE, "to": "caller"},
            {"from": "caller", "to": ng.END_NODE},
        ],
    }
    outer_engine = ng.GraphEngine.compile(
        outer_def, ng.NodeContext(), store=ng.InMemoryCheckpointStore()
    )

    async def _run():
        return await asyncio.wait_for(
            outer_engine.run_async(
                ng.RunConfig(thread_id="outer-async-thread"),
                ng.RunMetadata(run_id="outer-async-run", owner_scope="tenant:tools"),
            ),
            timeout=5.0,
        )

    out = asyncio.run(_run())
    assert out.status == ng.RunStatus.Completed
    assert out.output["channels"]["nested_out"]["value"] == "recorded:nested"
    assert ledger.read_text(encoding="utf-8").splitlines() == ['{"tag": "nested"}']
