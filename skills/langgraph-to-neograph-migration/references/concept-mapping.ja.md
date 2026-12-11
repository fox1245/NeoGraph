<!-- neograph-i18n: source=skills/langgraph-to-neograph-migration/references/concept-mapping.md locale=ja source_sha256=b95d98234d00e7b9a6c6810c171363d730e33c95e4e741ea87ae61d7137a2f0a -->
# LangGraph から NeoGraph への概念および API マッピング

**Languages:** [English](concept-mapping.md) | [한국어](concept-mapping.ko.md) | [日本語](concept-mapping.ja.md) | [简体中文](concept-mapping.zh-CN.md)

このリファレンスは、Python または JavaScript の LangGraph アプリケーションにおける各アーキテクチャ要素を、対応する NeoGraph Core、ネイティブプラグイン、gRPC、Program、または WebAssembly の API へ正確に対応付ける 1:1 マッピング表です。

## 1. 実行レイヤーとトラック選択

| 移行の目的 | LangGraph の構成要素 | NeoGraph の移行先 | 主な利点 |
|---|---|---|---|
| Python ワークフローの直接置き換え | `StateGraph` + Python ノード関数 | `neograph_engine.GraphEngine` (トラック A) | 既存の Python ロジックを維持したまま C++20 Pregel スーパーステップで実行 |
| 重いノード/ツールでの Python GIL 回避 | CPU/IO 負荷の高い Python ノード・C/Rust ヘルパー | `NEOGRAPH_PLUGIN_ABI_V1` + `load_native_plugin` (トラック B) | GIL 外でのネイティブ実行と SHA-256 整合性検証 |
| LangGraph Platform / `RemoteGraph` の置換 | HTTP/SDK 経由のリモートグラフ呼び出し | `neograph_engine.grpc` (`sp_grpc`, トラック B) | HTTP/2 または gRPC-Web 上の依存ゼロ gRPC クライアント |
| 永続的なマルチエージェント監督と予算制御 | Supervisor / Swarm / 長時間ループ | `LocalProgramHost` + QuickJS `Program` (トラック C) | アトミック CAS ジャーナル、リース回復、非更新型バジェット |
| サーバーレス / ブラウザ / エッジ実行 | `@langchain/langgraph` (JS/TS) | `wasm/neograph.mjs` + `sqliteStores` / `pgliteStores` (トラック C) | ホストの `fetch` を利用するインプロセス WebAssembly ランタイム |

## 2. 状態・チャネル・リデューサー

| LangGraph の概念 | LangGraph API | NeoGraph の対応要素 | 挙動の注意点 |
|---|---|---|---|
| 状態スキーマ (`TypedDict` / Pydantic) | `StateGraph(MyState)` | `schema_version: 1` 辞書の `"channels": {...}` + `StateView` | チャネルは JSON 値を保持。Pydantic 型付き読み取りには `ng.StateView` をサブクラス化 |
| 後勝ち上書きフィールド | 通常キー `count: int` | `"count": {"reducer": "overwrite"}` | デフォルトリデューサー。同一スーパーステップ内の複数書き込みはリスト/完了順で順次適用（後勝ち）され、直接 fan-out 兄弟には静的警告 `E5`、`soundness_check=True` 時には `S5` 検査が動作 |
| リスト追記 (`operator.add`) | `Annotated[list, operator.add]` | `"items": {"reducer": "append"}` | 組み込みのリスト連結リデューサー。書き込む値は JSON 配列である必要がある |
| メッセージ履歴 (`add_messages`) | `Annotated[list[AnyMessage], add_messages]` | 組み込み `append`、またはポータブルチャネル用の `GraphRegistry.register_reducer` カスタム ID マージリデューサー | `provider_histories_` のネイティブ リプレイ保護対象となる `llm_call`/`tool_dispatch` チャネルでは組み込み `append` を維持すべきであり、カスタムリデューサーでネイティブ項目を生成・書き換えることは不可 |
| メッセージ削除 / 全置換 (`RemoveMessage`) | `RemoveMessage(id=...)` | `ng.ChannelWrite("messages", updated_list, mode=ng.ChannelWrite.OVERWRITE)` | `ChannelWrite.OVERWRITE` はリデューサーを迂回してチャネル全体の値を置換（`llm_call` チャネルの `provider_histories_` ネイティブ リプレイ保護は破棄される） |
| 一時的 / ブランチ別入力 | `Send(node, payload)` | `ng.Send("target_node", {"key": val})` | `payload` は他の並列 `Send` ブランチを汚染せず独立したブランチコピーを初期化 |
| ノード内の読み取り専用状態参照 | `state["messages"]` | `input.state.get("messages")` または `input.state.get_messages()` | `run(input)` 内の `GraphState` は読み取り専用。状態更新は `ChannelWrite` を返して行う |

## 3. グラフトポロジー・ルーティング・ジョイン

| LangGraph の概念 | LangGraph API | NeoGraph の対応要素 | 挙動の注意点 |
|---|---|---|---|
| グラフビルダー | `StateGraph` + `.compile()` | `schema_version: 1` JSON/辞書 + `ng.GraphEngine.compile(...)` | コンパイル前に `ng.validate(definition)` で静的検証を実施 |
| 開始 / 終了センチネル | `START`, `END` | `ng.START_NODE` (`"__start__"`), `ng.END_NODE` (`"__end__"`) | 宣言ノード名として `"__start__"` や `"__end__"` は使用不可 |
| 静的エッジ | `builder.add_edge(a, b)` | `"edges": [{"from": "a", "to": "b"}]` | 同一ノードから静的出力エッジと条件付きエッジを混在させられない（Core は `E13`、`ProgramCompiler` は `P_CORE_E13`） |
| 条件付き分岐 | `builder.add_conditional_edges(a, fn, map)` | `"conditional_edges": [{"from": "a", "condition": "name", "routes": {...}}]` | `GraphRegistry.register_condition` に登録し、`"default"` キーでフォールバック先を指定 |
| 動的ルーティング + 状態更新 | `Command(goto=..., update=...)` | `ng.Command(goto_node=..., updates=[ng.ChannelWrite(...)])` | 引数名に注意: `goto` ではなく `goto_node`、`update` ではなく `updates` (`ChannelWrite` のリスト) |
| Map-Reduce 動的 fan-out | 条件関数から `list[Send]` を返す | `GraphNode.run` から `list[ng.Send]` (または `ng.NodeResult(sends=...)`) を返す | 静的入力エッジのない `Send` 専用ノードには `compile(..., stderr_notices=False)` を指定 |
| fan-in 同期 | 暗黙的なスーパーステップ合流 | `"barrier": {"wait_for": ["branch_a", "branch_b"]}` | 選択スロット `{"any_of": ["fast", "fallback"]}` に対応。`wait_for` 先行ノードがバリアを迂回しないよう設計し（`E15` / `BarrierStalled`）、合流後の終了経路を `ng.END_NODE` へ明示配線 |
| サブグラフノード | コンパイル済み `StateGraph` をノード追加 | ノードオブジェクトに `definition`, `input_map`, `output_map`, `persistence` を持つ `"type": "subgraph"` | `schema_version: 1` ではノード設定キーをノードオブジェクト直下にフラット配置し、`persistence` は `"legacy"`・`"per_invocation"`・`"per_thread"`・`"stateless"` を指定 |

## 4. 永続化・メモリストア・タイムトラベル

| LangGraph の概念 | LangGraph API | NeoGraph の対応要素 | 挙動の注意点 |
|---|---|---|---|
| インメモリチェックポインター | `MemorySaver()` | `ng.InMemoryCheckpointStore()` | プロセス内チェックポイントストア。WASM は `'memory'` をサポート |
| SQLite チェックポインター | `SqliteSaver` | `ng.SqliteCheckpointStore(path, durability=...)` | `CheckpointDurability.PerStep` (デフォルト `FULL`) またはオプトインの `AtBarriers` を選択。WASM は `neograph.sqliteStores` |
| PostgreSQL チェックポインター | `PostgresSaver` | `ng.PostgresCheckpointStore(conn_str, pool_size=8)` | `neograph_` スキーマ接頭辞を使用。WASM は `neograph.pgliteStores(db)` に対応 |
| リモートチェックポインター | HTTP チェックポインター / RemoteGraph | `ng.grpc.GrpcCheckpointStore(options)` | 単調増加書き込みフェンス (`supports_write_fence()`, `raise_fence(owner_scope, run_id, min_fence)`, `load_fence(owner_scope, run_id)`) に対応 |
| マルチターンスレッド継続 | `{"configurable": {"thread_id": "t1"}}` を渡す | `ng.RunConfig(thread_id="t1", input=..., resume_if_exists=True)` | `resume_if_exists` の既定値は `False` (新規開始) のため、継続会話では必ず `True` を指定 |
| スレッド横断長期メモリ | `InMemoryStore` / `BaseStore` | `ng.InMemoryStore` / `ng.Store` サブクラス + `engine.set_store(store)` | ノード内から `input.ctx.store` でアクセス (`get`, `put`, `search`, `delete_item`, `list_namespaces`) |
| 状態の参照 / 更新 / 履歴リプレイ | `get_state`, `update_state`, `get_state_history` | `engine.get_state`, `engine.get_state_view`, `engine.update_state`, `engine.get_state_history`, `engine.fork` | タイムトラベル分岐は過去の `checkpoint_id` に固定された新しい `thread_id` を生成 |

## 5. Human-in-the-Loop (HITL) と割り込み

| LangGraph の概念 | LangGraph API | NeoGraph の対応要素 | 挙動の注意点 |
|---|---|---|---|
| 静的ブレークポイント | `compile(interrupt_before=["n"])` | トップレベルの `"interrupt_before": ["n"]` / `"interrupt_after": ["n"]` | `"n"` 実行直前・直後に状態を保存して停止 |
| ノード内動的ポーズ | `answer = interrupt(payload)` | `raise ng.NodeInterrupt(payload, reason=...)` (WASM: `throw new GraphInterrupt(...)`) | 停止したノード/ブランチのみ再突入。`input.ctx.resume_value is None` で初回と再開を判別 |
| 人手の応答で再開 | `graph.invoke(Command(resume=val), config)` | `engine.resume(thread_id, val)` / `engine.resume_from(ng.RunConfig(thread_id=thread_id), ckpt_id, val, interrupt_id=...)` | `input.ctx.resume_value` は再開ステップ内の対象ノードにのみ限定配布 |
| `NodeInterrupt` と静的ゲートの区別 | ノード戻り値で暗黙処理 | `input.ctx.resume_interrupt_id` | `interrupt_before` 承認時は空または `None`、`NodeInterrupt` 時は `interrupt_id` と一致 |
| 不確実な外部副作用の停止 | 手動の冪等性実装 | `SQLiteToolEffectBroker` または `Program` の `pending_effect` + `reconcile(...)` | コミット済み副作用を再実行せずに 2 段階調整 (`Unknown` -> `Completed` / `Failed`) |

## 6. プロバイダー・エージェント・ツール・実行制御

| LangGraph の概念 | LangGraph API | NeoGraph の対応要素 | 挙動の注意点 |
|---|---|---|---|
| LLM モデルラッパー | `ChatOpenAI(...)` / `init_chat_model(...)` | `load_provider_descriptor` + `SchemaProvider` + `NodeContext` | 認証情報は記述子ファイルと分離して `ProviderRuntimeOptions` で供給 |
| モデル呼び出しノード / ReAct エージェント | `create_react_agent(model, tools)` | 組み込み `llm_call` -> 条件付き `has_tool_calls` -> `tool_dispatch` | 明示的な 2 ノードループによりツールゲート、キャッシュ、リトライを完全制御 |
| エンドポイント呼び出し (embed, rerank, speak) | カスタムラッパーノード | 組み込み `embed`, `rerank`, `moderate`, `decide`, `speak`, `transcribe`, `translate`, `image_generate`, `image_edit`, `job_submit`, `job_collect` | 同一の SchemaProvider HTTP/2 クライアントと予算台帳で実行 |
| Python 同期 / 非同期ツール | `@tool def` / `@tool async def` | `ng.Tool` または `ng.AsyncTool` (`def execute(self, arguments) -> str`) | どちらも同期の `execute` を実装。`AsyncTool` は `NEOGRAPH_TOOL_THREADS` プールで GIL 解放 I/O を並列実行 |
| ネイティブ C/C++/Rust ツール＆ノード | `ctypes` / CFFI / PyO3 バインディング | `ng.load_native_plugin` (`NEOGRAPH_PLUGIN_ABI_V1`, `<neograph/plugin_abi.h>`) | アロケータ領域分離 (`release` コールバック)、SHA-256 検証、モジュールリース管理 (`NATIVE_PLUGINS_AVAILABLE`) |
| MCP ツール | `langchain-mcp-adapters` | ネイティブ `MCPClient` / `MCPTool` (`neomcp` / Python `neograph_engine.mcp`) | `ToolExecutionPolicy` と `SQLiteToolEffectBroker` で同一の `Tool*` ID を共有 |
| ツール介入 / ポリシー | ツールラッパーやツール内 `interrupt()` | `engine.set_tool_gate(...)` (`ToolDecision.allow/deny/interrupt`) + `ToolExecutionPolicy` | モデルに見せずに引数を書き換え、さらに `KeyedExclusive` / `SingleFlight` 同時実行制御を適用 |

## 7. ストリーミング・リトライ・コンテキスト統制・マルチエージェントパターン

| LangGraph の概念 | LangGraph API | NeoGraph の対応要素 | 挙動の注意点 |
|---|---|---|---|
| ストリームモード | `stream_mode=["updates", "messages", "values"]` | `ng.StreamMode.UPDATES \| TOKENS \| VALUES \| EVENTS \| DEBUG` | `ng.message_stream` でラップすると LangChain 互換のメッセージチャンクを取得可能 |
| ノード別リトライとフォールバック | `RetryPolicy` / try-except エッジ | `retry_policy`, `node_retry_policies` (`attempt_timeout_ms` を内包), `failure_edges`, `failure_exits` | 例外属性 (`code`, `retryable`, `public_message`) に基づき決定的な `failure_edges` へ遷移 |
| プロンプト整理・要約 | `trim_messages` / `before_model` フック | `RuntimeTurnAssembler` + `AssemblyLayout.StableFirst` + `StrictRuntimeProfile` | トークン上限を守りつつ KV キャッシュのプレフィックス安定性を維持 |
| ライフサイクル監査と統制 | カスタムコールバック | `HookDefinition` (`BlockingMandatory` + `FailClosed`) + `SQLiteHookJournal` | 必須監査 Hook が失敗するとランタイム境界でフェイルクローズ |
| Supervisor / Swarm / マルチエージェント | ネストグラフやハンドオフ `Command` | 単一 Core `subgraph`/`Send` または `LocalProgramHost` QuickJS `Program` (`ng.all`/`ng.race`/`ng.quorum`/`ng.spawn`) | 子予算、アトミック CAS 復旧、ライブ `replace`、子合成が必要なら `Program` を選択 |
| サーバー / プロトコルアダプタ | LangGraph Server / HTTP SSE | Python `ProtocolHostAdapter` (A2A / ACP SDK)、C++ 専用 `MCPServer`/`A2AServer`/`ACPServer`、`GrpcGraphClient` | HITL `input-required` と協調的キャンセルをエンドツーエンドで保持 |

## 関連ドキュメント

- [基本概念](../../../docs/concepts.md)
- [Python バインディングガイド](../../../docs/python-binding.md)
- [厳密なランタイムインターポジション](../../../docs/STRICT_RUNTIME_INTERPOSITION.md)
- [ネイティブ C ABI v1 動的プラグイン例](../../../examples/native_plugins/README.md)
