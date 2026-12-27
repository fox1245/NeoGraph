<!-- neograph-i18n: source=README.md locale=ko source_sha256=0adfa05d7999dd2417f22427e6fc6499c3d19356a657dfd086970c8c468448c7 -->
# NeoGraph

[![CI](https://github.com/fox1245/NeoGraph/actions/workflows/ci.yml/badge.svg)](https://github.com/fox1245/NeoGraph/actions/workflows/ci.yml)
[![Docs](https://img.shields.io/badge/docs-Doxygen%200.18.1-blue)](https://fox1245.github.io/NeoGraph/)
[![PyPI](https://img.shields.io/pypi/v/neograph-engine)](https://pypi.org/project/neograph-engine/)
[![Python](https://img.shields.io/badge/python-3.9%E2%80%933.14-blue)](pyproject.toml)
[![C++20](https://img.shields.io/badge/C%2B%2B-20-blue)](CMakeLists.txt)
[![License: MIT](https://img.shields.io/badge/license-MIT-green)](LICENSE)

**Languages:** [English](README.md) | [한국어](README.ko.md) | [日本語](README.ja.md) | [简体中文](README.zh-CN.md)

NeoGraph `0.18.1`은 상태 유지 그래프 워크플로 엔진과 내구성 있는 에이전트 프로그램 런타임을 제공하는 C++20 라이브러리("C++용 LangGraph")이며, 선택적 Python(`3.9–3.14`) 및 Emscripten WebAssembly 바인딩을 지원합니다. 전체 C++ 헤더 문서는 자동 생성된 [API 레퍼런스](https://fox1245.github.io/NeoGraph/)에서 확인할 수 있습니다.

## 개요

NeoGraph는 결정적 슈퍼스텝 그래프 실행(`neograph::graph`), 내구성 있는 JavaScript/네이티브 제어 프로그램(`neograph::program`), 그리고 타입 기반 외부 LLM provider 계약(`SchemaProvider` `0.4.8`)을 명확히 분리합니다.

- **상태 유지 그래프 실행 (`neograph::graph`)**: 타입이 있는 채널과 리듀서(`StableFirst` 포함) 위의 Pregel 스타일 병렬 슈퍼스텝, 동적 `Send` 팬아웃, `Command` 라우팅, 인터럽트 및 HITL 재개, `CheckpointDurability` (`PerStep` 및 `AtBarriers`), 타임트래블 리플레이, 그리고 검증된 `NEOGRAPH_PLUGIN_ABI_V1` 동적 네이티브 플러그인(`NativePlugin` / `load_native_plugin`)을 지원합니다.
- **내구성 있는 Storage v3 및 RefCAS**: In-Memory, SQLite(호스트 `3.35+` / Linux wheel 내장 `3.54.1`), PostgreSQL `16+`, Emscripten WebAssembly 저장소(`SQLite NODEFS`, `PGlite`) 전반에 걸쳐 Record Format v3 봉투와 포함된 `Zstd 1.6.0`으로 압축된 콘텐츠 주소 기반 공유 blob(`RefCAS`)을 지원합니다.
- **내구성 있는 ProgramRuntime (`neograph::program`)**: `ProgramStore`와 `ProgramTransitionStore`의 원자적 비교-게시(CAS), 리스 펜싱 및 `reconnect()`, `fork()`, `GateEvaluator`, 자식 합성 게이트웨이(`proposal -> compile -> admit -> publish`), `ProviderCallBroker` 통화 마이크로유닛 홀드/티어, `ProgramEventSink` 아웃박스로 뒷받침되는 샌드박스 QuickJS ES2023 `define()` + `main()` 실행(및 `TrustedNative` C ABI 플러그인 바인딩)을 제공합니다.
- **타입 기반 Provider 및 에이전트 프로토콜**: `SchemaProvider` SDK `0.4.8`(인터페이스 리비전 7 / 공유 ABI 7, `spna3`, `sp_grpc`), `neojson v0.1.0`, `neomcp v0.4.0`(MCP `2025-11-25`..`2024-11-05` HTTP/stdio), A2A 클라이언트/서버, ACP 서버, 의존성 없는 스키마 기반 gRPC 클라이언트(`neograph::grpc_client` / `neograph_engine.grpc`)와 선택적 `libgrpc++` 인바운드 서버, 독립형 Asio `1.38.2` + `cpp-httplib 0.67.0` 비동기 코루틴을 통합합니다.
- **선택적 CI 게이팅**: `scripts/check_ci_relevance.py`는 문서 또는 패키징 메타데이터만 수정된 풀 리퀘스트에서 무거운 네이티브·wheel·프로토콜 상호운용성 스위트를 자동으로 건너뛰며, 빌드·의존성·버전 변경 시에는 fail-closed 원칙으로 전체 검증을 수행합니다.

<a id="core-and-programruntime"></a>
## Core와 ProgramRuntime

NeoGraph는 그래프 상태 실행과 내구성 있는 프로그램 오케스트레이션을 분리해 각 계층이 좁고 검증 가능한 책임을 지도록 설계되었습니다. 전체 프로그래밍 모델은 [핵심 개념](docs/concepts.md)과 [Program 가이드](docs/program-guide.md)를 참고하세요.

| 계층 | 네임스페이스 / 모듈 | 핵심 책임 |
|---|---|---|
| **Core** | `neograph::graph` (`GraphEngine`) | 컴파일된 그래프 토폴로지 검증, 타입 채널 및 리듀서(`StableFirst`), 결정적 슈퍼스텝, `Send` / `Command`, 인터럽트/재개, 단계별 체크포인트(`PerStep` / `AtBarriers`), `ProviderCallBroker`, `NativePlugin` C ABI v1 |
| **ProgramRuntime** | `neograph::program` (`ProgramHost`, QuickJS) | 승인된 `ProgramVersion` 컴파일, QuickJS ES2023 `define()` / `main()`, 원자적 CAS 저널 전환, 리스 및 `reconnect()`, `fork()`, `GateEvaluator`, 자식 합성 게이트웨이, `ProgramEventSink` |
| **Storage v3 & 코덱** | `Record Format v3`, `RefCAS`, `Zstd 1.6.0` | 불변 format-v3 봉투, 중복 제거된 `RefCAS` 공유 blob, In-Memory·SQLite·PostgreSQL `16+` 및 WASM JS 호스트 어댑터(`NODEFS`, `PGlite`) 기반 체크포인트/전환 영속화 |
| **Provider & 프로토콜** | `neograph::llm`, `mcp`, `a2a`, `acp`, `grpc` | `SchemaProvider` `0.4.8` 타입 기반 `ProviderOutcome` 계약, OpenRouter 라우팅, Responses 보존, `neomcp v0.4.0` MCP 클라이언트/서버, A2A, ACP, `sp_grpc` gRPC 클라이언트 및 선택적 `libgrpc++` 서버 |

## 아키텍처

두 아키텍처 다이어그램은 NeoGraph `0.18.0`의 모듈 계층 구조, 저장소/프로토콜 바인딩, 고정된 외부 의존성, 그리고 종단 간 `Program` 실행 수명 주기를 보여줍니다. 청록색(Teal) 상자는 진입 표면과 저장소 백엔드를, 파란색(Blue)은 Core 엔진·기반 계층·복구 컴포넌트를, 보라색(Purple)은 `ProgramRuntime`과 수명 주기 전환을, 회색(Grey) 상자는 NeoGraph 외부의 고정 의존성을 나타냅니다. 원본은 [`docs/images/architecture-map.tex`](docs/images/architecture-map.tex)에서 생성되었습니다.

![NeoGraph 0.18.0 모듈, 실행 스택, 저장소 및 외부 의존성](docs/images/architecture-map-1.svg)

![Program 실행 수명 주기: 승인, 실행, 전환, 자식 합성 및 복구](docs/images/architecture-map-2.svg)

## 빠른 시작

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

Python `3.9–3.14` 환경에서 사전 빌드된 wheel을 설치하거나 소스에서 빌드(`pydantic>=2.0`, `certifi>=2026.10.19`)할 수 있습니다. 타입 기반 provider, 그래프, `LocalProgramHost` 사용법은 [Python 바인딩 가이드](docs/python-binding.md)를 참고하세요.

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
## 빌드 및 실행

NeoGraph는 CMake `3.20+`, C++20 컴파일러, 독립형 Asio(`1.38.2` 내장), `yyjson`(내장), `libcurl`(MCP 클라이언트 활성화 시 `8.5.0+`, `SchemaProvider` SDK 소스 빌드 시 `7.88+`), 그리고 전체 HTTPS/비동기/A2A/ACP 구성을 위한 OpenSSL 3가 필요합니다.

```bash
cmake -S . -B build -DNEOGRAPH_BUILD_TESTS=ON
cmake --build build -j
ctest --test-dir build --output-on-failure
```

고정된 GitHub archive를 내려받지 않는 폐쇄망/오프라인 빌드에서는 `$SDK_PREFIX`에 `SchemaProvider` (`0.4.8`)를 먼저 설치하고 `neojson` (`v0.1.0`)과 `neomcp` (`v0.4.0`)의 로컬 체크아웃 경로를 지정합니다.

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

주요 CMake 구성 옵션(`CMakeLists.txt` 및 `cmake/*.cmake`):

| 옵션 | 기본값 | 설명 |
|---|---|---|
| `NEOGRAPH_BUILD_ASYNC` | `ON` | `neograph::async` (Asio/SSL HTTP, HTTPS, WebSocket, SSE 클라이언트) 빌드 |
| `NEOGRAPH_BUILD_PROGRAM` | `OFF` | 선택적 `neograph::program` (`ProgramRuntime`, QuickJS ES2023 호스트) 빌드 |
| `NEOGRAPH_BUILD_QUICKJS_CONTROL` | `OFF` | `NEOGRAPH_BUILD_PROGRAM=ON`일 때 QuickJS 런타임 제어 바인딩 활성화 |
| `NEOGRAPH_BUILD_ZSTD` | `OFF` (`NEOGRAPH_BUILD_PROGRAM`과 동일) | `NEOGRAPH_BUILD_PROGRAM=ON`일 때 저장소 v3 / RefCAS용 내장 `Zstd 1.6.0` 타깃 빌드 |
| `NEOGRAPH_BUILD_WASM` / `NEOGRAPH_BUILD_WASM_JS` | `OFF` / `OFF` | Emscripten WebAssembly 타깃 및 JS 호스트 모듈(`NODEFS`, `PGlite`) 빌드 |
| `NEOGRAPH_BUILD_LLM` | `ON` | `neograph::llm` (`SchemaProvider`, `Agent`) 빌드 |
| `NEOGRAPH_BUILD_MCP_CLIENT` / `NEOGRAPH_BUILD_MCP_SERVER` | `ON` / `ON` | `neomcp` 기반 MCP 클라이언트(`libcurl 8.5+`) 및 로컬 MCP 서버 빌드 |
| `NEOGRAPH_BUILD_A2A` / `NEOGRAPH_BUILD_ACP` | `ON` / `ON` | `neograph::a2a` 및 `neograph::acp` 프로토콜 어댑터와 서버 빌드 |
| `NEOGRAPH_BUILD_POSTGRES` / `NEOGRAPH_BUILD_SQLITE` | `ON` / `ON` | PostgreSQL `16+` (`libpq`) 및 SQLite `3.35+` 영속 저장소 활성화 |
| `NEOGRAPH_BUILD_PYBIND` / `NEOGRAPH_BUILD_GRPC_CLIENT` / `NEOGRAPH_BUILD_GRPC` | `OFF` / `ON` / `OFF` | `pybind11 3.1.0` Python 모듈, 의존성 없는 `sp_grpc` gRPC 클라이언트 및 선택적 `libgrpc++` gRPC 서버 빌드 |
| `NEOGRAPH_FETCH_SCHEMAPROVIDER` / `_NEOJSON` / `_NEOMCP` | `ON` | 명시적 `*_SOURCE_DIR` / `find_package`가 없을 때 리비전 고정 archive 내려받기 |

저장소는 `--work-dir`와 `--jobs`를 명시해 로컬 및 CI 검증 게이트를 그대로 재현할 수 있는 [scripts/verify_ci.py](scripts/verify_ci.py)도 제공합니다.

```bash
python3 scripts/verify_ci.py native-linux --work-dir build-ci --jobs auto
```

| 프로필 | 범위 및 설명 |
|---|---|
| `native-linux` / `native-posix` / `native-windows` | 대상 호스트 OS용 전체 네이티브 구성, 빌드 및 CTest 스위트 |
| `asan` / `tsan` / `msvc-asan` | Address/Undefined/LeakSanitizer, ThreadSanitizer 및 MSVC ASan 검증 경계 |
| `install` | 설치된 CMake 패키지 소비자 검사 (`--core-only`, `--program`, `--shared`, `--quickjs`) |
| `sdist` / `wheel` / `runtime-archive` | Python 소스 배포본(`--release-tag v<version>`), `cibuildwheel` Python 3.9–3.14 빌드 및 독립형 네이티브 런타임 아카이브 |
| `benchmark` / `bench-ab` / `quickjs-performance` | 마이크로벤치마크, `--base <ref>` 대비 교차 A/B 비교 및 QuickJS 게이트. [CI 성능 게이트](benchmarks/README.md#ci-performance-gates) 참고 |
| `grpc` / `fuzz` | 선택적 gRPC GraphEngine 서비스 계약 스위트 및 Clang libFuzzer 타깃 |

<a id="build-configuration-and-further-reading"></a>
## 빌드 구성과 추가 자료

| 문서 | 용도 |
|---|---|
| [Doxygen C++ API 레퍼런스](https://fox1245.github.io/NeoGraph/) | GitHub Pages에 호스팅되는 자동 생성 C++ 헤더 레퍼런스 |
| [docs/README.md](docs/README.md) | 아키텍처, 프로토콜, 레퍼런스 및 운영 문서 전체 색인 |
| [docs/concepts.md](docs/concepts.md) | Core 채널, 리듀서, 엣지, `Send`, `Command` 및 체크포인트 |
| [docs/langgraph-migration.md](docs/langgraph-migration.md) | LangGraph-to-NeoGraph 마이그레이션 가이드 및 점진적 공개 에이전트 `Skill` |
| [docs/program-guide.md](docs/program-guide.md) | QuickJS ES2023 Program, 전환, 리스, 포크 및 복구 |
| [docs/python-binding.md](docs/python-binding.md) | Python `SchemaProvider`, 타입 메시지, `GraphEngine` 및 `LocalProgramHost` |
| [docs/mcp.md](docs/mcp.md) | MCP 클라이언트·서버 설정, 협상 리비전 및 적합성 검증 |
| [docs/a2a.md](docs/a2a.md) | Agent-to-Agent(A2A) 클라이언트, 서버 및 협업 가이드 |
| [docs/acp.md](docs/acp.md) | Agent Client Protocol(ACP) 서버 및 HTTP 전송 |
| [docs/ASYNC_GUIDE.md](docs/ASYNC_GUIDE.md) | C++20 코루틴 및 독립형 Asio 실행 내부 구조 |
| [CustomNodeLoader](examples/custom_nodes/swappable_plugins/README.md) | 커스텀 노드 SDK와 플러그인 교체 가이드 |
| [docs/ABI_POLICY.md](docs/ABI_POLICY.md) | ABI 호환성, 공유 라이브러리 세대 및 플랫폼 지원 범위 |
| [docs/troubleshooting.md](docs/troubleshooting.md) | 오프라인 CMake 플래그, 플랫폼/WASM 범위 및 런타임 진단 |
| [examples/README.md](examples/README.md) | C++ 예제 프로그램 모음 |
| [examples/native_plugins/README.md](examples/native_plugins/README.md) | 네이티브 C ABI v1 동적 플러그인 템플릿 (C++, Rust `cdylib`) |
| [bindings/python/examples/README.md](bindings/python/examples/README.md) | Python 타입 기반 provider, 그래프 및 쿡북 예제 |
| [benchmarks/README.md](benchmarks/README.md) | 벤치마크 스위트, A/B 게이트 방법론 및 러너 보정 |
| [CHANGELOG.md](CHANGELOG.md) | 릴리스 이력 및 변경 로그 |

## 면책 고지

**모든 사용 책임은 전적으로 사용자에게 있습니다.** NeoGraph는 모든 결함을 포함한 "**있는 그대로(AS IS)**" 및 "**제공 가능한 상태(AS AVAILABLE)**"로만 제공됩니다. NeoGraph(벤더링된 코드 및 서드파티 의존성 포함)를 다운로드, 컴파일, 설치, 임베딩, 구성, 실행, 수정, 배포 또는 운영하는 경우, **그로 인해 발생하는 모든 위험과 결과에 대한 단독적이고 전적인 책임이 사용자에게 있음**에 동의하는 것으로 간주됩니다.

- **보증의 부인**: 상품성, 특정 목적에의 적합성, 권원, 비침해, 정확성, 신뢰성, 보안성, 무중단 가용성, 결함 및 취약점 부재에 대한 보증을 포함하여 명시적·묵시적·법적 보증을 일체 제공하지 않습니다.
- **책임의 전면 배제**: 관련 법령이 허용하는 최대 범위 내에서, 저작자·저작권자·기여자는 계약, 불법행위, 과실, 무과실 책임 등 어떠한 법적 근거에 의하든, 또한 손해 발생 가능성을 사전에 고지받은 경우라 하더라도, 데이터 손실·손상, 체크포인트·데이터베이스 유실, 서비스 중단, 보안 침해, 비인가 동작, 금전적 손실, 이익 상실, 제3자 청구 등을 포함한 일체의 직접·간접·부수적·특별·징벌적·결과적 손해에 대해 어떠한 책임도 지지 않습니다.
- **AI 워크플로·내장 실행·외부 연동**: 모델/LLM 출력, 환각 또는 의도치 않은 동작, 프롬프트 인젝션 노출, 자율적 도구 호출(MCP, A2A, ACP, gRPC, HTTP, 호스트 콜백 포함), 내장 코드·스크립트 실행(Program 소스, QuickJS, WebAssembly), 샌드박싱, 비밀키·자격 증명 관리, 백업 및 네트워크 노출에 대한 모든 책임은 전적으로 사용자에게 있습니다.
- **서드파티 비용 및 최선 노력 제한**: NeoGraph 실행 중 발생하는 모든 API, 토큰, 연산, 스토리지, 네트워크 또는 클라우드 비용은 전적으로 사용자가 부담합니다. 런타임 예산, 단계 제한, 타임아웃 및 가드는 최선 노력 기반의 공학적 제어 장치일 뿐, 과금 상한이나 보안 보장이 아닙니다.
- **고위험 용도 제외**: NeoGraph는 1.0 미만(pre-1.0) 소프트웨어이며, 장애가 사망·신체 상해·심각한 재산 또는 환경 피해·규제 위반으로 이어질 수 있는 안전 필수(safety-critical), 의료, 생명 유지, 항공, 원자력, 자율 물리 제어, 금융 거래·결제, 법률 기타 고위험·규제 환경을 위해 설계·감사·인증되지 않았습니다.
- **지원 의무 부재 및 법규 준수**: 저작자와 기여자는 유지보수, 기술 지원, 업데이트, 패치 또는 보안 수정을 제공할 의무가 없습니다. 사용 전 독립적인 테스트, 보안 감사, 그리고 적용되는 모든 법령·규정 및 제3자 서비스 약관의 준수는 전적으로 사용자의 책임입니다.

본 면책 고지의 어떠한 내용도 강행법규상 배제하거나 제한할 수 없는 책임을 배제하지 않습니다. 본 고지는 [LICENSE](LICENSE)의 MIT 라이선스를 보완하며 그에 따라 부여된 권리를 변경하거나 제한하지 않습니다. 번역본과 영문 원문 또는 [LICENSE](LICENSE) 사이에 차이가 있는 경우, 영문 원문과 [LICENSE](LICENSE)가 우선합니다.

## 라이선스

MIT. [LICENSE](LICENSE)를 보세요. 서드파티 고지는 [THIRD_PARTY_LICENSES.md](THIRD_PARTY_LICENSES.md)에 있습니다.
