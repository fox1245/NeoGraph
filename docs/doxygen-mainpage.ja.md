<!-- neograph-i18n: source=docs/doxygen-mainpage.md locale=ja source_sha256=b9ddabff3df6d7aa6a0ade4d8bcc2dd3e5042332191c70fd7fe024f56148207a -->
# NeoGraph C++ APIリファレンス {#mainpage}

**Languages:** [English](doxygen-mainpage.md) | [한국어](doxygen-mainpage.ko.md) | [日本語](doxygen-mainpage.ja.md) | [简体中文](doxygen-mainpage.zh-CN.md)

NeoGraph `0.18.0` は、ステートフルなグラフワークフローと永続的なエージェントプログラムランタイムを備えたC++20ライブラリ（「C++向けLangGraph」）であり、オプションでPython（`3.9–3.14`）およびEmscripten WebAssemblyバインディングを利用できます。このサイトは、`include/neograph/` にある公開C++ヘッダーから**自動生成されたリファレンス**です。

## 最初に読むもの

NeoGraphを初めて使う方は、**先に解説のドキュメントを読んでください**。この自動生成のリファレンスは、探したいものが分かっているときに、クラスのシグネチャを調べるためのものです。

| 知りたいこと | 参照先 |
|---|---|
| NeoGraphの概要、アーキテクチャ、ビルド構成 | [README](https://github.com/fox1245/NeoGraph#readme) |
| 考え方 — Coreのチャネル、リデューサー、エッジ、`Send`、`Command` | [コアコンセプト](https://github.com/fox1245/NeoGraph/blob/master/docs/concepts.md) |
| LangGraph からの移行（Python、JS/WASM、C ABI プラグイン、gRPC） | [LangGraph マイグレーションガイド](https://github.com/fox1245/NeoGraph/blob/master/docs/langgraph-migration.md) |
| 永続的なQuickJS Program、遷移、リース、fork、リプレイ | [Programガイド](https://github.com/fox1245/NeoGraph/blob/master/docs/program-guide.md) |
| Pythonバインディング（`SchemaProvider`、`Graph`、`LocalProgramHost`） | [Pythonバインディングガイド](https://github.com/fox1245/NeoGraph/blob/master/docs/python-binding.md) |
| MCP、A2A、ACPプロトコル連携 | [MCPガイド](https://github.com/fox1245/NeoGraph/blob/master/docs/mcp.md) |
| 症状別のトラブルシューティングと依存関係の設定 | [トラブルシューティング](https://github.com/fox1245/NeoGraph/blob/master/docs/troubleshooting.md) |
| C++のサンプル（検証結果は別に報告） | [examples/](https://github.com/fox1245/NeoGraph/tree/master/examples) |
| Pythonの型付きプロバイダーとグラフのサンプル | [bindings/python/examples/](https://github.com/fox1245/NeoGraph/tree/master/bindings/python/examples) |
| 非同期／コルーチンの内部 | [ASYNC_GUIDE](https://github.com/fox1245/NeoGraph/blob/master/docs/ASYNC_GUIDE.md) |

## アーキテクチャ

モジュール構成、ストレージバックエンド（Record Format v3 + `RefCAS` + 同梱の `Zstd 1.6.0`）、外部依存（`SchemaProvider` 0.4.8、`neojson` v0.1.0、`neomcp` v0.4.0）、および永続的な `Program` ライフサイクル（[TikZソース](https://github.com/fox1245/NeoGraph/blob/master/docs/images/architecture-map.tex)）：

![NeoGraph 0.18.0 モジュール構成、実行スタック、ストレージ、外部依存](images/architecture-map-1.svg)

![Program実行ライフサイクル：アドミッション、実行、遷移、子合成、リカバリ](images/architecture-map-2.svg)

## トップレベルのヘッダー

便利なヘッダーを1つインクルードすると、コアとグラフエンジンのAPI全体が読み込まれます。

```cpp
#include <neograph/neograph.h>

using namespace neograph;
using namespace neograph::graph;
```

サブ名前空間は次のとおりです。

- `neograph`                  — 基盤となる型（`Provider`、`Tool`、`ChatMessage`、`NativePlugin` / `NEOGRAPH_PLUGIN_ABI_V1`、フック、strictランタイム、テナントストア）
- `neograph::graph`           — `GraphEngine`、チャネル/リデューサー（`StableFirst`）、ノード、チェックポイント、`ProviderCallBroker`
- `neograph::program`         — QuickJS ES2023 `ProgramRuntime`、`ProgramStore`、`ProgramTransitionStore`、`GateEvaluator`、子合成
- `neograph::llm`             — `SchemaProvider`、`Agent`、型付きSDKランタイム
- `neograph::mcp`             — Model Context Protocolクライアントおよびサーバー（HTTP/stdio）
- `neograph::harness`         — Harness契約プリミティブ
- `neograph::a2a`             — Agent-to-Agent（A2A）クライアント、サーバー、協調アダプター
- `neograph::acp`             — Agent Client Protocol（ACP）サーバーおよびHTTPトランスポート
- `neograph::grpc`            — 依存関係なしの `SchemaProvider::grpc` クライアント（`neograph::grpc_client`: `GrpcGraphClient`、`GrpcRemoteTool`、`GrpcTool`、`GrpcCheckpointStore`）およびオプションの `libgrpc++` インバウンドサーバー（`GraphService`、`ToolService`）
- `neograph::async`           — コルーチンおよびスタンドアロンAsio `io_context` HTTP/HTTPS/WS/SSE基盤
- `neograph::observability`   — トレーシング、メトリクス、ランタイムイベントsink
- `neograph::tenant`          — テナント単位の分離とリソース会計
- `neograph::history`         — 実行履歴クエリとタイムライン射影
- `neograph::research`        — エビデンス台帳およびSQLiteリサーチストア
- `neograph::util`            — 並行処理プリミティブ（`request_queue`、リクエストバッチング）
- `neograph::provider_codec`  — 型付き `ProviderOutcome` シリアライズヘルパー

## 最初のプログラム

```cpp
#include <neograph/llm/schema_provider.h>
#include <neograph/types.h>

sp::runtime::Result first_call(
    sp::descriptor::ValidatedDescriptor descriptor, sp::runtime::Options options,
    std::string model) {
    neograph::llm::SchemaProvider provider(
        std::move(descriptor), std::move(options), {});
    std::vector<sp::Message> history{
        {.role = sp::Role::User, .parts = {sp::Text{"hi"}}}};
    auto request = neograph::make_provider_request(
        provider, std::move(model), std::move(history));
    auto prepared = provider.prepare(std::move(request));
    return provider.dispatch(std::move(prepared));
}
```

`SchemaProvider` は、admission済みの `sp::descriptor::ValidatedDescriptor`、`sp::runtime::Options`、省略可能な `SchemaProvider::Defaults` を受け取ります。ディスクリプターの読み込みは、closedでバージョン付きのデータのadmissionです。リクエストとレスポンスのインタープリターでも、任意のプリミティブのレジストリでもありません。認証情報は、公開されるディスクリプターのファイルではなく、ランタイムオプションに置きます。Defaultsに含まれるのは、型付きのOpenRouterルーティングと、Responsesの保持（`responses_store`）だけです。後者が有効なのは、Responsesに対してだけです。ホスト型のOpenRouterのルーティング、保持、JSONフォーマットは、引き続き、宣言する型付きのコントロールです。Images、Veo、Decisionsは、NeoGraphの別の型付きクライアントと、別の認可を使います。SDKのchatのグラントを引き継ぐことはありません。

プロバイダー呼び出しが返すのは `sp::runtime::Result` です。これは、変更できない、所有権付きの `std::shared_ptr<const sp::Outcome>` で、`sp::Completion` または `sp::Failure` を含みます。表示用のテキストだけでなく、結果の全体を保持してください。順序付きのメッセージとパート、保持されているネイティブな継続とファミリーが提供するワイヤーのエビデンス、順序付きのrawの観測、停止のエビデンス、本物の試行メタデータは、呼び出しが終わった後も、クライアントが破棄された後も残ります。使用量カウンターは、エビデンス、ステージ、品質を伴う、null許容の `uint64_t` の値です。値がないのは「不明」を意味し、ゼロではありません。失敗は、元の部分的な結果を保持します。`ProviderFailure::outcome()` と `ProviderObserverError::outcome()` は、その結果を保持します。後者は、オブザーバーの例外も `cause()` に保持します。

ワイヤーのエビデンスは、ファミリーが提供する省略可能なものです。`sp::Completion::wire_envelope` はnullになることがあります（Pythonでは `ProviderCompletion.wire_envelope` が `None`）。バッファ型のChatは、現在、レスポンス全体のJSONを `raw_events` に `RawWire` として保持します。`type == "chat.completion"` で、文書は `payload` にあります。`wire_envelope` はnullのままです。エビデンスは、ファミリーが保持している場所から読んでください。代わりのエンベロープが捏造されることはありません。ネイティブな継続とrawバッファは、保護されたエビデンスのままで、トレースのペイロードには含まれません。

これは0.16以前のAPIからのソースおよびバイナリ互換性を壊す変更です。すべてのC++コンシューマーとカスタムプロバイダーを、対応する新しいヘッダーとライブラリで再コンパイルしてください。`CompletionParams`、`ChatCompletion`、`CompletionProvider`、`OpenAIProvider`、`RateLimitedProvider`、`SchemaPrimitiveRegistry`、ディスクリプターのインタープリター、ResponsesのWebSocket経路は削除されました。エイリアスも互換用のブリッジもありません。固定のSDK対象は `0.4.8` alpha（インターフェースリビジョン7 / 共有ABI 7、`spna3`、`sp_grpc`、アウトオブラインcapabilityチェック）です。alphaは安定したAPIの約束ではありません。

Pythonでは、`SchemaProvider(ValidatedDescriptor, ProviderRuntimeOptions, SchemaProviderDefaults)` と `make_provider_request` を、型付きの `ProviderMessage` パートとともに使います。`prepare` は `PreparedProviderRequest` を返し、`dispatch` はそれを1回だけ消費します。`invoke` は、リクエストの準備とディスパッチをまとめて行います。`ProviderOutcome` は、変更できないcompletion／failure／partialのビューを保持し、不明な使用量は `None` になります。グラフの `ChatMessage` は別の便宜的な型で、プロバイダーのメッセージの別名ではありません。ブロックするプロバイダー呼び出しはGILを解放するので、Pythonの非同期の呼び出し側は `asyncio.to_thread` を使えます。コンストラクター、エラー、制約については、[`Pythonバインディングガイド`](https://github.com/fox1245/NeoGraph/blob/master/docs/python-binding.md)を参照してください。

本物の結果が存在するのに、効果の後の会計処理や、最終レシートの永続化が失敗した場合、`ProviderDispatchOutcomePersistenceError` は、元の変更できない結果を `outcome()` に、元の永続化の例外を `cause()` に保持します。配送にも失敗していた場合は、`delivery_error()` が元のオブザーバーの例外を保持します。永続化に成功した後でオブザーバーが失敗した場合は、その元のオブザーバーの例外が、そのまま再送出されます。不明な、または結果のないトランスポートの失敗では、結果が捏造されることはありません。

## リファレンスの索引

サイドバーのクラス一覧、ファイル一覧、名前空間一覧は、`include/neograph/` にあるヘッダーから自動生成されています。最も使いやすい入口は、[クラス一覧](annotated.html)です。

## ソース

プロジェクトのホーム：<https://github.com/fox1245/NeoGraph>

ライセンス：MIT。
