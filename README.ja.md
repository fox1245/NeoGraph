<!-- neograph-i18n: source=README.md locale=ja source_sha256=0adfa05d7999dd2417f22427e6fc6499c3d19356a657dfd086970c8c468448c7 -->
# NeoGraph

[![CI](https://github.com/fox1245/NeoGraph/actions/workflows/ci.yml/badge.svg)](https://github.com/fox1245/NeoGraph/actions/workflows/ci.yml)
[![Docs](https://img.shields.io/badge/docs-Doxygen%200.18.1-blue)](https://fox1245.github.io/NeoGraph/)
[![PyPI](https://img.shields.io/pypi/v/neograph-engine)](https://pypi.org/project/neograph-engine/)
[![Python](https://img.shields.io/badge/python-3.9%E2%80%933.14-blue)](pyproject.toml)
[![C++20](https://img.shields.io/badge/C%2B%2B-20-blue)](CMakeLists.txt)
[![License: MIT](https://img.shields.io/badge/license-MIT-green)](LICENSE)

**Languages:** [English](README.md) | [한국어](README.ko.md) | [日本語](README.ja.md) | [简体中文](README.zh-CN.md)

NeoGraph `0.18.1` は、ステートフルなグラフワークフローエンジンと永続的なエージェントプログラムランタイムを提供するC++20ライブラリ（「C++向けLangGraph」）であり、オプションでPython（`3.9–3.14`）およびEmscripten WebAssemblyバインディングを利用できます。C++ヘッダー全体の詳細は、自動生成された [APIリファレンス](https://fox1245.github.io/NeoGraph/) を参照してください。

## 概要

NeoGraph は、決定的なスーパーステップによるグラフ実行（`neograph::graph`）、永続的なJavaScript／ネイティブ制御プログラム（`neograph::program`）、および型付きの外部LLMプロバイダー契約（`SchemaProvider` `0.4.8`）を明確に分離しています。

- **ステートフルなグラフ実行（`neograph::graph`）**: 型付きチャネルとリデューサー（`StableFirst` を含む）上のPregelスタイルの並列スーパーステップ、動的な `Send` ファンアウト、`Command` ルーティング、インタラプトとHITL再開、`CheckpointDurability`（`PerStep` および `AtBarriers`）、タイムトラベル再生、検証済み `NEOGRAPH_PLUGIN_ABI_V1` 動的ネイティブプラグイン（`NativePlugin` / `load_native_plugin`）を備えます。
- **永続的な Storage v3 と RefCAS**: In-Memory、SQLite（ホスト `3.35+` / Linux wheel同梱 `3.54.1`）、PostgreSQL `16+`、およびEmscripten WebAssemblyストア（`SQLite NODEFS`、`PGlite`）全体にわたり、Record Format v3エンベロープと同梱の `Zstd 1.6.0` で圧縮されたコンテンツアドレス指定の共有blob（`RefCAS`）を提供します。
- **永続的な ProgramRuntime（`neograph::program`）**: `ProgramStore` と `ProgramTransitionStore` のアトミック比較公開（CAS）、リースフェンシングと `reconnect()`、`fork()`、`GateEvaluator`、子合成ゲートウェイ（`proposal -> compile -> admit -> publish`）、`ProviderCallBroker` 通貨マイクロユニットホールド／ティア、`ProgramEventSink` アウトボックスに支えられたサンドボックス化QuickJS ES2023 `define()` + `main()` 実行（および `TrustedNative` C ABI プラグインバインディング）を提供します。
- **型付きプロバイダーとエージェントプロトコル**: `SchemaProvider` SDK `0.4.8`（インターフェースリビジョン7 / 共有ABI 7、`spna3`、`sp_grpc`）、`neojson v0.1.0`、`neomcp v0.4.0`（MCP `2025-11-25`..`2024-11-05` HTTP/stdio）、A2Aクライアント/サーバー、ACPサーバー、依存関係なしのスキーマ駆動 gRPC クライアント（`neograph::grpc_client` / `neograph_engine.grpc`）およびオプションの `libgrpc++` インバウンドサーバー、スタンドアロンAsio `1.38.2` + `cpp-httplib 0.67.0` 非同期コルーチンを統合します。
- **選択的 CI ゲーティング**: `scripts/check_ci_relevance.py` により、ドキュメントまたはパッケージメタデータのみを更新するプルリクエストでは重いネイティブ・wheel・プロトコル相互運用スイートを自動的にスキップし、ビルド・依存関係・バージョン変更時はフェイルクローズで全検証を実行します。

<a id="core-and-programruntime"></a>
## Core と ProgramRuntime

NeoGraph はグラフ状態の実行と永続的なプログラムオーケストレーションを分離し、各レイヤーが狭く検証可能な責務を担うように設計されています。プログラミングモデルの詳細は [コアコンセプト](docs/concepts.md) と [Programガイド](docs/program-guide.md) を参照してください。

| レイヤー | 名前空間 / モジュール | 主な責務 |
|---|---|---|
| **Core** | `neograph::graph` (`GraphEngine`) | コンパイル済みグラフトポロジの検証、型付きチャネルとリデューサー（`StableFirst`）、決定的スーパーステップ、`Send` / `Command`、インタラプト/再開、ステップチェックポイント（`PerStep` / `AtBarriers`）、`ProviderCallBroker`、`NativePlugin` C ABI v1 |
| **ProgramRuntime** | `neograph::program` (`ProgramHost`, QuickJS) | 承認済み `ProgramVersion` のコンパイル、QuickJS ES2023 `define()` / `main()`、アトミックCASジャーナル遷移、リースと `reconnect()`、`fork()`、`GateEvaluator`、子合成ゲートウェイ、`ProgramEventSink` |
| **Storage v3 とコーデック** | `Record Format v3`, `RefCAS`, `Zstd 1.6.0` | イミュータブルなformat-v3エンベロープ、重複排除済み `RefCAS` 共有blob、In-Memory・SQLite・PostgreSQL `16+` および WASM JS ホストアダプター（`NODEFS`、`PGlite`）でのチェックポイント/遷移永続化 |
| **プロバイダーとプロトコル** | `neograph::llm`, `mcp`, `a2a`, `acp`, `grpc` | `SchemaProvider` `0.4.8` 型付き `ProviderOutcome` 契約、OpenRouterルーティング、Responses保持、`neomcp v0.4.0` MCPクライアント/サーバー、A2A、ACP、`sp_grpc` gRPC クライアントとオプションの `libgrpc++` サーバー |

## アーキテクチャ

2枚のアーキテクチャ図は、NeoGraph `0.18.0` のモジュール構成、ストレージ/プロトコルバインディング、固定された外部依存関係、およびエンドツーエンドの `Program` 実行ライフサイクルを示しています。青緑色（Teal）はエントリー面とストレージバックエンド、青色（Blue）はCoreエンジン・基盤・リカバリコンポーネント、紫色（Purple）は `ProgramRuntime` とライフサイクル遷移、灰色（Grey）はNeoGraph外部の固定依存関係を表します。ソースは [`docs/images/architecture-map.tex`](docs/images/architecture-map.tex) です。

![NeoGraph 0.18.0 モジュール構成、実行スタック、ストレージ、外部依存](docs/images/architecture-map-1.svg)

![Program実行ライフサイクル：アドミッション、実行、遷移、子合成、リカバリ](docs/images/architecture-map-2.svg)

## クイックスタート

### C++20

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

### Python

Python `3.9–3.14` 環境ではビルド済みwheelをインストールするかソースからビルドできます（`pydantic>=2.0`、`certifi>=2026.10.19`）。型付きプロバイダー、グラフ、`LocalProgramHost` の詳細は [Pythonバインディングガイド](docs/python-binding.md) を参照してください。

```python
import neograph_engine as ng


@ng.node("double")
def double(state):
    return [ng.ChannelWrite("doubled", state.get("seed") * 2)]


definition = {
    "schema_version": ng.TOPOLOGY_SCHEMA_VERSION,
    "name": "minimal",
    "channels": {
        "seed": {"reducer": "overwrite"},
        "doubled": {"reducer": "overwrite"},
    },
    "nodes": {"double": {"type": "double"}},
    "edges": [
        {"from": ng.START_NODE, "to": "double"},
        {"from": "double", "to": ng.END_NODE},
    ],
}

engine = ng.GraphEngine.compile(definition, ng.NodeContext())
result = engine.run(ng.RunConfig(thread_id="t1", input={"seed": 21}))

print("doubled =", result.output["channels"]["doubled"]["value"])
print("trace:  ", result.execution_trace)
```

<a id="build-and-run"></a>
## ビルドと実行

NeoGraph には CMake `3.20+`、C++20コンパイラー、スタンドアロンAsio（`1.38.2` 同梱）、`yyjson`（同梱）、`libcurl`（MCPクライアント有効時は `8.5.0+`、`SchemaProvider` SDKソースビルド時は `7.88+`）、およびフルHTTPS/非同期/A2A/ACP構成用の OpenSSL 3 が必要です。

```bash
cmake -S . -B build -DNEOGRAPH_BUILD_TESTS=ON
cmake --build build -j
ctest --test-dir build --output-on-failure
```

固定されたGitHubアーカイブを取得しないエアギャップ／オフライン環境では、あらかじめ `SchemaProvider`（`0.4.8`）を `$SDK_PREFIX` にインストールし、`neojson`（`v0.1.0`）と `neomcp`（`v0.4.0`）のローカルチェックアウトを指定します。

```bash
cmake -S . -B build \
  -DCMAKE_PREFIX_PATH="$SDK_PREFIX" \
  -DNEOGRAPH_FETCH_SCHEMAPROVIDER=OFF \
  -DNEOGRAPH_NEOJSON_SOURCE_DIR=/path/to/neojson \
  -DNEOGRAPH_FETCH_NEOJSON=OFF \
  -DNEOGRAPH_NEOMCP_SOURCE_DIR=/path/to/neomcp \
  -DNEOGRAPH_FETCH_NEOMCP=OFF \
  -DNEOGRAPH_BUILD_PYBIND=ON
cmake --build build -j
```

主な CMake 設定オプション（`CMakeLists.txt` および `cmake/*.cmake`）:

| オプション | 既定値 | 説明 |
|---|---|---|
| `NEOGRAPH_BUILD_ASYNC` | `ON` | `neograph::async`（Asio/SSL HTTP、HTTPS、WebSocket、SSEクライアント）をビルド |
| `NEOGRAPH_BUILD_PROGRAM` | `OFF` | オプションの `neograph::program`（`ProgramRuntime`、QuickJS ES2023ホスト）をビルド |
| `NEOGRAPH_BUILD_QUICKJS_CONTROL` | `OFF` | `NEOGRAPH_BUILD_PROGRAM=ON` 時にQuickJSランタイム制御バインディングを有効化 |
| `NEOGRAPH_BUILD_ZSTD` | `OFF`（`NEOGRAPH_BUILD_PROGRAM` に連動） | `NEOGRAPH_BUILD_PROGRAM=ON` 時にストレージv3 / RefCAS用の同梱 `Zstd 1.6.0` ターゲットをビルド |
| `NEOGRAPH_BUILD_WASM` / `NEOGRAPH_BUILD_WASM_JS` | `OFF` / `OFF` | Emscripten WebAssemblyターゲットとJSホストモジュール（`NODEFS`、`PGlite`）をビルド |
| `NEOGRAPH_BUILD_LLM` | `ON` | `neograph::llm`（`SchemaProvider`、`Agent`）をビルド |
| `NEOGRAPH_BUILD_MCP_CLIENT` / `NEOGRAPH_BUILD_MCP_SERVER` | `ON` / `ON` | `neomcp` ベースのMCPクライアント（`libcurl 8.5+`）およびローカルMCPサーバーをビルド |
| `NEOGRAPH_BUILD_A2A` / `NEOGRAPH_BUILD_ACP` | `ON` / `ON` | `neograph::a2a` および `neograph::acp` プロトコルアダプターとサーバーをビルド |
| `NEOGRAPH_BUILD_POSTGRES` / `NEOGRAPH_BUILD_SQLITE` | `ON` / `ON` | PostgreSQL `16+`（`libpq`）および SQLite `3.35+` 永続ストアを有効化 |
| `NEOGRAPH_BUILD_PYBIND` / `NEOGRAPH_BUILD_GRPC_CLIENT` / `NEOGRAPH_BUILD_GRPC` | `OFF` / `ON` / `OFF` | `pybind11 3.1.0` Pythonモジュール、依存関係なしの `sp_grpc` gRPCクライアント、およびオプションの `libgrpc++` gRPCサーバーをビルド |
| `NEOGRAPH_FETCH_SCHEMAPROVIDER` / `_NEOJSON` / `_NEOMCP` | `ON` | 明示的な `*_SOURCE_DIR` / `find_package` がない場合にリビジョン固定アーカイブを取得 |

リポジトリには、`--work-dir` と `--jobs` を明示してローカルおよびCI検証ゲートを実行できる [scripts/verify_ci.py](scripts/verify_ci.py) も用意されています。

```bash
python3 scripts/verify_ci.py native-linux --work-dir build-ci --jobs auto
```

| プロファイル | 範囲と説明 |
|---|---|
| `native-linux` / `native-posix` / `native-windows` | 対象ホストOS向けのフルネイティブ構成、ビルド、およびCTestスイート |
| `asan` / `tsan` / `msvc-asan` | Address/Undefined/LeakSanitizer、ThreadSanitizer、MSVC ASanの検証境界 |
| `install` | インストール済みCMakeパッケージコンシューマー検査（`--core-only`、`--program`、`--shared`、`--quickjs`） |
| `sdist` / `wheel` / `runtime-archive` | Pythonソース配布物（`--release-tag v<version>`）、`cibuildwheel` Python 3.9–3.14ビルド、およびスタンドアロンネイティブランタイムアーカイブ |
| `benchmark` / `bench-ab` / `quickjs-performance` | マイクロベンチマーク、`--base <ref>` に対する交互A/B比較、QuickJSゲート。[CIの性能ゲート](benchmarks/README.md#ci-performance-gates)を参照 |
| `grpc` / `fuzz` | オプションのgRPC GraphEngineサービス契約スイートおよびClang libFuzzerターゲット |

<a id="build-configuration-and-further-reading"></a>
## ビルド設定と参考資料

| 資料 | 用途 |
|---|---|
| [Doxygen C++ API リファレンス](https://fox1245.github.io/NeoGraph/) | GitHub Pagesで公開されている自動生成C++ヘッダーリファレンス |
| [docs/README.md](docs/README.md) | アーキテクチャ、プロトコル、リファレンス、運用ドキュメントの一覧 |
| [docs/concepts.md](docs/concepts.md) | Coreチャネル、リデューサー、エッジ、`Send`、`Command`、チェックポイント |
| [docs/langgraph-migration.md](docs/langgraph-migration.md) | LangGraph-to-NeoGraphマイグレーションガイドと段階的開示エージェント `Skill` |
| [docs/program-guide.md](docs/program-guide.md) | QuickJS ES2023 Program、遷移、リース、fork、リカバリ |
| [docs/python-binding.md](docs/python-binding.md) | Python `SchemaProvider`、型付きメッセージ、`GraphEngine`、`LocalProgramHost` |
| [docs/mcp.md](docs/mcp.md) | MCPクライアント/サーバー構成、ネゴシエートされたリビジョン、適合性検証 |
| [docs/a2a.md](docs/a2a.md) | Agent-to-Agent（A2A）クライアント、サーバー、協調ガイド |
| [docs/acp.md](docs/acp.md) | Agent Client Protocol（ACP）サーバーとHTTPトランスポート |
| [docs/ASYNC_GUIDE.md](docs/ASYNC_GUIDE.md) | C++20コルーチンとスタンドアロンAsio実行の内部仕様 |
| [CustomNodeLoader](examples/custom_nodes/swappable_plugins/README.md) | カスタムノード SDK とプラグインの切り替え |
| [docs/ABI_POLICY.md](docs/ABI_POLICY.md) | ABI互換性、共有ライブラリ世代、プラットフォーム対応範囲 |
| [docs/troubleshooting.md](docs/troubleshooting.md) | オフラインCMakeフラグ、プラットフォーム/WASM範囲、ランタイム診断 |
| [examples/README.md](examples/README.md) | C++サンプルプログラム一覧 |
| [examples/native_plugins/README.md](examples/native_plugins/README.md) | ネイティブ C ABI v1 動的プラグインテンプレート（C++、Rust `cdylib`） |
| [bindings/python/examples/README.md](bindings/python/examples/README.md) | Pythonの型付きプロバイダー、グラフ、クックブックサンプル |
| [benchmarks/README.md](benchmarks/README.md) | ベンチマークスイート、A/Bゲート手法、ランナー校正 |
| [CHANGELOG.md](CHANGELOG.md) | リリース履歴と変更ログ |

## 免責事項

**ご利用はすべて利用者自身の責任において行ってください。** NeoGraph は、すべての瑕疵を含め **「現状のまま（AS IS）」** かつ **「提供可能な範囲で（AS AVAILABLE）」** 提供されます。NeoGraph（同梱されたサードパーティ製コードおよび外部依存関係を含みます）をダウンロード、コンパイル、インストール、組み込み、設定、実行、改変、配布、または運用することにより、**その使用から生じるあらゆるリスクおよび結果について、利用者が単独かつ全面的な責任を負うこと**に同意したものとみなされます。

- **無保証**: 商品性、特定目的への適合性、権原、非侵害、正確性、信頼性、安全性、継続的可用性、および欠陥・脆弱性の不存在に関する保証を含め、明示・黙示・法定を問わず一切の保証を行いません。
- **責任の全面免除**: 適用法令で許容される最大限の範囲において、作者・著作権者・コントリビューターは、契約、不法行為、過失、無過失責任その他のいかなる法理に基づく場合であっても、また損害発生の可能性について事前に通知されていた場合であっても、データの喪失・破損、チェックポイントやデータベースの損失、サービス停止、セキュリティ侵害、意図しないまたは不正な操作、金銭的損失、逸失利益、第三者からの請求を含む一切の直接的・間接的・付随的・特別・懲罰的・結果的損害について何ら責任を負いません。
- **AI ワークフロー・組み込み実行・外部連携**: モデル／LLM の出力、ハルシネーションや意図しない挙動、プロンプトインジェクションへの露出、自律的なツール呼び出し（MCP、A2A、ACP、gRPC、HTTP、ホストコールバックを含みます）、組み込みコードやスクリプトの実行（Program ソース、QuickJS、WebAssembly）、サンドボックス化、シークレット・認証情報の管理、バックアップ、およびネットワーク公開については、すべて利用者が単独で責任を負います。
- **第三者料金およびベストエフォート制限**: NeoGraph の実行に伴い発生する API、トークン、計算資源、ストレージ、通信、またはクラウドプロバイダーの料金は、すべて利用者の負担となります。ランタイム予算、ステップ上限、タイムアウト、および各種ガードはベストエフォートの工学的制御であり、課金上限やセキュリティ保証ではありません。
- **高リスク用途の除外**: NeoGraph は 1.0 未満（pre-1.0）のソフトウェアであり、障害が死亡・人身傷害・重大な財産または環境被害・規制違反につながり得るセーフティクリティカル、医療、生命維持、航空、原子力、自律物理制御、金融取引・決済、法務その他の高リスク・規制対象環境向けに設計・監査・認証されていません。
- **サポート義務の不存在と法令遵守**: 作者およびコントリビューターは、保守、サポート、アップデート、パッチ、またはセキュリティ修正を提供する義務を負いません。導入前の独立したテスト、セキュリティ監査、ならびに適用されるすべての法令・規制および第三者サービス利用規約の遵守は、すべて利用者の責任です。

本免責事項のいかなる規定も、強行法規により免除または制限できない責任を免除するものではありません。本記載は [LICENSE](LICENSE) の MIT ライセンスを補完するものであり、同ライセンスで付与される権利を変更または制限するものではありません。翻訳版と英語版または [LICENSE](LICENSE) の間に相違がある場合は、英語版および [LICENSE](LICENSE) が優先されます。

## ライセンス

MIT です。[LICENSE](LICENSE) を参照してください。サードパーティの通知は [THIRD_PARTY_LICENSES.md](THIRD_PARTY_LICENSES.md) にあります。
