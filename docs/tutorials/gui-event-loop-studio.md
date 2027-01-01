# チュートリアル: UI イベントループと共有メモリテンソルを統合する

このチュートリアルでは、Qt / Win32 / Dear ImGui などのメインスレッド専用ドキュメントに対して、Python プラグインからの図形追加と 2D テンソル更新を安全に直列化する構成を組み立てます。

動作する完全な実装はリポジトリ内の `examples/gui_pump_studio/main.cpp` にあります。

## 1. 状態モデルと TransactionHandler を用意する

メインスレッド以外からのアクセスを即座に検知できるよう、UI スレッド ID を保持するドキュメントクラスを定義します。

```cpp compile
#include <stack>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#include "vivarium/vivarium.hpp"

struct Shape {
    std::string name;
    double x = 0.0;
    double y = 0.0;
};

VIVARIUM_REGISTER_STRUCT(Shape, "Shape", "キャンバス上の図形。",
                         VIVARIUM_FIELD(Shape, name, "name", "図形名。"),
                         VIVARIUM_FIELD(Shape, x, "x", "X 座標。"),
                         VIVARIUM_FIELD(Shape, y, "y", "Y 座標。"));

class CanvasDocument final : public vivarium::TransactionHandler {
  public:
    explicit CanvasDocument(std::thread::id ui_thread) : ui_thread_(ui_thread) {}

    void ensure_ui_thread() const {
        if (std::this_thread::get_id() != ui_thread_) {
            throw std::runtime_error("UI スレッド外からアクセスしました。");
        }
    }

    void add_shape(Shape s) {
        ensure_ui_thread();
        shapes_.push_back(std::move(s));
    }

    void begin(std::uint64_t, const std::string&) override {
        ensure_ui_thread();
        snapshot_ = shapes_;
    }

    void commit(std::uint64_t) override {
        ensure_ui_thread();
        undo_stack_.push(snapshot_);
        snapshot_.clear();
    }

    void rollback(std::uint64_t) override {
        ensure_ui_thread();
        shapes_ = snapshot_;
        snapshot_.clear();
    }

  private:
    std::thread::id ui_thread_;
    std::vector<Shape> shapes_;
    std::vector<Shape> snapshot_;
    std::stack<std::vector<Shape>> undo_stack_;
};
```

## 2. UiTaskQueue を HostOptions に配線する

`vivarium::UiTaskQueue` を `command_ui_queue` と `query_ui_queue` に渡すと、RPC ハンドラとトランザクションコールバックが UI スレッドの `drain()` 呼び出し上で実行されます。

```cpp compile
#include <atomic>
#include <chrono>
#include <thread>

#include "vivarium/vivarium.hpp"

void run_with_ui_pump(vivarium::Contract& contract, const vivarium::ScriptOptions& script_opts) {
    vivarium::UiTaskQueue ui_queue;
    vivarium::HostOptions options;
    options.command_ui_queue = &ui_queue;
    options.query_ui_queue = &ui_queue;

    vivarium::Host host(contract, options);
    host.start();

    std::atomic<bool> done{false};
    std::thread runner([&]() {
        (void)host.run_script(script_opts);
        done.store(true);
    });

    while (!done.load()) {
        ui_queue.drain();
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    ui_queue.drain();
    runner.join();
    host.stop();
}
```

## 3. サンプルを実行して結果を確認する

ビルド済みリポジトリで `vivarium_gui_pump_studio` を実行します。

```powershell
./build/vivarium_gui_pump_studio
```

出力は次のとおりです。

```text
GUI_PUMP_DEMO_OK heatmap=32x32
```

## 関連ドキュメント

- フレームワーク別の `UiTaskQueue` 接続例は [UI スレッドへ RPC を直列化する](../how-to/ui-thread-marshaling.md) を参照してください。
- 対話型トランザクションを Opt-in する際の注意点は [トランザクションとロールバックを使う](../how-to/transactions-and-rollback.md) を参照してください。
