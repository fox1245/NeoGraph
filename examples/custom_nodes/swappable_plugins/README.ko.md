<!-- neograph-i18n: source=examples/custom_nodes/swappable_plugins/README.md locale=ko source_sha256=51ae6f8582f0f738f896a945d0f72bb3997a864a9ed9e094ae729aa794ca55cf -->
# 스킬과 WASM 노드 교체

**Languages:** [English](README.md) | [한국어](README.ko.md) | [日本語](README.ja.md) | [简体中文](README.zh-CN.md)

## 두 플러그인 빌드

저장소 루트에서 CMake, C++20 컴파일러, Python 3.9 이상, wasm32용 Clang과 wasm-ld를 사용한다. 빌드에서 승인한 두 바이너리의 해시를 approved.json에 기록한다. 호스트가 이 파일과 토폴로지 디렉터리를 관리한다. 기본 빌드에서는 두 옵션이 꺼져 있다.

```bash
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release \
  -DNEOGRAPH_BUILD_PROGRAM=ON -DNEOGRAPH_BUILD_WASM_NODES=ON \
  -DNEOGRAPH_BUILD_SWAPPABLE_PLUGINS=ON -DNEOGRAPH_BUILD_TESTS=ON \
  -DNEOGRAPH_BUILD_EXAMPLES=OFF -DNEOGRAPH_BUILD_SQLITE=ON -DNEOGRAPH_BUILD_LLM=ON
cmake --build build --target ng_swappable
```

## 같은 목표로 두 번 실행

Ego Lite를 실행하고 PATH에 ego-browser를 등록한다. Docker로 CPU용 Blender 이미지를 준비한다. 아래 명령은 저장소 루트에서 실행한다. Windows에서는 해당 DLL을 plugins/active.dll로 복사하고 ng_swappable.exe를 실행한다. macOS에서는 active.dylib를 사용한다. 선택한 호스트에서 Ego Lite CLI를 호출할 수 있어야 한다.

```bash
docker build -t neograph-blender:0.18.1 examples/custom_nodes/swappable_plugins/plugins/blender/container
cd build/swappable/Release
cp available/libneograph_ego_lite.so plugins/active.so
./ng_swappable --demo --run web
cp available/libneograph_blender.so plugins/active.so
./ng_swappable --demo --run render
```

플러그인은 한 실행이 끝난 뒤 교체한다. 두 어댑터 모두 실행할 때 Python 3가 필요하다. Blender 이미지를 준비한 뒤 Windows PowerShell에서는 build/swappable/Release 디렉터리에서 다음과 같이 실행한다.

```powershell
Copy-Item available/neograph_ego_lite.dll plugins/active.dll -Force
./ng_swappable.exe --demo --run web
Copy-Item available/neograph_blender.dll plugins/active.dll -Force
./ng_swappable.exe --demo --run render
```

Windows에서 기본 WSL 배포판의 Docker를 사용하려면 해당 배포판에서 이미지를 빌드하고 PowerShell에서 `$env:NEOGRAPH_DEMO_DOCKER_WSL = "1"`로 설정한다. 이 설정을 켜면 Blender 어댑터가 wsl.exe로 Docker를 호출한다. 기본값은 Windows Docker CLI다.

두 실행은 같은 실행 파일, JSON 그래프, 목표를 사용한다. --demo는 왼쪽에 빨간 정육면체, 오른쪽에 파란 구체를 배치하는 고정 절차다. 브라우저는 내장 편집기의 조작 요소를 바꾸고 캔버스를 내보낸다. Blender는 파일을 저장하고 다시 열어 미리보기와 최종 이미지를 렌더링한다. 결과는 `runs/<id>/workspace` 아래의 output.png와 Blender 장면 파일이다. 데모에서는 원격 모델을 호출하지 않는다.

## 실행 결과

같은 호스트에서 목표와 토폴로지를 그대로 두고 활성 플러그인만 교체해 얻은 결과다.

| Ego Lite · 900 × 600 | Blender · Docker · 768 × 768 |
| --- | --- |
| ![브라우저 캔버스에 그린 빨간 정육면체와 파란 구체](outputs/ego_lite/output.png) | ![Docker에서 Blender로 렌더링한 빨간 정육면체와 파란 구체](outputs/blender/output.png) |

[편집 가능한 Blender 장면 열기 (.blend)](outputs/blender/scene.blend)

PNG는 데모에서 생성한 픽셀을 그대로 담고 있다. 장면 파일에는 도형, 재질, 조명, 카메라가 들어 있다. Blender에서 F12를 누르면 768 × 768 이미지를 렌더링한다.

## 에이전트 실행

실행 파일 디렉터리에서 SchemaProvider 설정 파일과 허용된 비전 모델, 목표를 지정한다. 배포 환경에서 키가 필요할 때만 NEOGRAPH_API_KEY 환경 변수를 설정한다. 지정한 제공자에게 목표, 승인된 스킬, 관찰 결과, 미리보기를 전송하므로 데이터 정책과 비용을 확인한다.

```bash
./ng_swappable --descriptor /path/to/descriptor.json --model "$MODEL" \
  --goal "Place a purple sphere to the left of a green cylinder."
```

상위 그래프에는 기능 요약이 전달된다. 하위 그래프의 모델은 0부터 시작하는 도구 번호와 JSON 인자를 선택한다. 장면의 left와 right에 각각 shape(cube, sphere, cylinder)와 color(red, blue, green, orange, purple)를 지정한다. 지원 범위는 로컬 편집기와 위 장면 조작으로 한정된다. 다른 요청에는 unsupported를 반환할 수 있다.

## 복구와 검증

같은 실행 ID, 목표, 그래프, 모델, 플러그인으로 --resume을 사용한다. SQLite에서 main과 child를 별도 스레드로 관리한다. 재개 시 하위 그래프는 현재 상태를 먼저 관찰하고 완료한 결과물은 검증 후 재사용한다. 같은 ID를 동시에 실행하지 않는다. 하위 그래프는 최대 열 번 행동하고, 행동마다 호스트 호출 한 번을 허용한다. 호스트 실행 제한은 5분이며 Ctrl+C로 취소를 요청한다.

NEOGRAPH_BUILD_TESTS=ON으로 빌드하면 CTest로 오프라인 검사를 할 수 있다. 두 번째 명령의 --live 옵션은 실제 로컬 브라우저와 Docker를 사용한다. 로컬 HTTP 서버는 미리 정한 결정을 반환하고 비전 요청을 검사한다. 모델의 판단 품질은 별도 평가가 필요하다.

```bash
ctest --test-dir ../.. -R '^ng_plugin_swap$' --output-on-failure
python3 -B ../../../examples/custom_nodes/swappable_plugins/tests/swap.py \
  ./ng_swappable available/libneograph_ego_lite.so available/libneograph_blender.so \
  testing/libneograph_probe.so --live
```

## 플러그인 작성

[plugin_abi.h](../../../include/neograph/plugin_abi.h)의 neograph_plugin_entry_v1을 내보낸다. 선택 함수 neograph_plugin_query_resources_v1은 매니페스트 JSON, UTF-8 스킬 본문, WASM 원본 바이트와 기능 팩을 빌려준다. 호스트는 데이터를 복사하고 모듈 참조를 유지하며 반환 버퍼를 플러그인의 해제 함수로 정리한다. 기존 진입점만 구현한 플러그인도 NativePlugin으로 로드할 수 있다.

[CustomNodeLoader](../../../include/neograph/program/custom_node_loader.h)를 사용할 때 schema_version 1, 라이브러리와 일치하는 id와 version, description, capability, 고유 이름과 설명이 있는 tools를 선언한다. 일치하는 팩을 하나 내보낸다. 예제에서는 outputs와 requires도 사용한다. 상위 그래프를 빌드하기 전에 로더를 등록한다. 하위 그래프마다 레지스트리를 만들고 아티팩트 저장 공간을 전달한다. 승인한 RequiredSkill은 하위 요청에만 넣고 모델 입력은 호스트 설정과 분리한다.

[wasm_guest.h](../../../include/neograph/wasm_guest.h) 또는 [Rust SDK](../../../sdk/wasm_guest_rust/src/lib.rs)로 게스트를 빌드한다. memory와 alloc(i32) → i32, run(i32,i32) → i64 또는 condition(i32,i32) → i64를 내보낸다. 상위 32비트에 출력 포인터, 하위 32비트에 길이를 넣는다. 노드는 JSON writes를 반환하고 조건은 route를 반환한다. 예제 게스트는 action 채널을 연산 하나에 연결하고 observation만 기록한다.

## 격리와 의존성

호스트는 신뢰하는 네이티브 코드를 직접 로드한다. 해시 승인 목록은 플러그인 디렉터리와 분리해서 관리한다. 스킬 본문은 권한을 부여할 수 없다. WASI를 끈 인터프리터가 게스트 메모리와 명령어 예산을 제한한다. Docker에서는 Blender만 전용 작업 공간과 읽기 전용 루트 파일시스템으로 실행하고 네트워크를 끈다. 브라우저는 Ego Lite 작업 공간을 사용한다. 네이티브 플러그인과 호스트의 Python 어댑터는 사용자 권한으로 실행되므로 해시를 승인하기 전에 둘 다 검토한다.
