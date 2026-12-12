<!-- neograph-i18n: source=examples/native_plugins/README.md locale=ko source_sha256=03a58adafa20def02107382b6e5ece98f4666e1af42df2f81dd9879f6e88345e -->
# 네이티브 C ABI v1 동적 플러그인 예제

**Languages:** [English](README.md) | [한국어](README.ko.md) | [日本語](README.ja.md) | [简体中文](README.zh-CN.md)

NeoGraph `v0.18.0+`부터 Python과 C++ 호스트는 C, C++, Rust 또는 모든 C-ABI 언어로 컴파일된 동적 공유 라이브러리(`.so` / `.dylib` / `.dll`)를 `neograph::NativePlugin::load()`(C++) 또는 `neograph_engine.load_native_plugin()`(Python)으로 로드할 수 있습니다.

계약은 `<neograph/plugin_abi.h>`(`NEOGRAPH_PLUGIN_ABI_V1`)에 정의되어 있으며 단일 심볼 `neograph_plugin_entry_v1`을 내보냅니다. 플러그인은 NeoGraph C++ 내부 구현에 링크하거나 할당자 도메인을 공유하지 않으며, 플러그인이 소유한 모든 바이트 버퍼는 자체 `release` 콜백을 함께 전달합니다.

이 디렉터리에는 독립 실행형 `main()` 바이너리가 아니라 로드 가능한 라이브러리를 생성하므로 번호가 매겨지지 않은 독립 공유 라이브러리 템플릿이 들어 있습니다.

- [`cpp_plugin/`](cpp_plugin/plugin.cpp): `<neograph/plugin_abi.h>`를 사용하는 최소한의 C++20 `extern "C"` 플러그인.
- [`rust_plugin/`](rust_plugin/src/lib.rs): `plugin_abi.h` v1 레이아웃과 일치하는 무의존성 `cdylib` Rust 플러그인.
