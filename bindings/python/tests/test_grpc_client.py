"""Tests for dependency-free SchemaProvider::grpc client bindings."""

from pathlib import Path

import pytest
import neograph_engine as ng


EXPECTED_BUNDLE_SHA256 = (
    "e01abc6d7a9547722ebdc01f4c42f5f68c7168d21c532f988fb20b40acfef39b"
)


def _bundle_path() -> Path:
    return Path(__file__).resolve().parents[3] / "proto" / "neograph.grpc-bundle.json"


def test_grpc_module_exports_and_target_normalization():
    assert hasattr(ng, "grpc")
    for name in (
        "GrpcWireMode",
        "GrpcClientOptions",
        "GrpcHealthResult",
        "GrpcRunGraphRequest",
        "GrpcRunGraphResponse",
        "GrpcGraphEvent",
        "GrpcGraphClient",
        "GrpcRemoteTool",
        "GrpcToolJsonOptions",
        "GrpcToolConfig",
        "GrpcTool",
        "GrpcCheckpointStore",
    ):
        assert getattr(ng, name) is getattr(ng.grpc, name)
        assert name in ng.__all__
    for exc_name in (
        "CheckpointWriteFenceError",
        "ToolRequestRejected",
        "RemoteControlFailure",
        "CancelledException",
    ):
        exc_cls = getattr(ng.grpc, exc_name)
        assert issubclass(exc_cls, RuntimeError)
        assert getattr(ng, exc_name) is exc_cls

    assert ng.grpc.normalize_target("127.0.0.1:50051") == "http://127.0.0.1:50051"
    assert ng.grpc.normalize_target("localhost:50051") == "http://localhost:50051"
    assert ng.grpc.normalize_target("[::1]:50051") == "http://[::1]:50051"
    assert ng.grpc.normalize_target("[0::1]:50051") == "http://[0::1]:50051"
    assert ng.grpc.normalize_target("0:0:0:0:0:0:0:1") == "http://[0:0:0:0:0:0:0:1]"
    assert ng.grpc.normalize_target("dns:///127.0.0.1:50051") == "http://127.0.0.1:50051"
    assert ng.grpc.normalize_target("api.example.com:443") == "https://api.example.com:443"

    with pytest.raises(ValueError):
        ng.grpc.normalize_target("")
    with pytest.raises(ValueError):
        ng.grpc.normalize_target("http://api.example.com:50051")


def test_grpc_tool_bundle_pin_schema_synthesis_and_engine_compile():
    bundle_file = _bundle_path()
    assert bundle_file.is_file()

    opts = ng.GrpcClientOptions(
        target="127.0.0.1:50091",
        wire_mode=ng.GrpcWireMode.NativeGrpc,
        default_timeout_ms=5000,
        default_metadata=[("x-request-id", "py-test")],
        connect_timeout_ms=1000,
        first_byte_timeout_ms=2000,
        idle_timeout_ms=3000,
    )
    assert opts.connect_timeout_ms == 1000
    assert opts.first_byte_timeout_ms == 2000
    assert opts.idle_timeout_ms == 3000

    with pytest.raises(ValueError):
        ng.GrpcClientOptions(target="127.0.0.1:50091", default_timeout_ms=0)
    with pytest.raises(ValueError):
        opts.connect_timeout_ms = -1
    with pytest.raises(ValueError):
        ng.GrpcGraphClient(
            ng.GrpcClientOptions(target="127.0.0.1:50051", allow_cleartext_h2_loopback=False)
        )
    with pytest.raises(ValueError):
        ng.GrpcGraphClient(
            ng.GrpcClientOptions(
                target="127.0.0.1:50051",
                default_metadata=[("bad\r\nheader", "v")],
            )
        )
    cfg = ng.GrpcToolConfig(
        client=opts,
        schema_bundle_path=str(bundle_file),
        expected_sha256_hex=EXPECTED_BUNDLE_SHA256,
        method_path="/neograph.v1.ToolService/CallTool",
        name="grpc_call_tool",
        description="Call remote ToolService",
    )
    tool = ng.GrpcTool(cfg)
    assert tool.get_name() == "grpc_call_tool"
    assert tool.bundle_sha256 == EXPECTED_BUNDLE_SHA256
    assert tool.method_path == "/neograph.v1.ToolService/CallTool"
    assert isinstance(tool, ng._neograph.Tool)

    defn = tool.get_definition()
    assert defn.name == "grpc_call_tool"
    assert defn.parameters["type"] == "object"
    assert "name" in defn.parameters["properties"]
    assert "argumentsJson" in defn.parameters["properties"]

    # Inline bundle JSON also works.
    cfg_inline = ng.GrpcToolConfig(
        client=opts,
        schema_bundle_json=bundle_file.read_text(encoding="utf-8"),
        expected_sha256_hex=EXPECTED_BUNDLE_SHA256,
        method_path="/neograph.v1.GraphService/Health",
        name="grpc_health",
        description="Probe GraphService.Health",
    )
    health_tool = ng.GrpcTool(cfg_inline)
    assert health_tool.get_definition().parameters == {"type": "object", "properties": {}}

    # Wrong SHA-256 or streaming RPC fails closed.
    bad_sha = ng.GrpcToolConfig(
        client=opts,
        schema_bundle_path=str(bundle_file),
        expected_sha256_hex="0" * 64,
        method_path="/neograph.v1.GraphService/Health",
        name="bad",
    )
    with pytest.raises(ValueError):
        ng.GrpcTool(bad_sha)

    stream_cfg = ng.GrpcToolConfig(
        client=opts,
        schema_bundle_path=str(bundle_file),
        expected_sha256_hex=EXPECTED_BUNDLE_SHA256,
        method_path="/neograph.v1.GraphService/RunGraphStream",
        name="bad_stream",
    )
    with pytest.raises(ValueError):
        ng.GrpcTool(stream_cfg)

    # Native C++ gRPC tools and GrpcCheckpointStore slot straight into NodeContext / GraphEngine.compile.
    remote = ng.GrpcRemoteTool("127.0.0.1:50091", "remote_echo", "echo", {"type": "object"})
    assert isinstance(remote, ng._neograph.Tool)
    store = ng.GrpcCheckpointStore("127.0.0.1:50071")
    assert isinstance(store, ng.CheckpointStore)

    graph_def = {
        "name": "grpc_compile_smoke",
        "channels": {"out": {"reducer": "overwrite"}},
        "nodes": {},
        "edges": [{"from": ng.START_NODE, "to": ng.END_NODE}],
    }
    ctx = ng.NodeContext(tools=[tool, health_tool, remote])
    engine = ng.GraphEngine.compile(graph_def, ctx, store=store)
    assert engine is not None

    with pytest.raises(ValueError):
        tool.set_call_timeout_ms(0)
    with pytest.raises(ValueError):
        store.set_rpc_timeout_ms(0)
    graph_client = ng.GrpcGraphClient("127.0.0.1:50051")
    with pytest.raises(ValueError):
        graph_client.set_rpc_timeout_ms(0)
    with pytest.raises(TypeError):
        graph_client.run_graph_stream(ng.GrpcRunGraphRequest(thread_id="t1"), 123)
