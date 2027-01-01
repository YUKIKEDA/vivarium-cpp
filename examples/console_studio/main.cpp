/**
 * @file main.cpp
 * @brief vivarium-cpp コンソールサンプル（RPC・型付きエラー・バッチ Tx・イベント・共有メモリ）。
 */
#include "vivarium/vivarium.hpp"

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <iostream>
#include <mutex>
#include <numeric>
#include <string>
#include <variant>
#include <vector>

namespace studio {

/** @brief ノート文字列配列。 */
struct NoteItem {
    int id = 0;
    std::string text;
};

/** @brief テキスト検証エラーバリアント。 */
struct InvalidTextError {
    std::string reason;
};

/** @brief ドメインエラー判別共用体。 */
using StudioError = std::variant<InvalidTextError>;

} // namespace studio

VIVARIUM_REGISTER_STRUCT(studio::NoteItem, "NoteItem", "ノート項目。",
                         VIVARIUM_FIELD(studio::NoteItem, id, "id", "ノート ID。"),
                         VIVARIUM_FIELD(studio::NoteItem, text, "text", "ノート本文。"));

VIVARIUM_REGISTER_STRUCT(studio::InvalidTextError, "InvalidTextError", "不正なノート本文エラー。",
                         VIVARIUM_FIELD(studio::InvalidTextError, reason, "reason", "理由。"));

VIVARIUM_REGISTER_UNION(studio::StudioError, "StudioError", "kind", "スタジオドメインエラー。",
                        VIVARIUM_VARIANT("invalid_text", studio::InvalidTextError));

/** @brief Undo/Redo スナップショット対応のサンプルドキュメント。 */
class StudioState final : public vivarium::TransactionHandler {
  public:
    studio::NoteItem add_note(const std::string& text) {
        if (text.find_first_not_of(" \t\r\n") == std::string::npos) {
            throw vivarium::DomainException<studio::StudioError>(
                studio::InvalidTextError{"テキストを空にできません。"}, "Invalid note text");
        }
        std::lock_guard lock(mutex_);
        ++next_id_;
        studio::NoteItem item{next_id_, text};
        notes_.push_back(item);
        return item;
    }

    std::vector<studio::NoteItem> list_notes() const {
        std::lock_guard lock(mutex_);
        return notes_;
    }

    void begin(std::uint64_t, const std::string&) override {
        std::lock_guard lock(mutex_);
        snapshot_notes_ = notes_;
        snapshot_id_ = next_id_;
    }

    void commit(std::uint64_t) override {
        std::lock_guard lock(mutex_);
        snapshot_notes_.clear();
    }

    void rollback(std::uint64_t) override {
        std::lock_guard lock(mutex_);
        notes_ = snapshot_notes_;
        next_id_ = snapshot_id_;
        snapshot_notes_.clear();
    }

  private:
    mutable std::mutex mutex_;
    int next_id_ = 0;
    std::vector<studio::NoteItem> notes_;
    int snapshot_id_ = 0;
    std::vector<studio::NoteItem> snapshot_notes_;
};

int main(int argc, char** argv) {
    try {
        StudioState state;
        vivarium::Host* host_ptr = nullptr;
        vivarium::Contract contract("studio");
        contract.event<studio::NoteItem>("note.added", "ノートが追加されたときの通知。");

        contract.command(
            "note.add",
            [&](const std::string& text) {
                auto item = state.add_note(text);
                if (host_ptr != nullptr) {
                    host_ptr->publish_event("note.added", item);
                }
                return item;
            },
            vivarium::Arg<std::string>("text", "追加するノート本文。"),
            vivarium::Doc("ノートを追加してイベントを配信します。"),
            vivarium::Throws<studio::StudioError>{});

        contract.query(
            "note.list", [&]() { return state.list_notes(); },
            vivarium::Doc("登録済みノート一覧を取得します。"));

        contract.query(
            "task.compute",
            [](vivarium::ProgressReporter progress, int steps) {
                for (int i = 1; i <= steps; ++i) {
                    progress.report(static_cast<double>(i) / static_cast<double>(steps),
                                    "step " + std::to_string(i));
                }
                return steps;
            },
            vivarium::Arg<int>("steps", 3, "進捗ステップ数。"),
            vivarium::Doc("進捗通知付き計算を実行します。"));

        contract.query(
            "tensor.alloc_f32",
            [](vivarium::RequestContext& ctx, std::int64_t count, float fill) {
                const std::int64_t shape[1] = {count};
                auto t = ctx.alloc_tensor<float>(shape);
                std::fill(t.span().begin(), t.span().end(), fill);
                t.flush();
                return t.descriptor();
            },
            vivarium::Arg<std::int64_t>("count", "要素数。"),
            vivarium::Arg<float>("fill", 0.0f, "初期値。"),
            vivarium::Doc("float32 共有メモリテンソルを確保して初期化します。"));

        contract.query(
            "tensor.sum_f32",
            [](vivarium::RequestContext& ctx, const vivarium::TensorRef& ref) {
                auto t = ctx.pin_tensor<float>(ref);
                auto s = t.read_only_span();
                return std::accumulate(s.begin(), s.end(), 0.0);
            },
            vivarium::Arg<vivarium::TensorRef>("tensor", "合計対象テンソル記述子。"),
            vivarium::Doc("ゼロコピーでテンソル要素の合計値を計算します。"));

        if (argc >= 3 && std::string(argv[1]) == "--export-sdk") {
            contract.export_python_sdk(argv[2]);
            return 0;
        }

        const auto sdk_dir = std::filesystem::temp_directory_path() / "vivarium_cpp_console_sdk";
        contract.export_python_sdk(sdk_dir.string());

        vivarium::HostOptions opts;
        opts.window_title = "vivarium-cpp Console Studio";
        vivarium::Host host(contract, opts, &state);
        host_ptr = &host;
        host.start();

        const auto exe_dir = std::filesystem::absolute(argv[0]).parent_path();
        const auto script = exe_dir / "plugins" / "demo.py";
        vivarium::ScriptOptions s_opts;
        s_opts.script_path = script.string();
        s_opts.sdk_directory = sdk_dir.string();
        s_opts.timeout = std::chrono::seconds(30);
        s_opts.on_output = [](const vivarium::ScriptOutputLine& line) {
            (line.is_stderr ? std::cerr : std::cout) << line.line << "\n";
        };
        const auto res = host.run_script(s_opts);
        host.stop();
        std::filesystem::remove_all(sdk_dir);
        return (res.timed_out || res.cancelled) ? 1 : res.exit_code;
    } catch (const std::exception& ex) {
        std::cerr << "console_studio error: " << ex.what() << "\n";
        return 1;
    }
}
