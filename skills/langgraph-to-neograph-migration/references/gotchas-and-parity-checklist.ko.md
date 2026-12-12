<!-- neograph-i18n: source=skills/langgraph-to-neograph-migration/references/gotchas-and-parity-checklist.md locale=ko source_sha256=b750848dee9584aaa4203bdeb49468303a6f43323bf1c551c0646a9847fcdeeb -->
# 마이그레이션 주요 함정 및 동작 동등성 체크리스트

**Languages:** [English](gotchas-and-parity-checklist.md) | [한국어](gotchas-and-parity-checklist.ko.md) | [日本語](gotchas-and-parity-checklist.ja.md) | [简体中文](gotchas-and-parity-checklist.zh-CN.md)

프로덕션 트래픽을 LangGraph에서 NeoGraph로 전환하기 전에 아래 10가지 동작 차이점을 점검하고 동등성 테스트 매트릭스를 실행하세요.

## 1. 자주 발생하는 마이그레이션 함정

1. **`add_messages` vs 내장 `append`(및 `provider_histories_` 네이티브 보관권):** NeoGraph의 내장 `"append"` 리듀서는 항상 배열을 단순 연결합니다. LangGraph 코드가 메시지 `id` 기준 덮어쓰기·갱신이나 `RemoveMessage(id=...)`에 의존한다면 `GraphRegistry`에 커스텀 `"add_messages"` 리듀서를 등록하거나 `ng.ChannelWrite("messages", updated_list, mode=ng.ChannelWrite.OVERWRITE)`로 채널을 교체하세요. **경계 주의:** `llm_call`이나 `tool_dispatch`가 기록하는 `"messages"` 채널은 `provider_histories_` 네이티브 재생(replay) 보관권을 가지므로 내장 `"append"`를 유지해야 합니다(메시지 딕셔너리를 합성·수정하는 커스텀 리듀서는 `"Message reducer cannot manufacture native history"` 오류를, 원자적 재생 그룹 분할은 `"Message retention split a native replay group"` 오류를 발생시킵니다). 네이티브 재생(replay) 보관권을 의도적으로 포기하는 경우가 아니라면 커스텀 리듀서나 `ChannelWrite.OVERWRITE`는 포터블 비-`llm_call` 채널에만 사용하세요.
2. **Pydantic 및 비-JSON 상태 값:** 채널에는 JSON 직렬화 가능한 값만 저장해야 합니다. `ChannelWrite`를 반환하기 전에 Pydantic 모델을 `.model_dump()`로 변환하고, 타입이 지정된 속성 조회가 필요하면 `ng.StateView` / `engine.get_state_view(thread_id, model=...)`를 사용하세요.
3. **엄격한 `schema_version: 1` 레이아웃 및 `ng.validate()` 범위:** `schema_version: 1`에서는 노드 설정 키가 중첩 `"config"`가 아니라 각 `"nodes": {"my_node": {"type": "...", ...}}` 객체 최상위에 평탄하게 놓이며, 알 수 없는 최상위/채널/엣지 키는 거부됩니다. 또한 `ng.validate(definition)`는 내장/전역 레지스트리 기준으로 검증하므로, 스코프가 지정된 `GraphRegistry(global_fallback=False)` 토폴로지는 `ng.GraphEngine.compile(..., registry=registry)`로 직접 검증해야 합니다.
4. **`RunConfig.resume_if_exists` 기본값은 `False`:** LangGraph에서는 같은 `thread_id`를 전달하면 자동으로 최신 체크포인트에서 이어서 실행됩니다. 반면 NeoGraph의 `RunConfig`는 기본값(`resume_if_exists=False`)이 새 실행이므로, 멀티턴 스레드에는 반드시 `resume_if_exists=True`를 명시하세요.
5. **`NodeInterrupt` 재진입 멱등성 및 `resume_from` 시그니처:** 노드가 `NodeInterrupt`를 발생시키면 재개 시 해당 노드가 처음부터 다시 실행됩니다. 비가역적 부작용은 선행 커밋 노드로 분리하거나 `SQLiteToolEffectBroker`로 중개하세요(바깥 `ToolGate`가 재개할 때도 `resume_value`는 `None`이 아니고 `resume_interrupt_id`만 `None`이므로 단순 `resume_value is None` 가드만으로는 부족할 수 있음). 또한 다음 세 가지를 기억하세요.
   - `input.ctx.resume_value`는 재개 스텝에서 응답 대상 노드 또는 `Send` 분기에만 전달됩니다.
   - `input.ctx.resume_interrupt_id`는 `interrupt_before` 승인 시 비어 있거나 `None`이며 `NodeInterrupt`일 때만 `interrupt_id`와 일치합니다.
   - `engine.resume(thread_id, value)`는 `thread_id: str`을 첫 인자로 받지만, `engine.resume_from(ng.RunConfig(thread_id=thread_id), checkpoint_id, value, interrupt_id=...)`는 `RunConfig`를 첫 인자로 받습니다.
6. **`AsyncTool`은 워커 스레드 풀의 동기 `def execute`를 사용:** Python `ng.AsyncTool`에 `async def execute`를 작성하지 마세요. 동기 `def execute(self, arguments) -> str`를 작성하면 런타임이 `NEOGRAPH_TOOL_THREADS` 풀에서 실행하여 GIL을 해제하는 I/O가 형제 도구 호출과 중첩됩니다. `self` 상태는 무상태이거나 스레드 안전해야 합니다.
7. **Python과 WASM 간 `Command` 매개변수 이름 차이:** Python에서는 `ng.Command(goto_node="next", updates=[ng.ChannelWrite(...)])`(`goto`/dict가 아닌 `goto_node`와 `ChannelWrite` 리스트)를 사용합니다. WASM JavaScript 노드에서는 `{ $neographResult: true, command: { goto: 'next', updates: [...] }, sends: [{ node: 'worker', input: {...} }] }` 형식을 반환합니다.
8. **`Send` 전용 노드의 도달성 경고, `BarrierStalled`, 종료 라우트:** `ng.Send`로만 도달하는 노드의 lint 경고를 없애려고 더미 정적 엣지를 추가하면 송신자 상태로 노드가 한 번 더 실행되므로 절대 추가하지 말고 `compile(..., stderr_notices=False)`를 전달하세요. `"barrier": {"wait_for": [...]}` 조인에서 `RunStatus.BarrierStalled`는 선행 노드가 조건부 분기나 실패 엣지로 조인을 우회할 때 발생하며(`E15` / `E17`), 조인 이후 경로가 `ng.END_NODE`에 연결되지 않는 경우는 별도의 매달린 노드 오류(`E9` / `E11`)에 해당하므로 두 경로를 모두 명시적으로 점검하세요.
9. **재시도, 실패 엣지, 타임아웃 및 예산:** 최상위 `retry_policy`, `node_retry_policies`(`attempt_timeout_ms`는 최상위가 아니라 반드시 `node_retry_policies.<node>` 내부에 배치; 최상위에서는 `additionalProperties: false`로 거부됨), `failure_edges`, `failure_exits`를 명시적으로 선언하고, 블로킹 Python 노드에서는 `input.ctx.cancel_token.is_cancelled()`를 폴링하세요. 실행 전체 벽시계 제한 시간은 `RunMetadata.set_timeout_ms(...)`로, 토큰 상한은 `RunConfig.model_token_budget`(또는 `ProgramRunBudget`)으로 설정합니다.
10. **분리 복사되는 `ProviderControls` 및 널 허용 `UsageCount`:** `controls.provider`, `controls.chat.reasoning`, `routing.max_price` 등은 분리된 복사본을 반환하므로 값을 수정한 뒤 속성에 다시 대입해야 적용됩니다(`controls.provider = routing`). 마찬가지로 `0`은 실제 보고된 사용량이고 `None`은 알 수 없음을 의미하므로 `count.value`를 읽기 전에 반드시 `count is not None`을 확인하세요.

## 2. 6대 동작 동등성 테스트 매트릭스

| 동등성 검증 축 | 검증 시나리오 | 통과 기준 |
|---|---|---|
| 결정적 상태 및 리듀서 | 선형·분기 경로에서 동일 입력으로 LangGraph와 NeoGraph 비교 실행 | 최종 채널 값(및 `add_messages` ID 갱신/삭제 결과) 일치 |
| 멀티턴 `thread_id` 영속성 | `SqliteCheckpointStore` / `PostgresCheckpointStore`에서 `resume_if_exists=True`로 연속 2턴 실행 후 프로세스 재시작 | 재시작 후에도 이전 턴 유지 및 2턴 상태 누적 일치 |
| HITL 인터럽트, 재개 및 `fork` | `interrupt_before`와 `NodeInterrupt` 모두 발생시켜 거부·승인 재개 후 과거 `checkpoint_id`에서 `fork` 실행 | 중단 이전 부작용 미중복, `resume_value` 스코프 정확성, 깔끔한 분기 |
| `Send` fan-out 및 배리어 조인 | N개의 격리된 `Send` 페이로드를 `"barrier": {"wait_for": [...]}`로 수렴 | 분기 간 오염 없이 N개 모두 처리 후 `__end__`로 정상 종료 |
| 오류, 재시도, 타임아웃 및 취소 | 일시적 오류, `.code` 도메인 실패(`failure_edges`), `attempt_timeout_ms`, `cancel_token.cancel()` 주입 | 지수 백오프 재시도, `failure_edges` 정상 라우팅, 타임아웃·취소 협력 종료 |
| 스트리밍 및 도구 게이트 동등성 | `message_stream`으로 `TOKENS \| UPDATES` 스트리밍 및 `ToolGate`(`allow` 재작성, `deny`, `interrupt`) 실행 | 프론트엔드 토큰 청크 일치 및 거부된 도구의 `execute` 미호출 확인 |

## 3. 전환(Cutover) 체크리스트

- [ ] `ng.validate(definition)` 오류 0건 (스코프 지정 `GraphRegistry` 토폴로지도 정상 컴파일 확인).
- [ ] 모든 자격 증명을 `ProviderRuntimeOptions`에만 보관하고 디스크립터·그래프 정의·로그에서 배제함.
- [ ] 로드하는 모든 C ABI v1 네이티브 플러그인(`NEOGRAPH_PLUGIN_ABI_V1`)에 `expected_sha256`과 `require_sha256=True`를 고정함.
- [ ] 위 6대 동등성 검증 항목을 모두 실행하여 골든 출력과의 일치를 확인함.
