# UI スレッドへ RPC を直列化する

`vivarium::UiTaskQueue` を使うと、バックグラウンドの RPC ワーカースレッドから受け取ったコマンド・クエリ・トランザクションコールバックを、メインの UI または描画スレッド上で直列実行できます。

`UiTaskQueue` は `std::function<void()>` と `std::mutex` のみで実装されており、Qt・Win32・Dear ImGui・GLFW のいずれにも依存しません。

## 1. HostOptions にキューを接続する

コマンドとクエリの両方を UI スレッドへ送る場合は、`command_ui_queue` と `query_ui_queue` に同じ `UiTaskQueue` を指定します。

```cpp compile
#include "vivarium/vivarium.hpp"

void configure_ui_queue(vivarium::HostOptions& options, vivarium::UiTaskQueue& ui_queue) {
    options.command_ui_queue = &ui_queue;
    options.query_ui_queue = &ui_queue;
}
```

読み取り専用クエリを別スレッドのロックで安全に処理できる場合は、`query_ui_queue` を `nullptr` のままにして並列実行させられます。

## 2. メインループで drain() を呼ぶ

### Qt（QTimer）

```cpp
auto* timer = new QTimer(&main_window);
QObject::connect(timer, &QTimer::timeout, &main_window, [&ui_queue]() {
    ui_queue.drain(/*max_tasks=*/64);
});
timer->start(4);
```

### Win32（PeekMessage ループ）

```cpp
MSG msg{};
while (running) {
    while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
        if (msg.message == WM_QUIT) {
            running = false;
            break;
        }
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    ui_queue.drain(/*max_tasks=*/64);
    Sleep(1);
}
```

### Dear ImGui / GLFW（毎フレーム描画ループ）

```cpp
while (!glfwWindowShouldClose(window)) {
    glfwPollEvents();
    ui_queue.drain(/*max_tasks=*/32);
    render_frame();
    glfwSwapBuffers(window);
}
```

`max_tasks` を指定すると、大量の RPC が連続到着しても描画フレームの応答性を保てます。

## 3. デッドロックを避ける

- メインスレッド上で `host.run_script(...)` や `host.stop()` を同期待機しつつ `ui_queue.drain()` を呼ばない状態にすると、ワーカースレッドが `invoke_sync()` の完了待ちで停止します。
- `host.run_script(...)` は別スレッドで実行するか、`spawn_script(...)` で起動してメインループ側で `drain()` を継続してください。
- 関連するチュートリアルは [GUI イベントループ統合チュートリアル](../tutorials/gui-event-loop-studio.md)、API 詳細は [Host と Context リファレンス](../reference/cpp-host-and-context.md) を参照してください。
