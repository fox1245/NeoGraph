"""Tests for ProgramRegistryBuilder.add_core_endpoint_node and endpoint calls in Program."""

from __future__ import annotations

import hashlib
import json
import os
import sys
import threading
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

import pytest
import neograph_engine as ng

pytestmark = pytest.mark.skipif(
    not (
        getattr(ng, "_HAVE_PROGRAM", False)
        and getattr(ng, "_HAVE_LLM", False)
        and getattr(ng, "_HAVE_SQLITE", False)
    ),
    reason="neograph_engine requires Program, LLM, and SQLite support",
)


def _digest(label: str) -> str:
    return "sha256:" + hashlib.sha256(label.encode()).hexdigest()


def _ceiling() -> ng.ProgramRunBudget:
    budget = ng.ProgramRunBudget()
    budget.wall_time_ms = 20_000
    budget.model_tokens = 100_000
    budget.monetary_microunits = 100_000
    budget.max_concurrency = 2
    budget.max_program_operations = 8
    budget.max_core_steps = 20
    budget.max_dynamic_compiles = 1
    return budget


def _run_budget() -> ng.ProgramRunBudget:
    budget = _ceiling()
    budget.max_dynamic_compiles = 0
    return budget


def _unpriced_run_budget() -> ng.ProgramRunBudget:
    budget = _run_budget()
    budget.model_tokens = 0
    budget.monetary_microunits = 0
    return budget


class _EmbedHandler(BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"

    def log_message(self, *_args):
        pass

    def do_POST(self):
        length = int(self.headers.get("Content-Length") or 0)
        raw = self.rfile.read(length)
        peer = self.server.peer
        with peer.lock:
            peer.calls.append(json.loads(raw) if raw else None)
        body = json.dumps(
            {
                "object": "list",
                "model": "fixture-embed",
                "data": [{"object": "embedding", "index": 0, "embedding": [0.25, -0.5]}],
                "usage": {"prompt_tokens": 3, "total_tokens": 3},
            }
        ).encode()
        self.send_response(200)
        self.send_header("Content-Type", "application/json")
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        self.wfile.write(body)


class _EmbedServer(ThreadingHTTPServer):
    daemon_threads = True


class _EmbedPeer:
    def __init__(self):
        self.lock = threading.Lock()
        self.calls = []
        self.server = _EmbedServer(("127.0.0.1", 0), _EmbedHandler)
        self.server.peer = self
        self.origin = f"http://127.0.0.1:{self.server.server_address[1]}"
        self.thread = threading.Thread(target=self.server.serve_forever, daemon=True)
        self.thread.start()

    def close(self):
        self.server.shutdown()
        self.server.server_close()
        self.thread.join()

    def __enter__(self):
        return self

    def __exit__(self, *_args):
        self.close()


def _admit_origin(node, anchor: str, origin: str):
    if isinstance(node, dict):
        for child in node.values():
            _admit_origin(child, anchor, origin)
    elif isinstance(node, list):
        names_anchor = any(child == anchor for child in node)
        for child in node:
            if not isinstance(child, str):
                _admit_origin(child, anchor, origin)
        if names_anchor:
            node.append(origin)


def _embed_descriptor(origin: str):
    doc = json.loads(ng.provider_policy_json())
    _admit_origin(doc, "https://api.openai.com", origin)
    policy = ng.load_provider_policy(json.dumps(doc), ng.provider_codec_defaults_json())
    source = {
        "descriptor_version": 1,
        "revision": 1,
        "id": "program-embed-peer",
        "family": "openai.chat",
        "connection": {
            "base_url": origin,
            "paths": {"buffered": "/v1/chat/completions", "streaming": "/v1/chat/completions"},
        },
    }
    return ng.load_provider_descriptor(json.dumps(source), policy)


def _registry() -> ng.ProgramRegistrySnapshot:
    builder = ng.ProgramRegistryBuilder()
    builder.add_provider("embed_provider", "1.0.0", _digest("provider:embed"))
    builder.add_registered_reducer("overwrite", "1.0.0", _digest("reducer:overwrite"))
    builder.add_registered_reducer("append", "1.0.0", _digest("reducer:append"))
    builder.add_core_endpoint_node(
        "embed",
        "1.0.0",
        _digest("node:embed"),
        provider="embed_provider",
    )
    return builder.build()


_EMBED_PROGRAM = """
export function define() {
  const g = ng.graph("embed-flow");
  g.channel("text", {reducer: "overwrite", initial: "a cup of tea"});
  g.channel("embeddings", {reducer: "overwrite", initial: []});
  g.node("embed", {type: "embed", model: "fixture-embed", input: "text", output: "embeddings"});
  g.entry("embed");
  g.exit("embed");
  return g;
}
"""


def test_add_core_endpoint_node_rejects_non_endpoint_type():
    builder = ng.ProgramRegistryBuilder()
    builder.add_provider("p", "1.0.0", _digest("p"))
    with pytest.raises((ValueError, RuntimeError), match="endpoint"):
        builder.add_core_endpoint_node("not_an_endpoint", "1.0.0", _digest("bad"), provider="p")


def test_core_endpoint_node_compiles_without_channel_diagnostics():
    host = ng.LocalProgramHost(_registry(), "tenant:embed", _ceiling())
    bundle = host.compile(
        ng.ProgramSource.from_javascript("embed_flow.js", _EMBED_PROGRAM),
        _run_budget(),
    )
    codes = [d["code"] for d in [*bundle.diagnostics, *bundle.compile_diagnostics]]
    assert "P_CORE_E6" not in codes


@pytest.mark.skipif(
    sys.platform == "win32",
    reason="NativeArchive custody needs an owner-only protected DACL on the parent directory; "
           "Path.mkdir(mode=0o700) only sets POSIX permission bits",
)
def test_core_endpoint_node_executes_unpriced_with_durable_journal(tmp_path):
    from neograph_engine.llm import SchemaProvider

    with _EmbedPeer() as peer:
        descriptor = _embed_descriptor(peer.origin)
        custody = tmp_path / "custody"
        custody.mkdir(mode=0o700)
        archive = ng.NativeArchive.provision(
            str(custody / "records"),
            str(custody / "key"),
            "tenant:embed",
            descriptor,
        )
        assert isinstance(archive, ng.NativeArchive)
        prov = SchemaProvider(
            descriptor,
            ng.ProviderRuntimeOptions(api_key="fixture-key", default_timeout_ms=5_000),
        )
        ctx = ng.NodeContext(provider=prov, model="fixture-embed")

        host = ng.LocalProgramHost(
            _registry(),
            "tenant:embed",
            _ceiling(),
            node_context=ctx,
            binding_label="embed-binding",
            sqlite_directory=str(tmp_path / "runs"),
            native_history_archive=archive,
            price_provider_calls=False,
        )
        version = host.compile_admit(
            ng.ProgramSource.from_javascript("embed_flow.js", _EMBED_PROGRAM),
            _unpriced_run_budget(),
        )
        result = host.run(version, {}, _unpriced_run_budget())
        assert result.status == ng.ProgramTerminalStatus.Completed
        assert len(peer.calls) == 1
        vectors = result.output["channels"]["embeddings"]["value"]
        assert isinstance(vectors, list)
        assert len(vectors) == 1


def test_price_provider_calls_false_requires_sqlite_and_node_context(tmp_path):
    with pytest.raises(ValueError, match="price_provider_calls=False"):
        ng.LocalProgramHost(
            _registry(),
            "tenant:embed",
            _ceiling(),
            sqlite_directory=str(tmp_path / "runs"),
            price_provider_calls=False,
        )


@pytest.mark.skipif(
    sys.platform == "win32",
    reason="NativeArchive custody needs an owner-only protected DACL on the parent directory; "
           "Path.mkdir(mode=0o700) only sets POSIX permission bits",
)
def test_core_endpoint_node_priced_default_refuses_unpriced_model(tmp_path):
    from neograph_engine.llm import SchemaProvider

    with _EmbedPeer() as peer:
        descriptor = _embed_descriptor(peer.origin)
        custody = tmp_path / "custody"
        custody.mkdir(mode=0o700)
        archive = ng.NativeArchive.provision(
            str(custody / "records"),
            str(custody / "key"),
            "tenant:embed",
            descriptor,
        )
        assert isinstance(archive, ng.NativeArchive)
        prov = SchemaProvider(
            descriptor,
            ng.ProviderRuntimeOptions(api_key="fixture-key", default_timeout_ms=5_000),
        )
        ctx = ng.NodeContext(provider=prov, model="fixture-embed")

        host = ng.LocalProgramHost(
            _registry(),
            "tenant:embed",
            _ceiling(),
            node_context=ctx,
            binding_label="embed-binding",
            sqlite_directory=str(tmp_path / "runs"),
            native_history_archive=archive,
        )
        version = host.compile_admit(
            ng.ProgramSource.from_javascript("embed_flow.js", _EMBED_PROGRAM),
            _run_budget(),
        )
        result = host.run(version, {}, _run_budget())
        assert result.status == ng.ProgramTerminalStatus.Failed
        assert len(peer.calls) == 0
