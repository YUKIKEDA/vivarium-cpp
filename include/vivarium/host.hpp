/**
 * @file host.hpp
 * @brief アウトオブプロセス Python プラグインホスト @ref vivarium::Host とスクリプト監視 API
 * を定義します。
 */
#pragma once

#include "vivarium/context.hpp"
#include "vivarium/contract.hpp"
#include "vivarium/export.hpp"
#include "vivarium/host_options.hpp"
#include "vivarium/shared_memory.hpp"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <stop_token>
#include <string>
#include <vector>

namespace vivarium {

/**
 * @brief 監視付き Python スクリプトの 1 行出力データです。
 */
struct ScriptOutputLine {
    /// @brief 標準エラー出力由来なら `true`。
    bool is_stderr = false;
    /// @brief 出力行テキスト。
    std::string line;
};

/**
 * @brief 監視付き Python スクリプトの実行終了結果です。
 */
struct ScriptResult {
    /// @brief プロセス終了コード。
    int exit_code = -1;
    /// @brief タイムアウトにより終了されたか。
    bool timed_out = false;
    /// @brief キャンセルにより終了されたか。
    bool cancelled = false;
    /// @brief 上限バイト数までラッチ付きで捕捉された標準出力。
    std::string standard_output;
    /// @brief 上限バイト数までラッチ付きで捕捉された標準エラー出力。
    std::string standard_error;
};

/**
 * @brief 監視付き Python サブプロセス実行オプションです。
 */
struct ScriptOptions {
    /// @brief 実行する `.py` スクリプトパス。
    std::string script_path;
    /// @brief Python 実行ファイル明示オーバーライド（空時は自動解決）。
    std::string python_executable;
    /// @brief 同梱 Python 探索起点ディレクトリ（空時は実行ファイル近傍）。
    std::string app_base_directory;
    /// @brief 生成済み Python SDK ルートディレクトリ（`PYTHONPATH` へ追加）。
    std::string sdk_directory;
    /// @brief スクリプト引数一覧。
    std::vector<std::string> args;
    /// @brief 追加／上書き環境変数（`std::nullopt` は削除）。
    std::map<std::string, std::optional<std::string>> environment;
    /// @brief 実行タイムアウト時間（0 以下は無制限）。
    std::chrono::milliseconds timeout{0};
    /// @brief 標準出力／エラーそれぞれの最大捕捉バイト数（既定 1 MiB）。
    std::size_t max_captured_output_bytes = 1024ULL * 1024ULL;
    /// @brief 行出力ごとのリアルタイムコールバック（任意）。
    std::function<void(const ScriptOutputLine&)> on_output;
};

/**
 * @brief ローカル
 * IPC・認証・並行実行・共有メモリ・スクリプト監視を統合するアウトオブプロセスホストです。
 */
class Host {
  public:
    /// @brief サポートするワイヤプロトコルバージョン。
    static constexpr const char* kProtocolVersion = "1.0";

    /**
     * @brief 契約と設定を指定してホストを構築します。
     * @param contract 公開 RPC 契約（コピー保持せず構築時に検証・コピー）。
     * @param options ホスト動作設定。
     * @param transaction_handler 任意のトランザクションコールバック実装。
     */
    VIVARIUM_API explicit Host(const Contract& contract, HostOptions options = {},
                               TransactionHandler* transaction_handler = nullptr);

    Host(const Host&) = delete;
    Host& operator=(const Host&) = delete;

    /// @brief ホストを安全に停止し全リソースを解放します。
    VIVARIUM_API ~Host();

    /**
     * @brief IPC リスナー、受付ループ、任意のセッションディスカバリ JSON を開始します。
     * @throws VivariumException 既に起動済み／破棄済み、またはバインド失敗時。
     */
    VIVARIUM_API void start();

    /**
     * @brief ホストを冪等に停止し、全セッション・スクリプト・一時ファイルを回収します。
     */
    VIVARIUM_API void stop();

    /**
     * @brief @ref start 後の Named Pipe / Unix Domain Socket エンドポイントを取得します。
     * @return エンドポイント文字列。
     */
    [[nodiscard]] VIVARIUM_API const std::string& endpoint() const noexcept;

    /**
     * @brief 認証トークン文字列を取得します。
     * @return トークン文字列。
     */
    [[nodiscard]] VIVARIUM_API const std::string& auth_token() const noexcept;

    /**
     * @brief ホスト固有インスタンス ID を取得します。
     * @return インスタンス ID 文字列。
     */
    [[nodiscard]] VIVARIUM_API const std::string& instance_id() const noexcept;

    /**
     * @brief 書き出し済みセッションディスカバリ JSON パスを取得します。
     * @return ファイルパス（無効時は空）。
     */
    [[nodiscard]] VIVARIUM_API const std::string& session_file_path() const noexcept;

    /**
     * @brief 認証済み全セッションへ JSON イベント通知を非ブロッキング配信します。
     * @param topic イベントトピック名。
     * @param payload JSON ペイロード。
     */
    VIVARIUM_API void publish_event_json(std::string_view topic, const nlohmann::json& payload);

    /**
     * @brief 型付きイベントを全セッションへブロードキャストします。
     * @tparam TPayload `Serializable` を満たすペイロード型。
     * @param topic イベントトピック名。
     * @param payload ペイロードインスタンス。
     */
    template <Serializable TPayload>
    void publish_event(std::string_view topic, const TPayload& payload) {
        publish_event_json(topic, to_json_value(payload));
    }

    /**
     * @brief ホスト所有または指定セッション所有の共有メモリバイトバッファを確保します。
     * @param byte_length バイト長。
     * @param client_read_only ゲスト側で読み取り専用にするか。
     * @param owner_session_id 所有セッション ID（0 はホスト所有）。
     * @return ピン留め済み @ref SharedBlob 。
     */
    [[nodiscard]] VIVARIUM_API SharedBlob alloc_blob(std::int64_t byte_length,
                                                     bool client_read_only = false,
                                                     std::uint64_t owner_session_id = 0);

    /**
     * @brief ホスト所有または指定セッション所有のテンソルを確保します。
     * @tparam T 要素型。
     * @param shape テンソル形状。
     * @param client_read_only ゲスト側で読み取り専用にするか。
     * @param owner_session_id 所有セッション ID（0 はホスト所有）。
     * @return ピン留め済み @ref SharedTensor 。
     */
    template <typename T>
    [[nodiscard]] SharedTensor<T> alloc_tensor(std::span<const std::int64_t> shape,
                                               bool client_read_only = false,
                                               std::uint64_t owner_session_id = 0) {
        return shared_memory().alloc_tensor<T>(shape, client_read_only, owner_session_id);
    }

    /**
     * @brief 既存 @ref BlobRef を検証・ピン留めします。
     * @param ref 入力記述子。
     * @return ピン留め済み @ref SharedBlob 。
     */
    [[nodiscard]] VIVARIUM_API SharedBlob pin_blob(const BlobRef& ref);

    /**
     * @brief 既存 @ref TensorRef を検証・ピン留めします。
     * @tparam T 期待要素型。
     * @param ref 入力記述子。
     * @return ピン留め済み @ref SharedTensor 。
     */
    template <typename T> [[nodiscard]] SharedTensor<T> pin_tensor(const TensorRef& ref) {
        return shared_memory().pin_tensor<T>(ref);
    }

    /**
     * @brief ホスト所有等の共有メモリリースを解放します。
     * @param lease_id 解放対象リース ID。
     * @return 解放した場合 `true`。
     */
    VIVARIUM_API bool release_lease(const std::string& lease_id);

    /**
     * @brief 内部 @ref SharedMemoryManager への参照を取得します。
     * @return 共有メモリマネージャー参照。
     */
    [[nodiscard]] VIVARIUM_API SharedMemoryManager& shared_memory() noexcept;

    /**
     * @brief 監視付き Python スクリプトをバックグラウンド起動して ID を返します。
     * @param options スクリプト起動設定。
     * @return スクリプト監視 ID。
     */
    VIVARIUM_API std::uint64_t spawn_script(const ScriptOptions& options);

    /**
     * @brief 指定スクリプトと子孫プロセスツリーを強制終了します。
     * @param script_id 終了対象スクリプト ID。
     */
    VIVARIUM_API void kill_script(std::uint64_t script_id);

    /**
     * @brief 監視付き Python スクリプトを実行し終了まで待機します。
     * @param options スクリプト実行設定。
     * @param stop_token 任意の協調キャンセルトークン。
     * @return 実行結果 @ref ScriptResult 。
     */
    VIVARIUM_API ScriptResult run_script(const ScriptOptions& options,
                                         std::stop_token stop_token = {});

    /**
     * @brief 監視付き Python スクリプトの出力行をコールバックへ流しながら実行完了を待ちます。
     * @param options スクリプト実行設定。
     * @param on_line 行出力コールバック。
     * @param stop_token 任意の協調キャンセルトークン。
     * @return 実行結果 @ref ScriptResult 。
     */
    VIVARIUM_API ScriptResult stream_script(const ScriptOptions& options,
                                            std::function<void(const ScriptOutputLine&)> on_line,
                                            std::stop_token stop_token = {});

  private:
    /// @brief Pimpl 実装構造体。
    struct Impl;
    /// @brief 内部状態保持ポインタ。
    std::unique_ptr<Impl> impl_;
};

} // namespace vivarium
