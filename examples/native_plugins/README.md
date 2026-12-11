# Native C ABI v1 Dynamic Plugin Examples

**Languages:** [English](README.md) | [한국어](README.ko.md) | [日本語](README.ja.md) | [简体中文](README.zh-CN.md)

NeoGraph `v0.18.0+` allows Python and C++ hosts to load dynamic shared libraries
(`.so` / `.dylib` / `.dll`) compiled in C, C++, Rust, or any C-ABI language via
`neograph::NativePlugin::load()` (C++) or `neograph_engine.load_native_plugin()` (Python).

The contract lives in `<neograph/plugin_abi.h>` (`NEOGRAPH_PLUGIN_ABI_V1`) and exports a single
symbol `neograph_plugin_entry_v1`. Plugins never link against NeoGraph C++ internals or share
allocator domains: every plugin-owned byte buffer carries its own `release` callback.

This directory contains standalone shared-library templates (unnumbered because they produce
loadable libraries rather than standalone `main()` binaries):

- [`cpp_plugin/`](cpp_plugin/plugin.cpp): Minimal C++20 `extern "C"` plugin using `<neograph/plugin_abi.h>`.
- [`rust_plugin/`](rust_plugin/src/lib.rs): Zero-dependency `cdylib` Rust plugin matching `plugin_abi.h` v1 layouts.
