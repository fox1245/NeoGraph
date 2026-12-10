"""Tests for LocalProgramHost.reconcile() / reconcile_async() and ProgramPendingEffect metadata."""

from __future__ import annotations

import asyncio
import hashlib
import uuid

import pytest
import neograph_engine as ng

pytestmark = pytest.mark.skipif(
    not getattr(ng, "_HAVE_PROGRAM", False),
    reason="neograph_engine was built without Program support",
)


def _digest(label: str) -> str:
    return "sha256:" + hashlib.sha256(label.encode()).hexdigest()


def _ceiling() -> ng.ProgramRunBudget:
    budget = ng.ProgramRunBudget()
    budget.wall_time_ms = 10_000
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


class _PendingEffectNode(ng.GraphNode):
    def __init__(self, name: str):
        super().__init__()
        self._name = name

    def get_name(self) -> str:
        return self._name

    def run(self, input):
        if input.ctx.resume_value is None:
            raise ng.NodeInterrupt(
                {
                    "__neograph_program_pending_kind": "effect",
                    "call_id": f"eff-call-{uuid.uuid4().hex}",
                    "result_schema": {
                        "type": "object",
                        "properties": {"receipt": {"type": "string"}},
                        "required": ["receipt"],
                    },
                    "effect": {
                        "effect_id": "ledger-debit-1",
                        "idempotency": "unsupported",
                    },
                },
                reason="pending external effect confirmation",
            )
        return [ng.ChannelWrite("settled", input.ctx.resume_value)]


def _registry() -> ng.ProgramRegistrySnapshot:
    ng.NodeFactory.register_type(
        "reconcile_effect_node",
        lambda name, _cfg, _ctx: _PendingEffectNode(name),
    )
    builder = ng.ProgramRegistryBuilder()
    builder.add_registered_reducer("overwrite", "1.0.0", _digest("reducer:overwrite"))
    builder.add_registered_reducer("append", "1.0.0", _digest("reducer:append"))
    builder.add_registered_node(
        "reconcile_effect_node",
        "1.0.0",
        _digest("node:reconcile_effect_node"),
        declared_effects=["external:ledger"],
    )
    return builder.build()


_PROGRAM_SOURCE = """
export function define() {
  const g = ng.graph("effect-flow");
  g.channel("settled", {reducer: "overwrite", initial: null});
  g.node("debit", {type: "reconcile_effect_node"});
  g.entry("debit");
  g.exit("debit");
  return g;
}
"""


def _start_paused_effect(host: ng.LocalProgramHost) -> ng.ProgramResult:
    source = ng.ProgramSource.from_javascript("effect_flow.js", _PROGRAM_SOURCE)
    version = host.compile_admit(source, _run_budget())
    paused = host.run(version, {}, _run_budget())
    assert paused.status == ng.ProgramTerminalStatus.Interrupted
    assert paused.interrupt is not None
    assert paused.interrupt.pending_input is None
    assert paused.interrupt.pending_effect is not None
    return paused


def test_pending_effect_metadata_and_unknown_then_completed_reconcile(tmp_path):
    host = ng.LocalProgramHost(
        _registry(),
        "tenant:reconcile",
        _ceiling(),
        sqlite_directory=str(tmp_path / "prog"),
    )
    paused = _start_paused_effect(host)
    effect = paused.interrupt.pending_effect
    assert effect.idempotency == ng.ProgramEffectIdempotency.NonIdempotent
    assert effect.state == ng.ProgramPendingState.Awaiting
    assert effect.reconciliation == ng.ProgramEffectReconciliation.None_
    assert effect.reconciled_result is None
    assert effect.core_node == "debit"
    assert effect.effect_id == "ledger-debit-1"

    ambiguous = host.reconcile(
        paused.run_id,
        ng.ProgramEffectReconciliation.Unknown,
    ).wait()
    assert ambiguous.status == ng.ProgramTerminalStatus.AmbiguousEffect
    assert ambiguous.interrupt is not None
    assert ambiguous.interrupt.pending_effect is not None
    amb_eff = ambiguous.interrupt.pending_effect
    assert amb_eff.state == ng.ProgramPendingState.Ambiguous
    assert amb_eff.reconciliation == ng.ProgramEffectReconciliation.None_

    # Re-open from disk, explicitly record Unknown reconciliation while Ambiguous, then settle as Completed.
    del host
    restarted = ng.LocalProgramHost(
        _registry(),
        "tenant:reconcile",
        _ceiling(),
        sqlite_directory=str(tmp_path / "prog"),
    )
    recorded_unknown = restarted.reconcile(
        paused.run_id,
        ng.ProgramEffectReconciliation.Unknown,
    ).wait()
    assert recorded_unknown.status == ng.ProgramTerminalStatus.AmbiguousEffect
    assert recorded_unknown.interrupt.pending_effect.reconciliation == ng.ProgramEffectReconciliation.Unknown

    completed = restarted.reconcile(
        paused.run_id,
        ng.ProgramEffectReconciliation.Completed,
        {"receipt": "tx-901"},
    ).wait()
    assert completed.status == ng.ProgramTerminalStatus.Completed
    assert completed.output["channels"]["settled"]["value"] == {"receipt": "tx-901"}


def test_reconcile_failed_ends_run_failed():
    host = ng.LocalProgramHost(_registry(), "tenant:reconcile", _ceiling())
    paused = _start_paused_effect(host)
    call_id = paused.interrupt.pending_effect.call_id
    with pytest.raises(ng.ProgramDiagnosticError, match="P_EFFECT_NOT_AMBIGUOUS"):
        host.reconcile(
            paused.run_id,
            ng.ProgramEffectReconciliation.Failed,
            pending_id=call_id,
        )
    ambiguous = host.reconcile(
        paused.run_id,
        ng.ProgramEffectReconciliation.Unknown,
        pending_id=call_id,
    ).wait()
    assert ambiguous.status == ng.ProgramTerminalStatus.AmbiguousEffect
    failed = host.reconcile(
        paused.run_id,
        ng.ProgramEffectReconciliation.Failed,
        pending_id=call_id,
    ).wait()
    assert failed.status == ng.ProgramTerminalStatus.Failed


def test_reconcile_async_completes_run():
    host = ng.LocalProgramHost(_registry(), "tenant:reconcile", _ceiling())
    paused = _start_paused_effect(host)
    call_id = paused.interrupt.pending_effect.call_id

    async def _run():
        amb_handle = await host.reconcile_async(
            paused.run_id,
            ng.ProgramEffectReconciliation.Unknown,
            pending_id=call_id,
        )
        amb = await amb_handle.wait_async()
        assert amb.status == ng.ProgramTerminalStatus.AmbiguousEffect
        handle = await host.reconcile_async(
            paused.run_id,
            ng.ProgramEffectReconciliation.Completed,
            {"receipt": "async-ok"},
            pending_id=call_id,
        )
        return await handle.wait_async()

    completed = asyncio.run(_run())
    assert completed.status == ng.ProgramTerminalStatus.Completed
    assert completed.output["channels"]["settled"]["value"] == {"receipt": "async-ok"}
