<!-- neograph-i18n: source=examples/custom_nodes/swappable_plugins/README.md locale=zh-CN source_sha256=51ae6f8582f0f738f896a945d0f72bb3997a864a9ed9e094ae729aa794ca55cf -->
# 切换技能和 WASM 节点

**Languages:** [English](README.md) | [한국어](README.ko.md) | [日本語](README.ja.md) | [简体中文](README.zh-CN.md)

## 构建两个插件

在仓库根目录使用 CMake、C++20、Python 3.9 以上版本、支持 wasm32 的 Clang 和 wasm-ld。构建会把已批准插件的哈希写入 approved.json。主机负责保护此文件和拓扑目录。默认构建关闭这两项功能。

```bash
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release \
  -DNEOGRAPH_BUILD_PROGRAM=ON -DNEOGRAPH_BUILD_WASM_NODES=ON \
  -DNEOGRAPH_BUILD_SWAPPABLE_PLUGINS=ON -DNEOGRAPH_BUILD_TESTS=ON \
  -DNEOGRAPH_BUILD_EXAMPLES=OFF -DNEOGRAPH_BUILD_SQLITE=ON -DNEOGRAPH_BUILD_LLM=ON
cmake --build build --target ng_swappable
```

## 执行两次相同的目标

启动 Ego Lite 并将 ego-browser 加入 PATH。用 Docker 构建本地 CPU 版 Blender 镜像。在仓库根目录执行以下命令。Windows 将 DLL 复制到 plugins/active.dll 并运行 ng_swappable.exe。macOS 使用 active.dylib。主机需要能调用 Ego Lite CLI。

```bash
docker build -t neograph-blender:0.18.1 examples/custom_nodes/swappable_plugins/plugins/blender/container
cd build/swappable/Release
cp available/libneograph_ego_lite.so plugins/active.so
./ng_swappable --demo --run web
cp available/libneograph_blender.so plugins/active.so
./ng_swappable --demo --run render
```

每次执行完成后再切换插件。两个适配器在运行时都需要 Python 3。准备好 Blender 镜像后，在 Windows PowerShell 中进入 build/swappable/Release 并执行以下命令。

```powershell
Copy-Item available/neograph_ego_lite.dll plugins/active.dll -Force
./ng_swappable.exe --demo --run web
Copy-Item available/neograph_blender.dll plugins/active.dll -Force
./ng_swappable.exe --demo --run render
```

在 Windows 上使用默认 WSL 发行版的 Docker 时，请先在该发行版构建镜像，并在 PowerShell 中设置 `$env:NEOGRAPH_DEMO_DOCKER_WSL = "1"`。此时 Blender 适配器使用 wsl.exe。默认使用 Windows 的 Docker CLI。

两次执行的程序、JSON 图和目标相同。--demo 使用固定步骤，在左侧放置红色立方体，在右侧放置蓝色球体。浏览器操作内置编辑器并导出画布。Blender 重新打开保存的场景，渲染预览和最终图像。输出在 `runs/<id>/workspace` 下，包括 output.png 和 Blender 场景。演示不调用远程模型。

## 运行结果

两次运行使用相同的主机、目标和拓扑文件，只切换了启用的插件。

| Ego Lite · 900 × 600 | Blender · Docker · 768 × 768 |
| --- | --- |
| ![在浏览器画布上绘制的红色立方体和蓝色球体](outputs/ego_lite/output.png) | ![在 Docker 中使用 Blender 渲染的红色立方体和蓝色球体](outputs/blender/output.png) |

[打开可编辑的 Blender 场景 (.blend)](outputs/blender/scene.blend)

PNG 保留了演示输出的原始像素。场景包含几何体、材质、灯光和相机。在 Blender 中按 F12 即可渲染 768 × 768 图像。

## 运行智能体

在可执行文件目录提供 SchemaProvider 描述文件、允许的视觉模型和目标。只有部署需要密钥时才设置环境变量 NEOGRAPH_API_KEY。目标、已批准的技能、观测结果和预览会发送给所选提供方，使用前请确认数据政策及费用。

```bash
./ng_swappable --descriptor /path/to/descriptor.json --model "$MODEL" \
  --goal "Place a purple sphere to the left of a green cylinder."
```

主图只接收功能摘要。子图中的模型选择从 0 开始的工具编号和 JSON 参数。left 和 right 各指定 shape (cube, sphere, cylinder) 与 color (red, blue, green, orange, purple)。仅开放本地编辑器和以上场景操作。范围外的任务可返回 unsupported。

## 恢复和验证

使用相同的运行 ID、目标、图、模型与插件配合 --resume。SQLite 分开保存 main 和 child。恢复后先观察当前状态，再决定操作。已完成的结果经验证后复用。请勿并发运行同一 ID。最多执行 10 次动作，每次允许调用主机一次，主机期限为 5 分钟。按 Ctrl+C 请求取消。

以 NEOGRAPH_BUILD_TESTS=ON 构建后，CTest 在离线环境下运行。第二条命令使用 --live 实际操作本地浏览器和 Docker。本地 HTTP 服务按脚本返回决策并验证图像请求。模型质量需另行评估。

```bash
ctest --test-dir ../.. -R '^ng_plugin_swap$' --output-on-failure
python3 -B ../../../examples/custom_nodes/swappable_plugins/tests/swap.py \
  ./ng_swappable available/libneograph_ego_lite.so available/libneograph_blender.so \
  testing/libneograph_probe.so --live
```

## 编写插件

导出 [plugin_abi.h](../../../include/neograph/plugin_abi.h) 中的 neograph_plugin_entry_v1 以及可选的 neograph_plugin_query_resources_v1。后者提供借用的清单 JSON、UTF-8 技能、原始 WASM 字节与能力包。主机复制数据，保留模块引用并通过原分配器对应的函数释放返回缓冲区。原有插件仍能通过 NativePlugin 加载。

使用 [CustomNodeLoader](../../../include/neograph/program/custom_node_loader.h) 时声明 schema_version 1、与库一致的 id 和 version、description、capability，以及带唯一名称和描述的 tools。导出一个匹配的能力包。示例还使用 outputs 和 requires。在构建主图前注册加载器。为子图创建独立注册表和产物空间。仅在子图请求中加入批准的 RequiredSkill，将模型输入与主机设置分开。

使用 [wasm_guest.h](../../../include/neograph/wasm_guest.h) 或 [Rust SDK](../../../sdk/wasm_guest_rust/src/lib.rs)。导出 memory、alloc(i32) → i32 以及 run(i32,i32) → i64 或 condition(i32,i32) → i64。高 32 位为输出指针，低 32 位为长度。节点返回 JSON writes，条件返回 route。示例把 action 映射到单个操作，只写入 observation。

## 隔离与依赖

主机直接加载可信的原生代码。将获批哈希列表与插件目录分开管理。技能文本不能授予权限。禁用 WASI 的解释器限制内存和指令数。Docker 只运行 Blender，使用独立工作区、只读根文件系统并关闭网络。浏览器使用 Ego Lite 任务空间。原生插件及主机端 Python 适配器均以用户权限运行，批准前需审查两者。
