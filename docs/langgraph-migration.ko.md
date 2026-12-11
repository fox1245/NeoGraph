<!-- neograph-i18n: source=docs/langgraph-migration.md locale=ko source_sha256=1448b52bdadbc18a8db5f361c73a4ea804d5ce8e11b5a470a41125b023cf8ef5 -->
# LangGraph에서 NeoGraph로 마이그레이션

**Languages:** [English](langgraph-migration.md) | [한국어](langgraph-migration.ko.md) | [日本語](langgraph-migration.ja.md) | [简体中文](langgraph-migration.zh-CN.md)

NeoGraph는 기존 Python 및 JavaScript LangGraph 애플리케이션의 불필요한 비즈니스 로직 재작성 없이 체계적으로 이식할 수 있도록 단계적 공개(progressive-disclosure) 에이전트 Skill과 모듈형 플레이북을 [`skills/langgraph-to-neograph-migration/SKILL.md`](../skills/langgraph-to-neograph-migration/SKILL.md)에 제공합니다.

## 마이그레이션 트랙 선택

| 트랙 | 선택 기준 | 레퍼런스 플레이북 |
|---|---|---|
| **트랙 A — Python 빠른 이식** | Python 도메인 노드와 도구는 유지하면서 오케스트레이션 런타임만 `neograph_engine`(`GraphEngine`, `SchemaProvider`, `SqliteCheckpointStore`/`PostgresCheckpointStore`)으로 전환할 때 | [Python 빠른 이식 플레이북](../skills/langgraph-to-neograph-migration/references/python-migration.md) |
| **트랙 B — 네이티브 및 gRPC 오프로드** | CPU/GIL 병목 노드·도구를 C/C++/Rust `NEOGRAPH_PLUGIN_ABI_V1` 공유 라이브러리(`load_native_plugin`)로 분리하거나 `RemoteGraph` 호출을 `neograph_engine.grpc`로 대체할 때 | [네이티브 플러그인, gRPC, Program 및 WASM 마이그레이션](../skills/langgraph-to-neograph-migration/references/native-and-program-migration.md) |
| **트랙 C — Program 및 WASM 전환** | 멀티 에이전트 Supervisor/Swarm을 내구성 있는 QuickJS `Program`(`LocalProgramHost`)으로 옮기거나 JS/엣지 그래프를 WebAssembly(`wasm/neograph.mjs`)로 이전할 때 | [네이티브 플러그인, gRPC, Program 및 WASM 마이그레이션](../skills/langgraph-to-neograph-migration/references/native-and-program-migration.md) |

## 마이그레이션 리소스

- [Skill 진입점(`SKILL.md`)](../skills/langgraph-to-neograph-migration/SKILL.md): LangGraph 저장소를 이식하는 코딩 에이전트용 5단계 워크플로.
- [개념 및 API 매핑](../skills/langgraph-to-neograph-migration/references/concept-mapping.md): `TypedDict`/`add_messages`, `Send`, `Command`, `interrupt()`, `BaseStore`, 체크포인터, `ToolNode`, 스트리밍, Hook, `ProgramRuntime`의 1:1 대조표.
- [주요 함정 및 동작 동등성 체크리스트](../skills/langgraph-to-neograph-migration/references/gotchas-and-parity-checklist.md): 10가지 주요 동작 차이(`resume_if_exists`, `AsyncTool` 동기 `execute`, `resume_from(RunConfig, ...)`, `Send` 경고 비활성화, 분리 복사 `ProviderControls`)와 6대 동등성 검증 매트릭스.
- [네이티브 C ABI v1 플러그인 템플릿](../examples/native_plugins/README.md): `load_native_plugin`으로 로드하는 C++20 및 무의존성 Rust `cdylib` 공유 라이브러리 템플릿.
