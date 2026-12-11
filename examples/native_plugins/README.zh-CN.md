<!-- neograph-i18n: source=examples/native_plugins/README.md locale=zh-CN source_sha256=03a58adafa20def02107382b6e5ece98f4666e1af42df2f81dd9879f6e88345e -->
# 原生 C ABI v1 动态插件示例

**Languages:** [English](README.md) | [한국어](README.ko.md) | [日本語](README.ja.md) | [简体中文](README.zh-CN.md)

从 NeoGraph `v0.18.0+` 开始，Python 和 C++ 宿主可通过 `neograph::NativePlugin::load()`（C++）或 `neograph_engine.load_native_plugin()`（Python）加载使用 C、C++、Rust 或任何 C-ABI 语言编译的动态共享库（`.so` / `.dylib` / `.dll`）。

该契约位于 `<neograph/plugin_abi.h>`（`NEOGRAPH_PLUGIN_ABI_V1`），仅导出单个符号 `neograph_plugin_entry_v1`。插件既不会链接 NeoGraph 的 C++ 内部实现，也不会共享分配器域：每个由插件持有的字节缓冲区都自带其 `release` 回调。

本目录包含独立的共享库模板（由于产物是可加载库而非独立的 `main()` 可执行文件，因此未编号）：

- [`cpp_plugin/`](cpp_plugin/plugin.cpp)：使用 `<neograph/plugin_abi.h>` 的最小 C++20 `extern "C"` 插件。
- [`rust_plugin/`](rust_plugin/src/lib.rs)：与 `plugin_abi.h` v1 布局匹配的零依赖 `cdylib` Rust 插件。
