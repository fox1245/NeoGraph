"""Tests for PostgreSQL Program stores and LocalProgramHost(postgres_connection_string=...)."""

from __future__ import annotations

import hashlib
import os
import uuid

import pytest
import neograph_engine as ng

_PG_URL = os.environ.get("NEOGRAPH_TEST_POSTGRES_URL", "")

pytestmark = [
    pytest.mark.skipif(
        not getattr(ng, "_HAVE_PROGRAM", False),
        reason="neograph_engine was built without Program support",
    ),
    pytest.mark.skipif(
        not hasattr(ng, "PostgresProgramStore"),
        reason="neograph_engine was built without NEOGRAPH_BUILD_POSTGRES=ON",
    ),
    pytest.mark.skipif(
        not _PG_URL,
        reason="NEOGRAPH_TEST_POSTGRES_URL is not set",
    ),
]


def _digest(label: str) -> str:
    return "sha256:" + hashlib.sha256(label.encode()).hexdigest()


def _ceiling() -> ng.ProgramRunBudget:
    budget = ng.ProgramRunBudget()
    budget.wall_time_ms = 20_000
    budget.model_tokens = 10_000
    budget.monetary_microunits = 10_000
    budget.max_concurrency = 2
    budget.max_program_operations = 8
    budget.max_core_steps = 20
    budget.max_dynamic_compiles = 1
    return budget


def _run_budget() -> ng.ProgramRunBudget:
    budget = _ceiling()
    budget.max_dynamic_compiles = 0
    return budget


class _PauseAndCompleteNode(ng.GraphNode):
    def __init__(self, name: str):
        super().__init__()
        self._name = name

    def get_name(self) -> str:
        return self._name

    def run(self, input):
        answer = input.ctx.resume_value
        if answer is None:
            raise ng.NodeInterrupt({"ask": "confirm"}, reason="approval needed")
        return [ng.ChannelWrite("approved", answer)]


def _registry() -> ng.ProgramRegistrySnapshot:
    ng.NodeFactory.register_type(
        "pg_pause_node",
        lambda name, _cfg, _ctx: _PauseAndCompleteNode(name),
    )
    builder = ng.ProgramRegistryBuilder()
    builder.add_registered_reducer("overwrite", "1.0.0", _digest("pg:overwrite"))
    builder.add_registered_reducer("append", "1.0.0", _digest("pg:append"))
    builder.add_registered_node("pg_pause_node", "1.0.0", _digest("pg:node"))
    return builder.build()


_PAUSE_PROGRAM = """
export function define() {
  const g = ng.graph("pg-durable");
  g.channel("approved", {reducer: "overwrite", initial: null});
  g.node("gate", {type: "pg_pause_node"});
  g.entry("gate");
  g.exit("gate");
  return g;
}
"""


def test_local_program_host_rejects_both_sqlite_and_postgres(tmp_path):
    with pytest.raises(ValueError, match="not both"):
        ng.LocalProgramHost(
            _registry(),
            f"tenant:both:{uuid.uuid4().hex}",
            _ceiling(),
            sqlite_directory=str(tmp_path / "sqlite"),
            postgres_connection_string=_PG_URL,
        )


def test_postgres_program_stores_and_durable_host_roundtrip():
    owner = f"tenant:pg:{uuid.uuid4().hex}"
    reg = _registry()

    host_a = ng.LocalProgramHost(
        reg,
        owner,
        _ceiling(),
        postgres_connection_string=_PG_URL,
    )
    version = host_a.compile_admit(
        ng.ProgramSource.from_javascript("pg_durable.js", _PAUSE_PROGRAM),
        _run_budget(),
    )
    act = host_a.activate(version, 0)
    assert act == ng.ProgramActivationResult.Activated

    paused = host_a.run(version, {}, _run_budget())
    assert paused.status == ng.ProgramTerminalStatus.Interrupted
    assert paused.interrupt is not None
    run_id = paused.run_id
    del host_a

    # Inspect directly through standalone PostgresProgramStore and PostgresProgramTransitionStore.
    pstore = ng.PostgresProgramStore(_PG_URL)
    tstore = ng.PostgresProgramTransitionStore(_PG_URL)

    loaded_version = pstore.get_version(owner, version.id)
    assert loaded_version is not None
    assert loaded_version.id == version.id
    loaded_bundle = pstore.get_bundle(owner, version.bundle_id)
    assert loaded_bundle is not None
    versions = pstore.list_versions(owner)
    assert [v.id for v in versions] == [version.id]
    activation = pstore.get_activation(owner)
    assert activation is not None
    assert activation.active_version_id == version.id

    record = tstore.load(owner, run_id)
    assert record is not None
    assert record.run_id == run_id
    assert tstore.load_run_lineage(owner, run_id) is not None
    tstore.verify_stored_history(owner, run_id)

    # Fresh LocalProgramHost resumes the run from Postgres across host lifetimes.
    host_b = ng.LocalProgramHost(
        reg,
        owner,
        _ceiling(),
        postgres_connection_string=_PG_URL,
    )
    resumed = host_b.resume(run_id, "granted").wait()
    assert resumed.status == ng.ProgramTerminalStatus.Completed
    assert resumed.output["channels"]["approved"]["value"] == "granted"
    assert isinstance(tstore.statements_sent, int)
    assert tstore.statements_sent >= 0
    assert tstore.late_lock_count == 0
    assert isinstance(tstore.pipeline_syncs_sent, int)
