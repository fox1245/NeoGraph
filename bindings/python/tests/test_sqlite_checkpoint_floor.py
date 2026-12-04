"""Installed-wheel SQLite version floor and checkpoint persistence test."""

import gc

import pytest

import neograph_engine as ng

pytestmark = pytest.mark.skipif(not hasattr(ng, "SqliteCheckpointStore"), reason="built without the SQLite store")


class CounterNode(ng.GraphNode):
    def __init__(self, step_value):
        super().__init__()
        self._step_value = step_value

    def get_name(self):
        return "counter"

    def run(self, _input):
        return [ng.ChannelWrite("val", self._step_value)]


ng.NodeFactory.register_type(
    "sqlite_floor.counter",
    lambda _name, config, _ctx: CounterNode((config.get("config") or config)["value"]),
)


def _graph(value):
    return {
        "name": f"sqlite-floor-{value}",
        "channels": {"val": {"reducer": "overwrite", "initial": 0}},
        "nodes": {"counter": {"type": "sqlite_floor.counter", "config": {"value": value}}},
        "edges": [{"from": ng.START_NODE, "to": "counter"}, {"from": "counter", "to": "__end__"}],
    }


def test_sqlite_checkpoint_store_meets_version_floor_and_persists(tmp_path):
    required = ng.SqliteCheckpointStore.required_library_version()
    loaded = ng.SqliteCheckpointStore.loaded_library_version()
    assert required >= 3_035_000
    assert loaded >= required

    db_path = str(tmp_path / "floor.sqlite")
    store = ng.SqliteCheckpointStore(db_path)

    first = ng.GraphEngine.compile(_graph(11), ng.NodeContext(), store).run(
        ng.RunConfig(thread_id="floor-thread-1", input={})
    )
    assert first.output["channels"]["val"]["value"] == 11

    second = ng.GraphEngine.compile(_graph(22), ng.NodeContext(), store).run(
        ng.RunConfig(thread_id="floor-thread-2", input={})
    )
    assert second.output["channels"]["val"]["value"] == 22

    store = None
    gc.collect()

    reopened = ng.SqliteCheckpointStore(db_path)
    latest_first = reopened.load_latest("floor-thread-1")
    latest_second = reopened.load_latest("floor-thread-2")
    assert latest_first is not None and latest_second is not None
    assert latest_first.channel_values["channels"]["val"]["value"] == 11
    assert latest_second.channel_values["channels"]["val"]["value"] == 22
    reopened = None
    gc.collect()
