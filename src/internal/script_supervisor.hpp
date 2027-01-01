/**
 * @file script_supervisor.hpp
 * @brief 監視付き Python サブプロセスの起動・固定長チャンク捕捉・プロセスツリー終了を管理します。
 */
#pragma once

#include "vivarium/export.hpp"
#include "vivarium/host.hpp"

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <stop_token>
#include <string>
#include <thread>

namespace vivarium::internal {

/**
 * @brief 起動済み 1 Python サブプロセスのライフサイクル管理オブジェクトです。
 */
class ActiveScript {
  public:
    /**
     * @brief プロセスを起動して監視スレッドを開始します。
     * @param script_id 監視 ID。
     * @param options 実行設定。
     * @param env_prefix 環境変数接頭辞。
     * @param endpoint IPC エンドポイント。
     * @param auth_token 認証トークン。
     * @param stop_token 任意のキャンセルトークン。
     * @return 起動済み @ref ActiveScript 。
     */
    VIVARIUM_API static std::shared_ptr<ActiveScript>
    start(std::uint64_t script_id, const ScriptOptions& options, const std::string& env_prefix,
          const std::string& endpoint, const std::string& auth_token,
          std::stop_token stop_token = {});

    VIVARIUM_API ~ActiveScript();

    /**
     * @brief 監視 ID を返します。
     * @return スクリプト ID。
     */
    [[nodiscard]] std::uint64_t id() const noexcept { return script_id_; }

    /**
     * @brief キャンセルとプロセスツリー強制終了を要求します（冪等）。
     */
    VIVARIUM_API void cancel() noexcept;

    /**
     * @brief プロセス終了と出力捕捉完了まで待機して結果を返します。
     * @return @ref ScriptResult 。
     */
    VIVARIUM_API ScriptResult wait();

    /**
     * @brief 監視スレッドが終了し結果確定済みかどうかを返します。
     * @return 完了済みなら `true`。
     */
    [[nodiscard]] bool is_done() const noexcept { return done_.load(std::memory_order_acquire); }

  private:
    ActiveScript(std::uint64_t script_id, const ScriptOptions& options);
    void append_captured(std::string_view chunk, bool is_stderr);
    void kill_tree() noexcept;

    std::uint64_t script_id_;
    ScriptOptions options_;
    std::atomic<bool> cancelled_{false};
    std::atomic<bool> timed_out_{false};
    std::atomic<bool> done_{false};
    std::atomic<bool> started_wait_{false};

    std::mutex buf_mutex_;
    std::string stdout_buf_;
    std::string stderr_buf_;
    bool stdout_truncated_ = false;
    bool stderr_truncated_ = false;

    std::mutex done_mutex_;
    std::condition_variable done_cv_;
    ScriptResult result_;

    // OS 固有プロセスハンドル保持用 Pimpl。
    struct PlatformState;
    std::unique_ptr<PlatformState> platform_;
    std::thread monitor_thread_;
};

} // namespace vivarium::internal
