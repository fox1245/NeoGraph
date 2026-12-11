<!-- neograph-i18n: source=examples/native_plugins/README.md locale=ja source_sha256=03a58adafa20def02107382b6e5ece98f4666e1af42df2f81dd9879f6e88345e -->
# ネイティブ C ABI v1 動的プラグインの例

**Languages:** [English](README.md) | [한국어](README.ko.md) | [日本語](README.ja.md) | [简体中文](README.zh-CN.md)

NeoGraph `v0.18.0+` では、Python および C++ ホストが `neograph::NativePlugin::load()`（C++）または `neograph_engine.load_native_plugin()`（Python）を通じて、C、C++、Rust、その他の任意の C-ABI 言語でコンパイルされた動的共有ライブラリ（`.so` / `.dylib` / `.dll`）を読み込めます。

契約は `<neograph/plugin_abi.h>`（`NEOGRAPH_PLUGIN_ABI_V1`）に定義されており、単一シンボル `neograph_plugin_entry_v1` をエクスポートします。プラグインは NeoGraph の C++ 内部実装にリンクしたりアロケータドメインを共有したりせず、プラグイン側が所有するすべてのバイトバッファは独自の `release` コールバックを伴います。

このディレクトリには、独立した `main()` バイナリではなくロード可能なライブラリを生成するため番号を振っていない、スタンドアロン共有ライブラリテンプレートが含まれています。

- [`cpp_plugin/`](cpp_plugin/plugin.cpp): `<neograph/plugin_abi.h>` を使用する最小構成の C++20 `extern "C"` プラグイン。
- [`rust_plugin/`](rust_plugin/src/lib.rs): `plugin_abi.h` v1 レイアウトに準拠したゼロ依存の `cdylib` Rust プラグイン。
