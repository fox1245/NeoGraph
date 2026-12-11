<!-- neograph-i18n: source=skills/langgraph-to-neograph-migration/references/gotchas-and-parity-checklist.md locale=ja source_sha256=b750848dee9584aaa4203bdeb49468303a6f43323bf1c551c0646a9847fcdeeb -->
# 移行時の落とし穴と動作同等性チェックリスト

**Languages:** [English](gotchas-and-parity-checklist.md) | [한국어](gotchas-and-parity-checklist.ko.md) | [日本語](gotchas-and-parity-checklist.ja.md) | [简体中文](gotchas-and-parity-checklist.zh-CN.md)

本番トラフィックを LangGraph から NeoGraph へ切り替える前に、以下の 10 個の挙動の違いを点検し、動作同等性テストマトリクスを実行してください。

## 1. よくある移行の落とし穴

1. **`add_messages` と組み込み `append`（および `provider_histories_` ネイティブ保護）:** NeoGraph の組み込み `"append"` リデューサーは常に配列を単純連結します。メッセージ `id` による上書き更新や `RemoveMessage(id=...)` に依存している場合は、`GraphRegistry` にカスタム `"add_messages"` リデューサーを登録するか、`ng.ChannelWrite("messages", updated_list, mode=ng.ChannelWrite.OVERWRITE)` でチャネルを置換してください。**境界に注意:** `llm_call` や `tool_dispatch` が書き込む `"messages"` チャネルは `provider_histories_` のネイティブ リプレイ保護を保持するため組み込み `"append"` を維持する必要があります（メッセージ辞書を新規作成・編集するカスタムリデューサーは `"Message reducer cannot manufacture native history"`、原子的リプレイグループの分割は `"Message retention split a native replay group"` を送出します）。ネイティブ リプレイ保護を意図的に破棄しない限り、カスタムリデューサーと `ChannelWrite.OVERWRITE` はポータブルな非 `llm_call` チャネルに限定してください。
2. **Pydantic モデルと非 JSON の状態値:** チャネルには JSON シリアライズ可能な値のみを格納する必要があります。`ChannelWrite` を返す前に `.model_dump()` 等で辞書化し、型付き属性アクセスには `ng.StateView` / `engine.get_state_view(thread_id, model=...)` を使用してください。
3. **厳格な `schema_version: 1` レイアウトと `ng.validate()` の適用範囲:** `schema_version: 1` ではノード設定キーをネストした `"config"` ではなく各 `"nodes": {"my_node": {"type": "...", ...}}` オブジェクト直下にフラット配置し、未知のトップレベル・チャネル・エッジキーは拒否されます。また `ng.validate(definition)` は組み込み/グローバルレジストリのみを参照するため、スコープ限定 `GraphRegistry(global_fallback=False)` のトポロジーは `ng.GraphEngine.compile(..., registry=registry)` で検証します。
4. **`RunConfig.resume_if_exists` の既定値は `False`:** LangGraph では同じ `thread_id` を渡すと最新チェックポイントから自動継続しますが、NeoGraph の `RunConfig` は既定（`resume_if_exists=False`）では毎回新規開始します。マルチターン会話では明示的に `resume_if_exists=True` を指定してください。
5. **`NodeInterrupt` 再突入時の冪等性と `resume_from` の引数順:** `NodeInterrupt` を送出すると再開時に同じノードが先頭から再実行されます。不可逆な副作用は先行するコミット済みノードへ分離するか `SQLiteToolEffectBroker` 経由で仲介してください（外側の `ToolGate` が再開する際も `resume_value` は非 `None` かつ `resume_interrupt_id` が `None` となるため、単純な `resume_value is None` ガードだけでは不十分な場合があります）。また以下の 3 点に注意してください。
   - `input.ctx.resume_value` は再開ステップで応答対象となったノードまたは `Send` ブランチにのみ渡されます。
   - `input.ctx.resume_interrupt_id` は `interrupt_before` 承認時は空/`None` であり、`NodeInterrupt` の場合のみ `interrupt_id` と一致します。
   - `engine.resume(thread_id, value)` は第 1 引数に `thread_id: str` を取る一方、`engine.resume_from(ng.RunConfig(thread_id=thread_id), checkpoint_id, value, interrupt_id=...)` は第 1 引数に `RunConfig` を取ります。
6. **`AsyncTool` はワーカースレッドプール上の同期 `def execute` を用いる:** Python の `ng.AsyncTool` に `async def execute` を書かないでください。同期の `def execute(self, arguments) -> str` を実装するとランタイムが `NEOGRAPH_TOOL_THREADS` プールで実行し、GIL を解放する I/O が並列に重なります。`self` はステートレスまたはスレッドセーフに保ってください。
7. **Python と WASM で異なる `Command` 引数名:** Python では `ng.Command(goto_node="next", updates=[ng.ChannelWrite(...)])`（`goto` や辞書ではなく `goto_node` と `ChannelWrite` リスト）を使います。WASM JavaScript ノードでは `{ $neographResult: true, command: { goto: 'next', updates: [...] }, sends: [{ node: 'worker', input: {...} }] }` 形式を返します。
8. **`Send` 専用ノードの到達性警告、`BarrierStalled`、終了ルート:** `ng.Send` のみで到達するノードの警告を消すためにダミーの静的エッジを追加すると、送信元の状態でノードが余計に 1 回起動されるため追加しないでください。代わりに `compile(..., stderr_notices=False)` を指定します。`"barrier": {"wait_for": [...]}` 合流での `RunStatus.BarrierStalled` は、先行ノードが条件分岐や失敗エッジでジョインを迂回できる場合に発生します（`E15` / `E17`）。一方、ジョイン後のルートを `ng.END_NODE` へ繋ぎ忘れると未接続ノードエラー（`E9` / `E11`）になるため両方を確認してください。
9. **リトライ・失敗エッジ・タイムアウト・予算:** トップレベルに `retry_policy`、`node_retry_policies`（`attempt_timeout_ms` はトップレベルではなく `node_retry_policies.<node>` の内部に記述。トップレベルでは `additionalProperties: false` により拒否されます）、`failure_edges`、`failure_exits` を明示宣言し、ブロッキングする Python ノードでは `input.ctx.cancel_token.is_cancelled()` をポーリングしてください。実行全体のウォールタイム上限は `RunMetadata.set_timeout_ms(...)`、モデルトークン上限は `RunConfig.model_token_budget`（または `ProgramRunBudget`）で設定します。
10. **デタッチコピーを返す `ProviderControls` と NULL 許容の `UsageCount`:** `controls.provider`、`controls.chat.reasoning`、`routing.max_price` などは切り離されたコピーを返すため、編集後にプロパティへ再代入（`controls.provider = routing`）して反映させます。同様に `0` は報告された使用量、`None` は不明を意味するため、`count.value` を読む前に必ず `count is not None` を確認してください。

## 2. 6 つの動作同等性テストマトリクス

| 検証軸 | テストシナリオ | 合格基準 |
|---|---|---|
| 決定的な状態とリデューサー | 線形・条件分岐ルートで同一入力を LangGraph と NeoGraph に投入 | 最終チャネル値（および `add_messages` の ID 更新/削除結果）が一致 |
| マルチターン `thread_id` 永続性 | `SqliteCheckpointStore` / `PostgresCheckpointStore` 上で `resume_if_exists=True` を用いて連続 2 ターン実行しプロセス再起動 | 再起動後も履歴が保持され、2 ターン目の状態遷移が一致 |
| HITL 割り込み・再開・`fork` | `interrupt_before` と `NodeInterrupt` の双方を発生させ、拒否/承認再開および過去 `checkpoint_id` からの `fork` を実行 | 割り込み前の副作用が二重実行されず、`resume_value` スコープと分岐が正確 |
| `Send` fan-out とバリア合流 | 独立した N 個の `Send` ペイロードを `"barrier": {"wait_for": [...]}` で合流 | ブランチ間汚染なく全 N 件を処理し、`__end__` で完了 |
| エラー・リトライ・タイムアウト・キャンセル | 一時的エラー、`.code` ドメイン失敗（`failure_edges`）、`attempt_timeout_ms`、`cancel_token.cancel()` を注入 | バックオフリトライ、`failure_edges` ルーティング、タイムアウト/協調キャンセルが仕様通り動作 |
| ストリーミングとツールゲート互換性 | `message_stream` による `TOKENS \| UPDATES` ストリームと `ToolGate`（`allow` 引数書換、`deny`、`interrupt`）を実行 | フロントエンド受信チャンクが一致し、拒否ツールで `execute` が呼ばれない |

## 3. 切り替え（Cutover）チェックリスト

- [ ] `ng.validate(definition)` がエラー 0 件（スコープ限定 `GraphRegistry` もコンパイル成功）。
- [ ] 全認証情報を `ProviderRuntimeOptions` のみに保持し、記述子・グラフ定義・ログに含めていない。
- [ ] 読み込むすべての C ABI v1 ネイティブプラグイン（`NEOGRAPH_PLUGIN_ABI_V1`）で `expected_sha256` と `require_sha256=True` を固定済み。
- [ ] 上記 6 つの同等性検証項目をすべて実行し、ゴールデン出力との一致を確認済み。
