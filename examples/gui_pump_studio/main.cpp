/**
 * @file main.cpp
 * @brief Qt / Win32 / ImGui 等のメインイベントループへ `UiTaskQueue` で直列化する GUI
 * 模擬サンプルです。
 */
#include "vivarium/vivarium.hpp"

#include <atomic>
#include <chrono>
#include <filesystem>
#include <iostream>
#include <stack>
#include <string>
#include <thread>
#include <vector>

namespace gui_studio {

struct Shape {
    std::string name;
    double x = 0.0;
    double y = 0.0;
};

} // namespace gui_studio

VIVARIUM_REGISTER_STRUCT(gui_studio::Shape, "Shape", "キャンバス上の図形。",
                         VIVARIUM_FIELD(gui_studio::Shape, name, "name", "図形名。"),
                         VIVARIUM_FIELD(gui_studio::Shape, x, "x", "X 座標。"),
                         VIVARIUM_FIELD(gui_studio::Shape, y, "y", "Y 座標。"));

class CanvasDocument final : public vivarium::TransactionHandler {
  public:
    explicit CanvasDocument(std::thread::id ui_thread) : ui_thread_(ui_thread) {}

    void ensure_ui_thread() const {
        if (std::this_thread::get_id() != ui_thread_) {
            throw std::runtime_error("UI スレッド外からキャンバス状態へアクセスしました。");
        }
    }

    void add_shape(gui_studio::Shape shape) {
        ensure_ui_thread();
        shapes_.push_back(std::move(shape));
    }

    bool undo() {
        ensure_ui_thread();
        if (undo_stack_.empty())
            return false;
        shapes_ = undo_stack_.top();
        undo_stack_.pop();
        return true;
    }

    std::vector<gui_studio::Shape> list_shapes() const {
        ensure_ui_thread();
        return shapes_;
    }

    void set_heatmap(int width, int height, std::vector<float> pixels) {
        ensure_ui_thread();
        heatmap_w_ = width;
        heatmap_h_ = height;
        heatmap_ = std::move(pixels);
    }

    int heatmap_width() const { return heatmap_w_; }
    int heatmap_height() const { return heatmap_h_; }

    void begin(std::uint64_t, const std::string&) override {
        ensure_ui_thread();
        active_snapshot_ = shapes_;
    }

    void commit(std::uint64_t) override {
        ensure_ui_thread();
        undo_stack_.push(active_snapshot_);
        active_snapshot_.clear();
    }

    void rollback(std::uint64_t) override {
        ensure_ui_thread();
        shapes_ = active_snapshot_;
        active_snapshot_.clear();
    }

  private:
    std::thread::id ui_thread_;
    std::vector<gui_studio::Shape> shapes_;
    std::vector<gui_studio::Shape> active_snapshot_;
    std::stack<std::vector<gui_studio::Shape>> undo_stack_;
    int heatmap_w_ = 0;
    int heatmap_h_ = 0;
    std::vector<float> heatmap_;
};

int main(int, char** argv) {
    try {
        vivarium::UiTaskQueue ui_queue;
        CanvasDocument doc(std::this_thread::get_id());
        vivarium::Contract contract("gui_studio");

        contract.command(
            "canvas.add_shape",
            [&](const std::string& name, double x, double y) { doc.add_shape({name, x, y}); },
            vivarium::Arg<std::string>("name", "図形名。"), vivarium::Arg<double>("x", "X 座標。"),
            vivarium::Arg<double>("y", "Y 座標。"),
            vivarium::Doc("UI スレッド上で図形を追加します。"));

        contract.query(
            "canvas.list", [&]() { return doc.list_shapes(); },
            vivarium::Doc("現在の図形一覧を取得します。"));

        contract.command(
            "canvas.undo", [&]() { return doc.undo(); },
            vivarium::Doc("直前のトランザクションを取り消します。"));

        contract.command(
            "heatmap.commit",
            [&](vivarium::RequestContext& ctx, const vivarium::TensorRef& ref) {
                doc.ensure_ui_thread();
                if (ref.shape.size() != 2) {
                    throw vivarium::RpcException(vivarium::ErrorCode::ValidationError,
                                                 "2D テンソルが必要です。");
                }
                auto t = ctx.pin_tensor<float>(ref);
                auto span = t.read_only_span();
                doc.set_heatmap(static_cast<int>(ref.shape[1]), static_cast<int>(ref.shape[0]),
                                std::vector<float>(span.begin(), span.end()));
            },
            vivarium::Arg<vivarium::TensorRef>("tensor", "2D ヒートマップテンソル。"),
            vivarium::Doc("ゼロコピー共有メモリから 2D ヒートマップを取り込みます。"));

        const auto sdk_dir = std::filesystem::temp_directory_path() / "vivarium_cpp_gui_sdk";
        contract.export_python_sdk(sdk_dir.string());

        vivarium::HostOptions opts;
        opts.window_title = "vivarium-cpp GUI Pump Studio";
        opts.command_ui_queue = &ui_queue;
        opts.query_ui_queue = &ui_queue;
        opts.allow_interactive_transactions = true; // Experimental Opt-in
        vivarium::Host host(contract, opts, &doc);
        host.start();

        const auto script =
            std::filesystem::absolute(argv[0]).parent_path() / "plugins" / "spiral_and_heatmap.py";
        vivarium::ScriptOptions s_opts;
        s_opts.script_path = script.string();
        s_opts.sdk_directory = sdk_dir.string();
        s_opts.timeout = std::chrono::seconds(30);

        std::atomic<bool> done{false};
        vivarium::ScriptResult res;
        std::thread runner([&]() {
            res = host.run_script(s_opts);
            done.store(true);
        });

        // Qt / Win32 / ImGui メインループ相当: ワーカからの UI タスクを逐次ドレインする。
        while (!done.load()) {
            ui_queue.drain();
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        ui_queue.drain();
        runner.join();

        host.stop();
        std::filesystem::remove_all(sdk_dir);

        if (res.exit_code != 0 || doc.heatmap_width() != 32 || doc.heatmap_height() != 32) {
            std::cerr << "GUI smoke failed: exit=" << res.exit_code
                      << " stderr=" << res.standard_error << "\n";
            return 1;
        }
        std::cout << res.standard_output;
        return 0;
    } catch (const std::exception& ex) {
        std::cerr << "gui_pump_studio error: " << ex.what() << "\n";
        return 1;
    }
}
