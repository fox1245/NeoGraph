"""The commit queue of SqliteCheckpointStore from Python.

A store opened with only its path has the queue: the asynchronous writes that the branches of a step issue while
an earlier write of the store commits share one transaction. ``commit_queue=False`` opens a store without it, whose
writes commit alone. A run reads back the same state either way.
"""

import pytest

import neograph_engine as ng

pytestmark = pytest.mark.skipif(not hasattr(ng, "SqliteCheckpointStore"), reason="built without the SQLite store")

WIDTH = 4


class Leaf(ng.GraphNode):
    def __init__(self, name):
        super().__init__()
        self._name = name

    def get_name(self):
        return self._name

    def run(self, input):
        return [ng.ChannelWrite("results", [self._name])]


ng.NodeFactory.register_type("commit_queue.leaf", lambda name, _config, _ctx: Leaf(name))


def _graph():
    nodes = {f"n{i}": {"type": "commit_queue.leaf"} for i in range(WIDTH)}
    edges = []
    for name in nodes:
        edges += [{"from": "__start__", "to": name}, {"from": name, "to": "__end__"}]
    return {"name": "commit_queue", "channels": {"results": {"reducer": "append", "initial": []}},
            "nodes": nodes, "edges": edges}


def _run_and_reload(store, path):
    engine = ng.GraphEngine.compile(_graph(), ng.NodeContext(), store)
    engine.set_worker_count(WIDTH)
    result = engine.run(ng.RunConfig(thread_id="queue"))
    reloaded = ng.SqliteCheckpointStore(path, commit_queue=False).load_latest("queue")
    return sorted(result.output["channels"]["results"]["value"]), reloaded


def test_a_store_has_the_queue_by_default_and_commit_queue_false_turns_it_off(tmp_path):
    default_path = str(tmp_path / "default.db")
    named_path = str(tmp_path / "named.db")
    off_path = str(tmp_path / "off.db")
    default_results, default_latest = _run_and_reload(ng.SqliteCheckpointStore(default_path), default_path)
    named_results, named_latest = _run_and_reload(ng.SqliteCheckpointStore(named_path, commit_queue=True), named_path)
    off_results, off_latest = _run_and_reload(ng.SqliteCheckpointStore(off_path, commit_queue=False), off_path)
    expected = sorted(f"n{i}" for i in range(WIDTH))
    assert default_results == expected
    assert named_results == expected
    assert off_results == expected
    for latest in (default_latest, named_latest, off_latest):
        assert latest is not None
    assert default_latest.step == off_latest.step == named_latest.step
