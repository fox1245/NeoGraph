<!-- neograph-i18n: source=docs/langgraph-migration.md locale=ja source_sha256=1448b52bdadbc18a8db5f361c73a4ea804d5ce8e11b5a470a41125b023cf8ef5 -->
# LangGraph から NeoGraph への移行

**Languages:** [English](langgraph-migration.md) | [한국어](langgraph-migration.ko.md) | [日本語](langgraph-migration.ja.md) | [简体中文](langgraph-migration.zh-CN.md)

NeoGraph は、既存の Python / JavaScript 版 LangGraph アプリケーションの業務ロジックを過度に書き直すことなく移行できるよう、段階的開示（progressive-disclosure）型のエージェント Skill とモジュール別プレイブックを [`skills/langgraph-to-neograph-migration/SKILL.md`](../skills/langgraph-to-neograph-migration/SKILL.md) に用意しています。

## 移行トラックの選択

| トラック | 選ぶ基準 | リファレンスプレイブック |
|---|---|---|
| **トラック A — Python 高速移植** | Python のドメインノードやツールを維持したまま、オーケストレーション基盤だけを `neograph_engine`（`GraphEngine`、`SchemaProvider`、`SqliteCheckpointStore`/`PostgresCheckpointStore`）へ切り替える場合 | [Python 高速移植プレイブック](../skills/langgraph-to-neograph-migration/references/python-migration.md) |
| **トラック B — ネイティブ＆gRPC オフロード** | CPU/GIL ボトルネックのノード・ツールを C/C++/Rust の `NEOGRAPH_PLUGIN_ABI_V1` 共有ライブラリ（`load_native_plugin`）へ切り出すか、`RemoteGraph` 呼び出しを `neograph_engine.grpc` に置き換える場合 | [ネイティブプラグイン・gRPC・Program・WASM 移行ガイド](../skills/langgraph-to-neograph-migration/references/native-and-program-migration.md) |
| **トラック C — Program＆WASM 完全移行** | マルチエージェントの Supervisor/Swarm を永続的な QuickJS `Program`（`LocalProgramHost`）へ移す、または JS/エッジグラフを WebAssembly（`wasm/neograph.mjs`）へ移行する場合 | [ネイティブプラグイン・gRPC・Program・WASM 移行ガイド](../skills/langgraph-to-neograph-migration/references/native-and-program-migration.md) |

## 移行リソース

- [Skill エントリポイント（`SKILL.md`）](../skills/langgraph-to-neograph-migration/SKILL.md): LangGraph リポジトリを移植するコーディングエージェント向けの 5 ステップ手順。
- [概念および API マッピング](../skills/langgraph-to-neograph-migration/references/concept-mapping.md): `TypedDict`/`add_messages`、`Send`、`Command`、`interrupt()`、`BaseStore`、チェックポインター、`ToolNode`、ストリーミング、Hook、`ProgramRuntime` の 1:1 対応表。
- [落とし穴と動作同等性チェックリスト](../skills/langgraph-to-neograph-migration/references/gotchas-and-parity-checklist.md): 10 個のよくある落とし穴（`resume_if_exists`、`AsyncTool` の同期 `execute`、`resume_from(RunConfig, ...)`、`Send` 警告抑制、デタッチコピーの `ProviderControls`）と 6 項目の同等性テストマトリクス。
- [ネイティブ C ABI v1 プラグインテンプレート](../examples/native_plugins/README.md): `load_native_plugin` で読み込む C++20 および依存ゼロの Rust `cdylib` 共有ライブラリテンプレート。
