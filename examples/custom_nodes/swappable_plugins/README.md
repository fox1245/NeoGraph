# Swapping a skill and its WASM node

**Languages:** [English](README.md) | [한국어](README.ko.md) | [日本語](README.ja.md) | [简体中文](README.zh-CN.md)

## Build both plugins

From the repository root, use CMake, a C++20 toolchain, Python 3.9+, Clang with wasm32 and wasm-ld. The build pins the approved binaries in approved.json. Protect this host-owned file and the topology directory. The standard build leaves both optional features off.

```bash
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release \
  -DNEOGRAPH_BUILD_PROGRAM=ON -DNEOGRAPH_BUILD_WASM_NODES=ON \
  -DNEOGRAPH_BUILD_SWAPPABLE_PLUGINS=ON -DNEOGRAPH_BUILD_TESTS=ON \
  -DNEOGRAPH_BUILD_EXAMPLES=OFF -DNEOGRAPH_BUILD_SQLITE=ON -DNEOGRAPH_BUILD_LLM=ON
cmake --build build --target ng_swappable
```

## Run one goal twice

Start Ego Lite and put ego-browser on PATH. Build the local CPU Blender image with Docker. Run the commands below from the repository root. On Windows copy the corresponding DLL to plugins/active.dll and run ng_swappable.exe. On macOS use active.dylib. The Ego Lite CLI must be reachable on the selected host.

```bash
docker build -t neograph-blender:0.18.1 examples/custom_nodes/swappable_plugins/plugins/blender/container
cd build/swappable/Release
cp available/libneograph_ego_lite.so plugins/active.so
./ng_swappable --demo --run web
cp available/libneograph_blender.so plugins/active.so
./ng_swappable --demo --run render
```

Switch plugins between runs. Both adapters require Python 3 at runtime. In PowerShell, start in build/swappable/Release and use these commands after building the Blender image.

```powershell
Copy-Item available/neograph_ego_lite.dll plugins/active.dll -Force
./ng_swappable.exe --demo --run web
Copy-Item available/neograph_blender.dll plugins/active.dll -Force
./ng_swappable.exe --demo --run render
```

For a Windows host with Docker in the default WSL distribution, build the image there and set `$env:NEOGRAPH_DEMO_DOCKER_WSL = "1"` in PowerShell. The Blender adapter uses wsl.exe for that run. The default uses the native Docker CLI.

The two invocations use the same executable, JSON graphs and goal. The offline --demo recipe requests a red cube to the left of a blue sphere. The browser changes controls in the embedded editor and exports the canvas. Blender reopens the saved file for preview and final render. Look under `runs/<id>/workspace` for output.png and the Blender scene. The demo uses no remote model.

## Example outputs

Both runs used the same host, goal and topology files. Only the active plugin changed.

| Ego Lite · 900 × 600 | Blender · Docker · 768 × 768 |
| --- | --- |
| ![Red cube and blue sphere drawn on the browser canvas](outputs/ego_lite/output.png) | ![Red cube and blue sphere rendered with Blender in Docker](outputs/blender/output.png) |

[Open the editable Blender scene (.blend)](outputs/blender/scene.blend)

The PNGs retain the pixels from the demo. The scene includes the geometry, materials, light and camera. Press F12 in Blender to render the 768 × 768 image.

## Run an agent

From the executable directory pass a SchemaProvider descriptor file, its admitted vision model and a goal. Set NEOGRAPH_API_KEY in the environment only if your deployment needs it. The configured provider receives the goal, approved skill, observations and preview. Check its data policy and billing first.

```bash
./ng_swappable --descriptor /path/to/descriptor.json --model "$MODEL" \
  --goal "Place a purple sphere to the left of a green cylinder."
```

The parent sees a capability summary. Inside the child the model selects a zero-based tool index and a JSON arguments object. Each scene has left and right, each with shape (cube, sphere, cylinder) and color (red, blue, green, orange, purple). Other goals can return unsupported. Only the local editor and these scene operations are exposed.

## Recovery and verification

Use --resume with the same run ID, goal, graph, model and plugin. SQLite keeps separate main and child threads. A resumed child inspects current state before acting. Verified completed results are reused. Do not run the same ID concurrently. Each child gets ten actions, one host call per action and a five-minute host deadline. Ctrl+C requests cancellation.

With NEOGRAPH_BUILD_TESTS=ON, CTest runs offline. The second command uses --live to operate the local browser and Docker. A local HTTP server supplies scripted decisions and checks the vision request. Assess model quality separately.

```bash
ctest --test-dir ../.. -R '^ng_plugin_swap$' --output-on-failure
python3 -B ../../../examples/custom_nodes/swappable_plugins/tests/swap.py \
  ./ng_swappable available/libneograph_ego_lite.so available/libneograph_blender.so \
  testing/libneograph_probe.so --live
```

## Author a plugin

Export neograph_plugin_entry_v1 and optionally neograph_plugin_query_resources_v1 from [plugin_abi.h](../../../include/neograph/plugin_abi.h). The latter returns borrowed manifest JSON, UTF-8 skill text, raw WASM bytes and capability packs. Copying the spans and keeping a module lease lets the host release returned buffers through their own allocator. Existing entry-only plugins remain usable via NativePlugin.

For [CustomNodeLoader](../../../include/neograph/program/custom_node_loader.h), declare schema_version 1, id and version matching the library, description, capability and tools with unique names and descriptions. Export exactly one matching pack. The example also uses outputs and requires. Register the loader before building the parent. Construct a fresh child registry, pass an artifact arena and place the approved RequiredSkill only in the child request. Keep input data out of the host context.

Compile the guest with [wasm_guest.h](../../../include/neograph/wasm_guest.h) or the [Rust SDK](../../../sdk/wasm_guest_rust/src/lib.rs). Export memory, alloc(i32) → i32 and run(i32,i32) → i64 or condition(i32,i32) → i64. Pack the output pointer into the top 32 bits and length into the bottom 32. A node returns JSON writes and a condition returns a route. The sample guest maps the action channel to one operation and writes only observation.

## Isolation and dependencies

The host directly loads trusted native code. Keep the hash approval list independent of the plugin directory. Skill text cannot grant a capability. The zero-WASI interpreter bounds guest memory and fuel. Docker runs only Blender with a private writable workspace, no network and a read-only root. The browser uses an Ego Lite task space. A native plugin and the host-side Python adapter still run with user privileges. Review both before approving a hash.
