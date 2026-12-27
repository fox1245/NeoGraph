<!-- neograph-i18n: source=docs/ABI_POLICY.md locale=ko source_sha256=66c425fd5e60ec5b3150221d2d3c1f19b83703f5410a9b1be93b2ca4fa0623cc -->
# 바이너리 호환 정책

**Languages:** [English](ABI_POLICY.md) | [한국어](ABI_POLICY.ko.md) | [日本語](ABI_POLICY.ja.md) | [简体中文](ABI_POLICY.zh-CN.md)

## 버전과 로더 계약

CMake는 `pyproject.toml`에서 NeoGraph 버전을 읽어, 컴파일되는 공개 라이브러리의 `VERSION`을 그 버전으로, `SOVERSION`을 그 주(major) 버전 번호로 설정합니다.

| 릴리스 계열 | 로더 세대 | 계약 |
|---|---:|---|
| `0.x` | `0` | v1 이전 단계다. 공지된 재빌드 경계에서는 바이너리 호환이 깨질 수 있다. |
| `1.x` | `1` | 계획 중인 안정(stable) v1 정책이다. v1이 출시되었다는 뜻은 아니다. |
| `N.x`, `N >= 2` | `N` | 주(major) ABI 경계다. 소비자를 다시 빌드해야 한다. |

`SOVERSION 0`은 v1 이전 패키지에 로더가 인식하는 이름을 줄 뿐, 레이아웃을 서로 바꿔 쓸 수 있다는 뜻이 아닙니다. 로더가 호환되지 않는 `0.x` 교체를 모두 걸러 낼 수는 없습니다. 대상 릴리스 노트를 읽고, 헤더와 라이브러리를 한꺼번에 교체하고, 공지된 경계마다 다시 빌드해야 합니다. 이미 실행 중인 프로세스에서 v1 이전 라이브러리를 하나씩 핫스왑해서는 안 됩니다.

## 필수 재빌드 경계

- 0.18.1에서 GraphRegistry, RunResources, ProgramInvocation과 컴파일러 및 번들 타입의 C++ 레이아웃이 바뀌었다. WASM을 꺼도 C++ 사용자 코드와 확장을 함께 다시 빌드한다. 기존 C 진입점의 v1 구조체 크기는 유지한다.

- `0.9.0` 이전에서 `0.9.0+`로: GraphNode에서 기존 실행용 virtual 함수 여덟 개가 제거되었습니다. 사용자 정의 노드는 `run(NodeInput)`을 구현해야 하며, SyncGraphNode는 추가로 제공되는 어댑터입니다.
- 그 뒤 v1 이전에 이루어진 bounded-resource, UsageAccumulator 예약, 이슈 #216 변경: 공개 레이아웃에 회계(accounting), 승인(admission), 캐시, runtime-interposition 상태가 추가되었습니다. 일치하는 헤더로 다시 빌드해야 합니다.
- 타입 기반 provider 전환(typed-provider cutover): 모든 C++ 소비자와 사용자 정의 provider를, 서로 맞는 NeoGraph 및 SchemaProvider SDK 헤더·라이브러리로 다시 빌드해야 합니다. `CompletionParams`, `ChatCompletion`, `CompletionProvider`, `OpenAIProvider`, `RateLimitedProvider`, `SchemaPrimitiveRegistry`, 기존 descriptor 해석기, Responses WebSocket 경로는 별칭(alias) 없이 제거되었습니다.
- 이벤트 기반 provider 디스패치: CancelToken은 `std::stop_source`를 사용하고 `stop_token()`을 공개합니다. `cancel`, `fork`, Asio 슬롯 시그니처가 그대로 남아 있다고 해서 기존의 인라인 취소 코드가 호환되는 것은 아닙니다.
- 비워진(drained) 취소 컨텍스트의 detach: CancelToken의 공개 레이아웃에 세대(generation)로 보호되는 emit 상태가 추가되었습니다. NeoGraph와 모든 네이티브 소비자를 함께 다시 빌드해야 합니다. detach는 컨텍스트를 소멸시키기 전에 완료된 슬롯 핸들러를 해제합니다. 이때도 진행 중인 연산이 모두 비워져 있어야 하며, 취소 상태를 초기화하지는 않습니다.
- `ChatTool::strict`: 이식 가능한 도구 정의에 멤버가 하나 추가되었습니다. `ChatTool`은 `Tool::get_definition()`과 `make_provider_request`에서 값으로 라이브러리 경계를 넘나드므로, NeoGraph, 모든 네이티브 소비자, 사용자 정의 `Tool`, Python 확장을 함께 다시 빌드해야 합니다.
- 앞으로 나올 `1.0.0` 경계에서는 로더 세대가 `1`로 바뀌므로 다시 빌드해야 합니다. 세대 1 동결(freeze)은 그 릴리스에 적용할 정책입니다.

## 공개 인터페이스

Provider에는 서브클래스가 구현하는 훅이 세 개 있습니다. `get_name`, `family`, `prepare(ProviderRequest)`입니다. 공통 메서드인 `invoke(_async)`와 `dispatch(_async)`는 소유권이 있는 타입 요청을 소비하고 불변 `sp::runtime::Result`를 반환합니다. 짝을 이루는 virtual completion 오버라이드가 아닙니다.

CheckpointStore는 명시적인 어댑터 마이그레이션을 위해 기존 레이아웃을 유지합니다. 동기 기본 구현은 비동기 오버라이드로 넘어가지 않고 실패하며, 비동기 기본 구현은 동기 오버라이드를 다른 스레드로 넘겨(offload) 실행합니다. 새로 만드는 비동기 전용 백엔드는 AsyncCheckpointStore를 구현하고 `adapt_async_checkpoint_store`를 사용합니다. 동기 방식의 capability 백엔드는 CheckpointStoreCore를 구현하고 `adapt_checkpoint_store`를 사용합니다. 공지된 v1 이전 경계에서는 다시 빌드해야 합니다. 이 어댑터 설계가 공유 라이브러리만 교체해도 된다는 뜻은 아닙니다.

## SDK와 Python 경계

Core는 LLM 노드를 꺼 두더라도 외부 `SchemaProvider::runtime`이 필요합니다. 선택된 SDK 릴리스는 `0.4.8` 알파이고, 공개 SDK `main` 라인에서 `cmake/NeoGraphSchemaProvider.cmake`가 고정한 커밋, 인터페이스 리비전 `7`, 공유 라이브러리 ABI 리비전 `7`이며 out-of-line capability 검사를 사용합니다. 안정적인 인터페이스라는 주장은 아닙니다. 맞는 SDK 구성 요소는 함께 설치해야 합니다. SDK의 `libsp_*.so.7` 세대는 NeoGraph의 로더 세대, Python의 `abi3` wheel 태그와 각각 별개입니다.

인터페이스 7에서는 미디어가 타입을 갖습니다. 메시지, outcome, 이벤트에서 `sp::Media`가 `sp::Image`를 대체합니다. 또한 요청 제어를 각 family 고유의 타입으로 확장하고, 채팅이 아닌 엔드포인트와 실시간 세션을 클라이언트에 추가합니다. 공개 레이아웃이 전반에 걸쳐 바뀌며, NeoGraph의 핸드셰이크는 `RequiredProvider` capability를 포함해 인터페이스 7을 요구합니다. SDK 소비자, NeoGraph, Python 확장을 함께 다시 빌드해야 하며, 이전의 헤더나 라이브러리는 인터페이스 7과 호환되지 않습니다. 블로킹 래퍼는 SDK 이벤트 루프와 콜백 워커로의 재진입을 계속 거부합니다. 네이티브 archive v3 / `spna3`는 바뀌지 않았습니다. 이식 가능한 JSON은 버전이 따로 있는 별개의 형식으로, NeoGraph는 provider 메시지, provider outcome, runtime history record를 v3로 기록합니다. v2 레코드도 계속 읽으며, 그 바이트는 그대로 유지합니다. v3 provider outcome에는 미디어 파트, 인용, 타입이 있는 도구 결과 내용, 에러 이유, 실제 응답한 모델이 추가됩니다. 정규 outcome의 usage는 금액 메타데이터가 있을 때에 한해 선택 필드 `provider_cost`를 추가합니다. 금액 메타데이터가 없던 과거 기록은 원래 바이트를 그대로 유지하며 비용을 지어내지 않습니다.

Python은 준비된 핸들과 불변 outcome을 포함한 타입 기반 provider 계약을 공개하며, 기존 completion shim은 없습니다. 확장 모듈과 거기에 맞는 라이브러리는 wheel 하나로 함께 설치합니다. wheel에 포함된 NeoGraph 라이브러리나 SDK 라이브러리를 개별적으로 교체해서는 안 됩니다. 그래프의 ChatMessage 편의 값은 네이티브 ProviderMessage의 보관(custody)을 대체하지 않습니다. [Python 바인딩](python-binding.md)을 참고하세요.

wheel에는 curl을 쓰지 않는 와이어 계층과 의존성 없는 `sp_grpc` 클라이언트 계층을 포함해, 맞는 SDK 런타임 공유 라이브러리 여덟 개(`core`, `json`, `descriptor`, `codecs`, `wire`, `grpc`, `transport`, `runtime`)가 들어 있습니다. SDK의 C++ 헤더나 CMake 패키지는 포함되지 않으므로 C++ 소비자는 SDK를 따로 설치해야 합니다. 소스는 명시적으로 지정한 `NEOGRAPH_SCHEMAPROVIDER_SOURCE_DIR`을 가장 먼저 사용하고, 없으면 설치된 패키지, 그것도 없으면 리비전이 고정된 공개 아카이브를 폴백으로 사용합니다. 설치된 SDK로 오프라인 빌드하려면 `NEOGRAPH_FETCH_SCHEMAPROVIDER=OFF`로 설정하고, SDK의 prefix는 `CMAKE_PREFIX_PATH`로 지정합니다.

## 설치 이름과 플랫폼 한계

Linux에서 공유 라이브러리는 버전이 붙은 파일, 주(major) 세대 SONAME 링크, 버전이 없는 링커 이름을 가집니다. NeoGraph 공유 라이브러리는 같은 디렉터리의 의존 라이브러리를 찾기 위해 `$ORIGIN`을 사용합니다. macOS의 `.dylib`/`@loader_path`와 Windows의 접미사 없는 `.dll` 이름은 패키징 관례일 뿐입니다. 정적 아카이브에는 SONAME이 없고, 전이적(transitive) 링크 요구 사항도 없애 주지 않습니다.

WASM 런타임 통합은 확인되지 않았습니다. wheel 태그는 Python/ABI/플랫폼 호환성만 나타냅니다. [PyPA 태그 사양](https://packaging.python.org/en/latest/specifications/platform-compatibility-tags/)을 참고하세요.

## 설치 검증

`python scripts/verify_ci.py install --work-dir <fresh-output> --jobs 2`는 설치된 소비자 검사를 실행합니다. 각 플랫폼이 지원하는 소비자 행에 맞춰 `--shared`, `--core-only`, `--program --quickjs` 중 하나를 사용합니다. 이 드라이버는 Git이나 Bash 없이 체크아웃한 저장소나 압축을 푼 sdist에서 실행됩니다.

## 동적 플러그인 C ABI (`NEOGRAPH_PLUGIN_ABI_V1`)

`neograph::NativePlugin::load()` 또는 Python `load_native_plugin()`을 통해 로드되는 동적 라이브러리(`.so`, `.dylib`, `.dll`)는 `<neograph/plugin_abi.h>`에 정의된 순수 C v1 진입점 `neograph_plugin_entry_v1`을 사용합니다:

- 구조체는 64비트 자연 정렬 C99/C11 레이아웃을 따르며 `abi_version`과 `struct_size`를 포함합니다. 호스트는 지원되지 않는 ABI 버전이나 잘린 구조체를 거부하며, v1 디스크립터 배열(`nodes`, `tools`, `program_controls`)은 고정된 v1 구조체 보폭(element stride)을 사용합니다.
- C++ 예외나 외부 패닉은 C ABI 경계를 넘을 수 없습니다. 차용 스팬(`neograph_plugin_byte_span_v1`)은 동기 콜백 호출 동안만 유효하며, 플러그인이 반환한 소유 버퍼(`neograph_plugin_owned_bytes_v1`)는 NeoGraph가 바이트를 복사한 뒤 플러그인 할당자 도메인의 `release` 콜백을 최대 1회 호출해 해제합니다.
- `expected_sha256` 또는 `require_sha256`가 설정된 경우, NeoGraph는 파일 경로를 정규화하고 OS 라이브러리 로드(`dlopen`/`RTLD_LOCAL` 또는 `LoadLibraryExW`) 이전에 SHA-256 다이제스트를 검증합니다.
- NeoGraph는 등록된 노드 팩토리, 컴파일된 노드 인스턴스, 도구 어댑터, 실행 중인 워커 작업, `Program` 네이티브 제어 바인딩 전체에 걸쳐 공유 모듈 임대를 유지하며, 모든 임대가 종료된 뒤에만 `plugin_destroy` 및 OS 라이브러리 언로드를 수행합니다. WebAssembly 호스트에서는 `NATIVE_PLUGINS_AVAILABLE = false`를 노출하고 `NativePluginUnavailable` 예외로 거부합니다.

[plugin_abi.h](../include/neograph/plugin_abi.h)의 neograph_plugin_entry_v1을 내보낸다. 선택 함수 neograph_plugin_query_resources_v1은 매니페스트 JSON, UTF-8 스킬 본문, WASM 원본 바이트와 기능 팩을 빌려준다. 호스트는 데이터를 복사하고 모듈 참조를 유지하며 반환 버퍼를 플러그인의 해제 함수로 정리한다. 기존 진입점만 구현한 플러그인도 NativePlugin으로 로드할 수 있다.
