/**
 * @file host_options.hpp
 * @brief @ref vivarium::Host の待受・認証・並行制御・クォータ設定構造体を定義します。
 */
#pragma once

#include "vivarium/context.hpp"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>

namespace vivarium {

/**
 * @brief @ref Host の各種動作設定を保持します。
 */
struct HostOptions {
    /// @brief 既定の最大フレームサイズ（64 MiB）。
    static constexpr std::size_t kDefaultMaxFrameBytes = 64ULL * 1024ULL * 1024ULL;
    /// @brief 既定の 1 セッションあたり最大共有メモリリース数。
    static constexpr std::size_t kDefaultMaxLeasesPerSession = 1024;
    /// @brief 既定の 1 セッションあたり最大待機 RPC 応答件数。
    static constexpr std::size_t kDefaultMaxPendingResponsesPerSession = 8192;
    /// @brief 既定のバッチトランザクション最大コマンド数。
    static constexpr std::size_t kDefaultMaxBatchCommands = 4096;

    /// @brief カスタム Named Pipe または Unix Domain Socket パス（空時は自動生成）。
    std::string custom_endpoint;
    /// @brief カスタム認証トークン（空時は暗号学的 256-bit 乱数）。
    std::string custom_auth_token;
    /// @brief ディスカバリ JSON および `rpc.ping` に公開するウィンドウタイトル。
    std::string window_title;
    /// @brief 外部 VS Code / Jupyter アタッチ用ディスカバリ JSON を書き出すかどうか。
    bool enable_session_discovery = false;
    /// @brief ディスカバリ JSON 配置先ルートディレクトリのオーバーライド。
    std::string session_discovery_base_dir;
    /// @brief POSIX 共有メモリ配置ディレクトリのオーバーライド。
    std::string shared_memory_dir;
    /// @brief POSIX Unix Domain Socket 配置ディレクトリのオーバーライド。
    std::string xdg_runtime_dir;

    /// @brief LSP `Content-Length` 最大ペイロードバイト数。
    std::size_t max_frame_bytes = kDefaultMaxFrameBytes;
    /// @brief 同時認証済みセッション上限（0 は無制限）。
    std::size_t max_concurrent_sessions = 0;
    /// @brief 1 セッションあたりの最大通知キュー件数（超過時は非ブロッキング破棄）。
    std::size_t max_buffered_notifications_per_session = 4096;
    /// @brief 1 セッションあたりの最大待機 RPC 応答件数（超過時は切断、0 は無制限）。
    std::size_t max_pending_responses_per_session = kDefaultMaxPendingResponsesPerSession;
    /// @brief 単一バッチトランザクションの最大コマンド数（0 は無制限）。
    std::size_t max_batch_commands = kDefaultMaxBatchCommands;

    /// @brief 単一 RPC リクエストの最大実行時間（0 以下は無制限）。
    std::chrono::milliseconds request_timeout{0};
    /// @brief 未認証接続のハンドシェイクタイムアウト（既定 15 秒）。
    std::chrono::milliseconds handshake_timeout{15000};

    /**
     * @brief 実験的（Experimental /
     * Opt-in）な対話型トランザクション（`rpc.tx.begin`）を許可するか。
     *
     * 既定値は `false` です。バッチトランザクション（`rpc.batch_transaction`）は
     * この設定に関わらず常に有効です。
     */
    bool allow_interactive_transactions = false;

    /**
     * @brief 対話型トランザクションのアイドル自動ロールバック時間（既定 30 秒、0 以下は無制限）。
     */
    std::chrono::milliseconds interactive_transaction_timeout{30000};

    /// @brief 1 セッションあたりの最大共有メモリリース数（0 バイト仮想リース含む）。
    std::size_t max_leases_per_session = kDefaultMaxLeasesPerSession;
    /// @brief 1 セッションあたりの最大共有メモリバイト数（0 は無制限）。
    std::int64_t max_shm_bytes_per_session = 0;
    /// @brief ホスト全体の最大共有メモリバイト数（0 は無制限）。
    std::int64_t max_total_shm_bytes = 0;

    /// @brief 未処理例外の元メッセージを `-32603` 応答へ含めるかどうか（非信頼プラグイン時は
    /// `false` 推奨）。
    bool include_exception_details = true;

    /// @brief コマンド・Tx コールバックを UI スレッドへ直列化するための任意キュー。
    UiTaskQueue* command_ui_queue = nullptr;
    /// @brief クエリを UI スレッドへ直列化するための任意キュー。
    UiTaskQueue* query_ui_queue = nullptr;

    /// @brief ゲストセッション切断時に呼び出される任意コールバック。
    std::function<void(std::uint64_t)> on_session_closed;
};

} // namespace vivarium
