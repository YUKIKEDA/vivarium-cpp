/**
 * @file transaction_coordinator.hpp
 * @brief バッチトランザクションおよび Experimental / Opt-in 対話型トランザクションの状態機械です。
 */
#pragma once

#include "internal/execution_gate.hpp"
#include "vivarium/context.hpp"
#include "vivarium/contract.hpp"
#include "vivarium/export.hpp"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <mutex>
#include <nlohmann/json.hpp>
#include <optional>
#include <stop_token>
#include <string>
#include <thread>

namespace vivarium::internal {

/**
 * @brief セッションごとの対話型トランザクション状態フラグです。
 */
struct SessionTxState {
    /// @brief アイドルタイムアウトによる強制ロールバック直後かどうか。
    std::atomic<bool> timed_out{false};
    /// @brief 明示 `txId` フィールド付き要求を受け取ったかどうか。
    std::atomic<bool> saw_explicit_tx_id{false};
};

/**
 * @brief バッチ／対話型トランザクションの調停と単調増加アイドル期限監視を行います。
 */
class TransactionCoordinator {
  public:
    /// @brief メソッド検索コールバック。
    using MethodLookup = std::function<const MethodDescriptor*(const std::string&)>;
    /// @brief 個別メソッド実行コールバック。
    using MethodInvoker = std::function<nlohmann::json(
        const MethodDescriptor&, std::uint64_t session_id, std::uint64_t req_id,
        std::uint64_t tx_id, const nlohmann::json& params, std::stop_token stop_token,
        TransactionLeaseTracker* tx_tracker)>;
    /// @brief リース解放コールバック。
    using LeaseReleaser =
        std::function<void(const std::string& lease_id, std::uint64_t session_id)>;
    /// @brief UI スレッドディスパッチラッパ。
    using TxScheduler = std::function<void(std::function<void()>)>;

    /**
     * @brief コーディネーターを初期化します。
     * @param gate 実行ゲート。
     * @param handler 任意の @ref TransactionHandler 。
     * @param idle_timeout 対話型トランザクションのアイドル期限（0 以下は無制限）。
     * @param max_batch_commands 単一バッチ最大コマンド数（0 は無制限）。
     * @param allow_interactive_transactions 実験的対話型 Tx を許可するかどうか（既定 `false`）。
     * @param include_exception_details 例外生メッセージをエラー応答へ含めるか。
     * @param method_lookup メソッド検索関数。
     * @param invoker メソッド実行関数。
     * @param lease_releaser リース解放関数。
     * @param ui_runner UI スレッド実行関数（任意）。
     */
    VIVARIUM_API TransactionCoordinator(ExecutionGate& gate, TransactionHandler* handler,
                                        std::chrono::milliseconds idle_timeout,
                                        std::size_t max_batch_commands,
                                        bool allow_interactive_transactions,
                                        bool include_exception_details, MethodLookup method_lookup,
                                        MethodInvoker invoker, LeaseReleaser lease_releaser,
                                        TxScheduler ui_runner);

    VIVARIUM_API ~TransactionCoordinator();

    /**
     * @brief アクティブな対話型トランザクション ID とリーストラッカーを取得します。
     * @return `(active_tx_id, tracker_ptr)`。
     */
    [[nodiscard]] VIVARIUM_API std::pair<std::uint64_t, TransactionLeaseTracker*>
    active_context() const;

    /**
     * @brief 終了済み・タイムアウト済み対話型トランザクションへの後続要求を拒否します。
     * @param session_id セッション ID。
     * @param state セッション Tx 状態。
     * @param req_tx_id 要求に含まれる `txId`（任意）。
     */
    VIVARIUM_API void ensure_no_stale_interactive_tx(std::uint64_t session_id,
                                                     SessionTxState& state,
                                                     std::optional<std::uint64_t> req_tx_id);

    /**
     * @brief 複数コマンドを単一バッチトランザクションで原子実行します。
     * @param session_id セッション ID。
     * @param req_id リクエスト ID。
     * @param params パラメータ JSON。
     * @param stop_token キャンセルトークン。
     * @return `{"txId": ..., "results": [...]}` JSON。
     */
    VIVARIUM_API nlohmann::json handle_batch(std::uint64_t session_id, std::uint64_t req_id,
                                             const nlohmann::json& params,
                                             const std::stop_token& stop_token);

    /**
     * @brief 対話型トランザクションを開始します（`allow_interactive_transactions == false` 時は
     * `-32004`）。
     * @param session_id セッション ID。
     * @param state セッション Tx 状態。
     * @param params パラメータ JSON。
     * @return `{"txId": ...}` JSON。
     */
    VIVARIUM_API nlohmann::json handle_tx_begin(std::uint64_t session_id, SessionTxState& state,
                                                const nlohmann::json& params);

    /**
     * @brief 対話型トランザクションをコミットします（失敗時は自動ロールバック）。
     * @param session_id セッション ID。
     * @param state セッション Tx 状態。
     * @param req_tx_id 要求に含まれる `txId`。
     * @return `{"txId": ..., "committed": true}` JSON。
     */
    VIVARIUM_API nlohmann::json handle_tx_commit(std::uint64_t session_id, SessionTxState& state,
                                                 std::optional<std::uint64_t> req_tx_id);

    /**
     * @brief 対話型トランザクションをロールバックします。
     * @param session_id セッション ID。
     * @param state セッション Tx 状態。
     * @param req_tx_id 要求に含まれる `txId`。
     * @return `{"txId": ..., "rolledBack": true}` JSON。
     */
    VIVARIUM_API nlohmann::json handle_tx_rollback(std::uint64_t session_id, SessionTxState& state,
                                                   std::optional<std::uint64_t> req_tx_id);

    /**
     * @brief ゲート取得直後に単調増加クロックで期限超過を確定ロールバックします。
     * @param lookup_state セッション ID から @ref SessionTxState を得る関数。
     */
    VIVARIUM_API void
    rollback_expired_on_gate(const std::function<SessionTxState*(std::uint64_t)>& lookup_state);

    /**
     * @brief 所有セッションのリクエスト実行中はアイドル期限を一時停止します（ネスト対応）。
     * @param session_id セッション ID。
     * @return 一時停止したトランザクション ID（対象外時は 0）。
     */
    [[nodiscard]] VIVARIUM_API std::uint64_t pause_timer_if_owner(std::uint64_t session_id);

    /**
     * @brief 所有セッションの全リクエスト完了後にアイドル期限を再開します。
     * @param session_id セッション ID。
     * @param paused_tx_id @ref pause_timer_if_owner の戻り値。
     */
    VIVARIUM_API void resume_timer_if_owner(std::uint64_t session_id, std::uint64_t paused_tx_id);

    /**
     * @brief 所有セッションの制御系 SHM 操作中にアイドル期限を延長します。
     * @param session_id セッション ID。
     */
    VIVARIUM_API void touch_timer_if_owner(std::uint64_t session_id);

    /**
     * @brief 所有セッション切断時などに強制ロールバックを行います。
     * @param session_id 対象セッション ID。
     * @param tx_id 対象トランザクション ID（0 指定時は現在のすべて）。
     * @param mark_timed_out タイムアウトフラグを立てるか。
     * @param state セッション状態（任意）。
     */
    VIVARIUM_API void force_rollback(std::uint64_t session_id, std::uint64_t tx_id,
                                     bool mark_timed_out, SessionTxState* state);

    /**
     * @brief 監視タイマーを停止します。
     */
    VIVARIUM_API void disarm_timer();

    /**
     * @brief 監視スレッドを停止し、実行中コールバックの完了まで待機します（冪等）。
     */
    VIVARIUM_API void shutdown() noexcept;

  private:
    void run_tx_callback(std::function<void()> fn);
    void arm_timer_locked(std::uint64_t tx_id);
    void watchdog_loop();

    ExecutionGate& gate_;
    TransactionHandler* handler_;
    std::chrono::milliseconds idle_timeout_;
    std::size_t max_batch_commands_;
    bool allow_interactive_;
    bool include_exception_details_;
    MethodLookup method_lookup_;
    MethodInvoker invoker_;
    LeaseReleaser lease_releaser_;
    TxScheduler ui_runner_;

    std::atomic<std::uint64_t> next_tx_id_{1};
    mutable std::mutex state_mutex_;
    std::condition_variable timer_cv_;
    bool stopping_ = false;
    std::uint64_t timer_tx_id_ = 0;
    std::chrono::steady_clock::time_point deadline_{};
    bool has_deadline_ = false;
    std::size_t active_owner_requests_ = 0;
    std::shared_ptr<TransactionLeaseTracker> active_lease_tracker_;
    std::function<void(std::uint64_t)> on_timeout_callback_;
    std::thread watchdog_thread_;

  public:
    /**
     * @brief タイムアウト発火時にセッションへマークを付けるためのコールバックを設定します。
     * @param cb セッション ID を受け取るコールバック。
     */
    VIVARIUM_API void set_on_timeout_callback(std::function<void(std::uint64_t)> cb);
};

} // namespace vivarium::internal
