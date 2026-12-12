<!-- neograph-i18n: source=skills/langgraph-to-neograph-migration/references/concept-mapping.md locale=ko source_sha256=b95d98234d00e7b9a6c6810c171363d730e33c95e4e741ea87ae61d7137a2f0a -->
# LangGraph -> NeoGraph 개념 및 API 매핑

**Languages:** [English](concept-mapping.md) | [한국어](concept-mapping.ko.md) | [日本語](concept-mapping.ja.md) | [简体中文](concept-mapping.zh-CN.md)

이 레퍼런스는 Python 또는 JavaScript LangGraph 애플리케이션의 모든 아키텍처 요소를 대응하는 NeoGraph Core, 네이티브 플러그인, gRPC, Program 또는 WebAssembly API로 정확히 변환하기 위한 1:1 매핑표입니다.

## 1. 실행 계층 및 트랙 선택

| 마이그레이션 목표 | LangGraph 구성 요소 | NeoGraph 대상 표면 | 핵심 이점 |
|---|---|---|---|
| Python 워크플로 빠른 대체 | `StateGraph` + Python 노드 함수 | `neograph_engine.GraphEngine` (트랙 A) | 기존 Python 로직 유지 + C++20 Pregel 슈퍼스텝 실행 |
| 무거운 노드/도구의 Python GIL 제거 | CPU/IO Python 노드, C/Rust 헬퍼 | `NEOGRAPH_PLUGIN_ABI_V1` + `load_native_plugin` (트랙 B) | GIL 밖 네이티브 실행 + SHA-256 무결성 검증 |
| LangGraph Platform / `RemoteGraph` 대체 | HTTP/SDK 원격 그래프 호출 | `neograph_engine.grpc` (`sp_grpc`, 트랙 B) | HTTP/2 또는 gRPC-Web 기반 무의존성 gRPC 클라이언트 |
| 내구성 있는 멀티 에이전트 감독 및 예산 | Supervisor / Swarm / 장기 실행 루프 | `LocalProgramHost` + QuickJS `Program` (트랙 C) | 원자적 CAS 저널, 임대(lease) 복구, 비갱신형 예산 |
| 무서버 / 브라우저 / 엣지 실행 | `@langchain/langgraph` (JS/TS) | `wasm/neograph.mjs` + `sqliteStores` / `pgliteStores` (트랙 C) | 호스트 `fetch`를 사용하는 인프로세스 WebAssembly 런타임 |

## 2. 상태, 채널, 리듀서

| LangGraph 개념 | LangGraph API | NeoGraph 대응 요소 | 동작 참고사항 |
|---|---|---|---|
| 상태 스키마 (`TypedDict` / Pydantic) | `StateGraph(MyState)` | `schema_version: 1` 딕셔너리의 `"channels": {...}` + `StateView` | 채널은 JSON 값을 저장하며, Pydantic 타입 조회에는 `ng.StateView` 서브클래스를 사용 |
| 마지막 쓰기 우선(Last-write-wins) 필드 | 일반 키 `count: int` | `"count": {"reducer": "overwrite"}` | 기본 리듀서; 동일 슈퍼스텝 내 다중 쓰기는 리스트/완료 순서대로 순차 적용(마지막 쓰기 우선)되며, 직접 fan-out 형제에는 정적 `E5` 경고가, `soundness_check=True`에서는 `S5` 검사가 동작 |
| 리스트 누적기 (`operator.add`) | `Annotated[list, operator.add]` | `"items": {"reducer": "append"}` | 내장 리스트 연결 리듀서; 들어오는 쓰기 값은 JSON 배열이어야 함 |
| 메시지 이력 (`add_messages`) | `Annotated[list[AnyMessage], add_messages]` | 내장 `append`, 또는 포터블 채널용 `GraphRegistry.register_reducer` 커스텀 ID 병합 리듀서 | `provider_histories_` 네이티브 재생(replay) 보관권을 가진 `llm_call`/`tool_dispatch` 채널에는 내장 `append`를 유지해야 하며, 커스텀 리듀서는 네이티브 항목을 합성·재작성할 수 없음 |
| 메시지 삭제 / 덮어쓰기 (`RemoveMessage`) | `RemoveMessage(id=...)` | `ng.ChannelWrite("messages", updated_list, mode=ng.ChannelWrite.OVERWRITE)` | `ChannelWrite.OVERWRITE`는 리듀서를 우회하여 채널 전체 값을 교체함 (`llm_call` 채널의 `provider_histories_` 네이티브 재생(replay) 보관권은 드롭됨) |
| 임시 / 분기별 입력 | `Send(node, payload)` | `ng.Send("target_node", {"key": val})` | `payload`는 병렬 `Send` 분기 간 오염 없이 격리된 분기 복사본을 초기화 |
| 노드 내부 읽기 전용 상태 조회 | `state["messages"]` | `input.state.get("messages")` 또는 `input.state.get_messages()` | `run(input)` 내부 `GraphState`는 엄격히 읽기 전용이며 갱신은 `ChannelWrite` 반환으로만 수행 |

## 3. 그래프 토폴로지, 라우팅 및 조인

| LangGraph 개념 | LangGraph API | NeoGraph 대응 요소 | 동작 참고사항 |
|---|---|---|---|
| 그래프 빌더 | `StateGraph` + `.compile()` | `schema_version: 1` JSON/딕셔너리 + `ng.GraphEngine.compile(...)` | 컴파일 전 `ng.validate(definition)`으로 정적 검증 수행 |
| 시작 / 종료 센티널 | `START`, `END` | `ng.START_NODE` (`"__start__"`), `ng.END_NODE` (`"__end__"`) | 선언 노드의 이름으로 `"__start__"`나 `"__end__"`를 사용할 수 없음 |
| 정적 엣지 | `builder.add_edge(a, b)` | `"edges": [{"from": "a", "to": "b"}]` | 동일 노드에서 정적 나가는 엣지와 조건부 엣지를 혼용할 수 없음(Core `E13`, `ProgramCompiler` `P_CORE_E13`) |
| 조건부 분기 | `builder.add_conditional_edges(a, fn, map)` | `"conditional_edges": [{"from": "a", "condition": "name", "routes": {...}}]` | `GraphRegistry.register_condition`에 등록하며, `"default"` 키가 기본 라우트 처리 |
| 동적 라우팅 + 상태 갱신 | `Command(goto=..., update=...)` | `ng.Command(goto_node=..., updates=[ng.ChannelWrite(...)])` | 키워드 인자 주의: `goto`가 아니라 `goto_node`, `update`가 아니라 `updates`(`ChannelWrite` 리스트) |
| Map-Reduce 동적 fan-out | 조건 함수에서 `list[Send]` 반환 | `GraphNode.run`에서 `list[ng.Send]`(또는 `ng.NodeResult(sends=...)`) 반환 | 정적 유입 엣지가 없는 `Send` 전용 대상 노드는 `compile(..., stderr_notices=False)` 전달 |
| fan-in 동기화 | 암묵적 슈퍼스텝 조인 | `"barrier": {"wait_for": ["branch_a", "branch_b"]}` | 택일 슬롯 `{"any_of": ["fast", "fallback"]}` 지원; `wait_for` 선행 노드가 조인을 우회하지 않도록(`E15` / `BarrierStalled`) 구성하고 조인 후 종료 경로를 `ng.END_NODE`로 명시 연결 |
| 서브그래프 노드 | 컴파일된 `StateGraph`를 노드로 추가 | 노드 객체에 `definition`, `input_map`, `output_map`, `persistence`를 둔 `"type": "subgraph"` | `schema_version: 1`에서는 노드 설정 키가 노드 객체 최상위에 평탄하게 위치하며 `persistence`는 `"legacy"`, `"per_invocation"`, `"per_thread"`, `"stateless"` 중 하나 |

## 4. 영속성, 메모리 저장소 및 타임 트래블

| LangGraph 개념 | LangGraph API | NeoGraph 대응 요소 | 동작 참고사항 |
|---|---|---|---|
| 인메모리 체크포인터 | `MemorySaver()` | `ng.InMemoryCheckpointStore()` | 프로세스 내 체크포인트 저장소; WASM은 `'memory'` 지원 |
| SQLite 체크포인터 | `SqliteSaver` | `ng.SqliteCheckpointStore(path, durability=...)` | `CheckpointDurability.PerStep`(기본 `FULL`) 또는 옵트인 `AtBarriers` 선택; WASM은 `neograph.sqliteStores` |
| PostgreSQL 체크포인터 | `PostgresSaver` | `ng.PostgresCheckpointStore(conn_str, pool_size=8)` | `neograph_` 스키마 접두어 사용; WASM은 `neograph.pgliteStores(db)` 지원 |
| 원격 체크포인터 | HTTP 체크포인터 / RemoteGraph | `ng.grpc.GrpcCheckpointStore(options)` | 단조 증가 쓰기 펜스(`supports_write_fence()`, `raise_fence(owner_scope, run_id, min_fence)`, `load_fence(owner_scope, run_id)`) 지원 |
| 멀티턴 스레드 이어가기 | `{"configurable": {"thread_id": "t1"}}` 전달 | `ng.RunConfig(thread_id="t1", input=..., resume_if_exists=True)` | `resume_if_exists` 기본값은 `False`(새 실행)이므로 다중 턴 대화에는 반드시 `True` 설정 |
| 스레드 간 장기 메모리 | `InMemoryStore` / `BaseStore` | `ng.InMemoryStore` / `ng.Store` 서브클래스 + `engine.set_store(store)` | 노드 내부에서 `input.ctx.store`로 접근 (`get`, `put`, `search`, `delete_item`, `list_namespaces`) |
| 상태 조회 / 수정 / 이력 재생(replay) | `get_state`, `update_state`, `get_state_history` | `engine.get_state`, `engine.get_state_view`, `engine.update_state`, `engine.get_state_history`, `engine.fork` | 타임 트래블 분기는 이전 `checkpoint_id`에 고정된 새 `thread_id` 생성 |

## 5. Human-in-the-Loop (HITL) 및 인터럽트

| LangGraph 개념 | LangGraph API | NeoGraph 대응 요소 | 동작 참고사항 |
|---|---|---|---|
| 정적 중단점 | `compile(interrupt_before=["n"])` | 최상위 `"interrupt_before": ["n"]` / `"interrupt_after": ["n"]` | `"n"` 실행 직전 또는 직후에 상태를 체크포인트로 저장 |
| 노드 내부 동적 일시 정지 | `answer = interrupt(payload)` | `raise ng.NodeInterrupt(payload, reason=...)` (WASM: `throw new GraphInterrupt(...)`) | 중단된 노드/분기만 재진입하며 `input.ctx.resume_value is None` 여부로 분기 |
| 사용자 응답으로 재개 | `graph.invoke(Command(resume=val), config)` | `engine.resume(thread_id, val)` / `engine.resume_from(ng.RunConfig(thread_id=thread_id), ckpt_id, val, interrupt_id=...)` | `input.ctx.resume_value`는 해당 스텝에서 응답 대상 노드에만 전달됨 |
| `NodeInterrupt`와 정적 게이트 구분 | 노드 반환값에서 암묵 처리 | `input.ctx.resume_interrupt_id` | `interrupt_before` 승인 시 비어 있거나 `None`이고, `NodeInterrupt`는 `interrupt_id`와 일치 |
| 불확실한 외부 효과 정지 | 수동 멱등성 로직 | `SQLiteToolEffectBroker` 또는 `Program` `pending_effect` + `reconcile(...)` | 이미 커밋된 부작용을 재실행하지 않고 2단계 조정(`Unknown` -> `Completed` / `Failed`) |

## 6. 프로바이더, 에이전트, 도구 및 실행 제어

| LangGraph 개념 | LangGraph API | NeoGraph 대응 요소 | 동작 참고사항 |
|---|---|---|---|
| LLM 모델 래퍼 | `ChatOpenAI(...)` / `init_chat_model(...)` | `load_provider_descriptor` + `SchemaProvider` + `NodeContext` | 자격 증명은 버전 관리되는 디스크립터와 분리해 `ProviderRuntimeOptions`로 전달 |
| 모델 호출 노드 / ReAct 에이전트 | `create_react_agent(model, tools)` | 내장 `llm_call` -> 조건부 `has_tool_calls` -> `tool_dispatch` | 명시적 2-노드 루프로 도구 게이트, 캐시, 재시도 정책을 완전 제어 |
| 엔드포인트 호출(임베딩, 리랭크, 음성 등) | 커스텀 래퍼 노드 | 내장 `embed`, `rerank`, `moderate`, `decide`, `speak`, `transcribe`, `translate`, `image_generate`, `image_edit`, `job_submit`, `job_collect` | 동일한 SchemaProvider HTTP/2 클라이언트 및 예산 원장을 통해 디스패치 |
| Python 동기 / 비동기 도구 | `@tool def` / `@tool async def` | `ng.Tool` 또는 `ng.AsyncTool` (`def execute(self, arguments) -> str`) | 두 클래스 모두 동기 `execute` 오버라이드; `AsyncTool`은 `NEOGRAPH_TOOL_THREADS` 스레드 풀에서 실행되어 GIL 해제 I/O가 중첩 |
| 네이티브 C/C++/Rust 도구 및 노드 | `ctypes` / CFFI / PyO3 커스텀 바인딩 | `ng.load_native_plugin` (`NEOGRAPH_PLUGIN_ABI_V1`, `<neograph/plugin_abi.h>`) | 할당자 도메인 격리(`release` 콜백), SHA-256 검증, 모듈 임대 정지 해제(`NATIVE_PLUGINS_AVAILABLE`) |
| MCP 도구 | `langchain-mcp-adapters` | 네이티브 `MCPClient` / `MCPTool` (`neomcp` / Python `neograph_engine.mcp`) | `ToolExecutionPolicy` 및 `SQLiteToolEffectBroker`와 정확한 `Tool*` 정체성 공유 |
| 도구 가로채기 / 정책 | 도구 래퍼 또는 도구 내부 `interrupt()` | `engine.set_tool_gate(...)` (`ToolDecision.allow/deny/interrupt`) + `ToolExecutionPolicy` | 모델에 노출하지 않고 인자를 재작성하거나 `KeyedExclusive` / `SingleFlight` 동시성 제어 적용 |

## 7. 스트리밍, 재시도, 컨텍스트 거버넌스 및 멀티 에이전트 패턴

| LangGraph 개념 | LangGraph API | NeoGraph 대응 요소 | 동작 참고사항 |
|---|---|---|---|
| 스트림 모드 | `stream_mode=["updates", "messages", "values"]` | `ng.StreamMode.UPDATES \| TOKENS \| VALUES \| EVENTS \| DEBUG` | `ng.message_stream`으로 콜백을 감싸면 LangChain 형식 메시지 청크 출력 |
| 노드별 재시도 및 폴백 | `RetryPolicy` / try-except 폴백 엣지 | `retry_policy`, `node_retry_policies`(`attempt_timeout_ms` 포함), `failure_edges`, `failure_exits` | 예외 속성(`code`, `retryable`, `public_message`)이 결정적 `failure_edges` 라우팅 구동 |
| 프롬프트 트리밍 / 요약 | `trim_messages` / `before_model` 훅 | `RuntimeTurnAssembler` + `AssemblyLayout.StableFirst` + `StrictRuntimeProfile` | 토큰 예산을 제한하면서도 KV 캐시 프리픽스 안정성을 보존 |
| 수명주기 감사 및 컴플라이언스 | 커스텀 콜백 | `HookDefinition` (`BlockingMandatory` + `FailClosed`) + `SQLiteHookJournal` | 필수 감사 Hook 실패 시 런타임 경계에서 실패 시 차단됨 |
| Supervisor / Swarm / 멀티 에이전트 | 중첩 그래프 또는 핸드오프 `Command` | 단일 Core `subgraph`/`Send` 또는 `LocalProgramHost` QuickJS `Program` (`ng.all`/`ng.race`/`ng.quorum`/`ng.spawn`) | 자식 예산, 원자적 CAS 복구, 라이브 `replace`, 자식 합성이 필요할 때 `Program` 사용 |
| 서버 / 프로토콜 어댑터 | LangGraph Server / HTTP SSE | Python `ProtocolHostAdapter` (A2A / ACP SDK), C++ 전용 `MCPServer`/`A2AServer`/`ACPServer`, `GrpcGraphClient` | HITL `input-required`와 협력적 취소를 종단 간 유지 |

## 더 읽을거리

- [핵심 개념](../../../docs/concepts.md)
- [Python 바인딩 가이드](../../../docs/python-binding.md)
- [엄격한 런타임 개입 계층](../../../docs/STRICT_RUNTIME_INTERPOSITION.md)
- [네이티브 C ABI v1 동적 플러그인 예제](../../../examples/native_plugins/README.md)
