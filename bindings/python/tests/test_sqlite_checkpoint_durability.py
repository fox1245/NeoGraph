"""Python binding coverage for SqliteCheckpointStore CheckpointDurability (T11)."""

import gc

import pytest

import neograph_engine as ng

pytestmark = pytest.mark.skipif(not hasattr(ng, "SqliteCheckpointStore"), reason="built without the SQLite store")


class StepCounterNode(ng.GraphNode):
    def __init__(self, step_value):
        super().__init__()
        self._step_value = step_value

    def get_name(self):
        return "step"

    def run(self, _input):
        return [ng.ChannelWrite("steps", [self._step_value])]


ng.NodeFactory.register_type(
    "durability_py.step",
    lambda _name, config, _ctx: StepCounterNode((config.get("config") or config)["value"]),
)


def _three_step_graph():
    return {
        "name": "durability-py-chain",
        "channels": {"steps": {"reducer": "append", "initial": []}},
        "nodes": {
            "s0": {"type": "durability_py.step", "config": {"value": 1}},
            "s1": {"type": "durability_py.step", "config": {"value": 2}},
            "s2": {"type": "durability_py.step", "config": {"value": 3}},
        },
        "edges": [
            {"from": ng.START_NODE, "to": "s0"},
            {"from": "s0", "to": "s1"},
            {"from": "s1", "to": "s2"},
            {"from": "s2", "to": ng.END_NODE},
        ],
    }


def test_sqlite_checkpoint_durability_binding_and_type_checks(tmp_path):
    mem_store = ng.InMemoryCheckpointStore()
    assert mem_store.durability == ng.CheckpointDurability.PerStep
    mem_store.sync_barrier()

    default_path = str(tmp_path / "default.sqlite")
    default_store = ng.SqliteCheckpointStore(default_path)
    assert default_store.durability == ng.CheckpointDurability.PerStep
    default_store.sync_barrier()

    at_barriers_path = str(tmp_path / "at_barriers.sqlite")
    barriers_store = ng.SqliteCheckpointStore(
        at_barriers_path,
        commit_queue=False,
        durability=ng.CheckpointDurability.AtBarriers,
    )
    assert barriers_store.durability == ng.CheckpointDurability.AtBarriers

    engine = ng.GraphEngine.compile(_three_step_graph(), ng.NodeContext(), barriers_store)
    result = engine.run(ng.RunConfig(thread_id="py-at-barriers", input={}))
    assert result.output["channels"]["steps"]["value"] == [1, 2, 3]
    barriers_store.sync_barrier()

    barriers_store = None
    default_store = None
    gc.collect()

    reopened = ng.SqliteCheckpointStore(at_barriers_path)
    assert reopened.durability == ng.CheckpointDurability.PerStep
    latest = reopened.load_latest("py-at-barriers")
    assert latest is not None
    assert latest.channel_values["channels"]["steps"]["value"] == [1, 2, 3]

    for bad_durability in ("at_barriers", 1, None):
        with pytest.raises(TypeError):
            ng.SqliteCheckpointStore(str(tmp_path / "bad.sqlite"), durability=bad_durability)
