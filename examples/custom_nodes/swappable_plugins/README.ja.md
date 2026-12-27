<!-- neograph-i18n: source=examples/custom_nodes/swappable_plugins/README.md locale=ja source_sha256=51ae6f8582f0f738f896a945d0f72bb3997a864a9ed9e094ae729aa794ca55cf -->
# スキルと WASM ノードの切り替え

**Languages:** [English](README.md) | [한국어](README.ko.md) | [日本語](README.ja.md) | [简体中文](README.zh-CN.md)

## 両プラグインのビルド

リポジトリのルートで CMake、C++20、Python 3.9 以上、wasm32 対応の Clang と wasm-ld を使用する。ビルドは承認済みバイナリのハッシュを approved.json に記録する。ホストがこのファイルとトポロジーを管理する。既定では両機能は無効。

```bash
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release \
  -DNEOGRAPH_BUILD_PROGRAM=ON -DNEOGRAPH_BUILD_WASM_NODES=ON \
  -DNEOGRAPH_BUILD_SWAPPABLE_PLUGINS=ON -DNEOGRAPH_BUILD_TESTS=ON \
  -DNEOGRAPH_BUILD_EXAMPLES=OFF -DNEOGRAPH_BUILD_SQLITE=ON -DNEOGRAPH_BUILD_LLM=ON
cmake --build build --target ng_swappable
```

## 同じ目標を 2 回実行

Ego Lite を起動し、ego-browser に PATH を通す。Docker で CPU 用 Blender イメージを構築する。以下はリポジトリのルートで実行する。Windows は DLL を plugins/active.dll にコピーし ng_swappable.exe を実行する。macOS は active.dylib を使う。ホストから Ego Lite CLI を呼び出せることが前提。

```bash
docker build -t neograph-blender:0.18.1 examples/custom_nodes/swappable_plugins/plugins/blender/container
cd build/swappable/Release
cp available/libneograph_ego_lite.so plugins/active.so
./ng_swappable --demo --run web
cp available/libneograph_blender.so plugins/active.so
./ng_swappable --demo --run render
```

プラグインは実行終了後に切り替える。両アダプターとも実行時に Python 3 が必要。Blender イメージを準備し、Windows PowerShell では build/swappable/Release で次を実行する。

```powershell
Copy-Item available/neograph_ego_lite.dll plugins/active.dll -Force
./ng_swappable.exe --demo --run web
Copy-Item available/neograph_blender.dll plugins/active.dll -Force
./ng_swappable.exe --demo --run render
```

Windows で既定の WSL ディストリビューションの Docker を使う場合は、そこでイメージを作成し、PowerShell で `$env:NEOGRAPH_DEMO_DOCKER_WSL = "1"` と指定する。Blender アダプターは wsl.exe を使用する。既定では Windows 版 Docker CLI を使う。

実行ファイル、JSON グラフ、目標は共通。--demo は左に赤い立方体、右に青い球を配置する固定手順。ブラウザは内蔵エディタを操作してキャンバスを出力する。Blender は保存したファイルを開き直し、プレビューと最終画像を描画する。出力先は `runs/<id>/workspace` の output.png と Blender シーン。リモートモデルは呼び出さない。

## 実行結果

同じホスト、目標、トポロジーで、有効なプラグインだけを切り替えて実行した。

| Ego Lite · 900 × 600 | Blender · Docker · 768 × 768 |
| --- | --- |
| ![ブラウザーのキャンバスに描いた赤い立方体と青い球](outputs/ego_lite/output.png) | ![Docker 上の Blender でレンダリングした赤い立方体と青い球](outputs/blender/output.png) |

[編集可能な Blender シーンを開く (.blend)](outputs/blender/scene.blend)

PNG の画素はデモの出力と同一。シーンには立体、マテリアル、ライト、カメラを収録した。Blender で F12 を押すと 768 × 768 の画像がレンダリングされる。

## エージェントの実行

実行ファイルのディレクトリで SchemaProvider の記述ファイル、利用可能な視覚モデルと目標を指定する。必要な場合のみ環境変数 NEOGRAPH_API_KEY を設定する。目標、承認済みスキル、観測結果とプレビューをプロバイダーに送信するため、データ方針と料金を確認する。

```bash
./ng_swappable --descriptor /path/to/descriptor.json --model "$MODEL" \
  --goal "Place a purple sphere to the left of a green cylinder."
```

親は機能の要約を受け取る。子のモデルは 0 始まりのツール番号と JSON 引数を選ぶ。left と right に shape (cube, sphere, cylinder) と color (red, blue, green, orange, purple) を指定する。対象はローカルエディタとこれらのシーン操作に限る。範囲外では unsupported を返せる。

## 復旧と検証

同じ ID、目標、グラフ、モデル、プラグインで --resume を使う。SQLite は main と child を分ける。再開時は現状を確認し、完了済みの成果物を再検証して再利用する。同じ ID の並行実行は避ける。最大 10 回の操作、各操作に 1 回のホスト呼び出し、5 分のホスト期限を設定する。Ctrl+C で中止を要求できる。

NEOGRAPH_BUILD_TESTS=ON の場合、CTest はオフラインで検査する。2 つ目のコマンドは --live で実際のブラウザと Docker を操作する。ローカル HTTP サーバーは決められた応答で画像入力を検査する。モデル品質の評価は別途行う。

```bash
ctest --test-dir ../.. -R '^ng_plugin_swap$' --output-on-failure
python3 -B ../../../examples/custom_nodes/swappable_plugins/tests/swap.py \
  ./ng_swappable available/libneograph_ego_lite.so available/libneograph_blender.so \
  testing/libneograph_probe.so --live
```

## プラグインの作成

[plugin_abi.h](../../../include/neograph/plugin_abi.h) の neograph_plugin_entry_v1 と任意の neograph_plugin_query_resources_v1 を公開する。後者はマニフェスト JSON、UTF-8 スキル、WASM バイト列と機能パックを貸し出す。ホストはデータをコピーし、モジュール参照を維持して返却バッファを専用の解放関数で処理する。従来のプラグインは NativePlugin で利用できる。

[CustomNodeLoader](../../../include/neograph/program/custom_node_loader.h) では schema_version 1、一致する id と version、description、capability、固有名と説明を持つ tools を宣言し、一致するパックを一つ公開する。サンプルでは outputs と requires も使う。親の構築前にローダーを登録する。子に新しいレジストリとアーティファクト領域を与える。承認済み RequiredSkill は子の要求にのみ含め、入力とホスト設定を分ける。

[wasm_guest.h](../../../include/neograph/wasm_guest.h) または [Rust SDK](../../../sdk/wasm_guest_rust/src/lib.rs) を使用する。memory、alloc(i32) → i32 と run(i32,i32) → i64 または condition(i32,i32) → i64 を公開する。出力ポインタを上位 32 ビット、長さを下位 32 ビットに入れる。ノードは JSON writes、条件は route を返す。サンプルは action を一つの操作に対応させ、observation だけに書く。

## 分離と依存関係

ホストは信頼済みネイティブコードを直接ロードする。承認済みハッシュ一覧はプラグインと分けて管理する。スキル文は権限を付与できない。WASI 無効のインタープリタがメモリと命令数を制限する。Docker は Blender を専用領域、読み取り専用ルート、ネットワーク無効で実行する。ブラウザは Ego Lite の作業領域を使う。ネイティブコードとホストの Python アダプターはユーザー権限で動くため、承認前に両方を確認する。
