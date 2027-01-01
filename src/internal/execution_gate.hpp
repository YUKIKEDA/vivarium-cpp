/**
 * @file execution_gate.hpp
 * @brief FIFO チケット方式の Read/Write および任意対話型トランザクション排他ゲートです。
 */
#pragma once

#include "vivarium/export.hpp"

#include <condition_variable>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <optional>
#include <stop_token>
#include <utility>

namespace vivarium::internal {

/**
 * @brief 到着順 FIFO チケットによる並行実行ゲートです。
 *
 * フレーム受信スレッド上で @ref enqueue を同期呼び出ししてチケットを確保することで、
 * パイプライン送信された Read/Write の順序逆転と Writer 飢餓を防ぎます。
 */
class ExecutionGate {
  public:
    /**
     * @brief ゲート取得順番を保持する RAII チケットです。
     */
    class Ticket {
      public:
        Ticket() = default;
        VIVARIUM_API Ticket(ExecutionGate* gate, std::uint64_t id, bool is_write,
                            std::uint64_t session_id, bool bypass_tx);
        Ticket(const Ticket&) = delete;
        Ticket& operator=(const Ticket&) = delete;
        VIVARIUM_API Ticket(Ticket&& other) noexcept;
        VIVARIUM_API Ticket& operator=(Ticket&& other) noexcept;
        VIVARIUM_API ~Ticket();

        /**
         * @brief 順番が到来するかキャンセルされるまで待機します。
         * @param stop_token キャンセル監視トークン。
         * @return 取得成功時 `true`、キャンセル時 `false`。
         */
        VIVARIUM_API bool wait(std::stop_token stop_token = {});

        /**
         * @brief 保持中のゲートまたはキュー内エントリを解放します（冪等）。
         */
        VIVARIUM_API void release() noexcept;

      private:
        ExecutionGate* gate_ = nullptr;
        std::uint64_t id_ = 0;
        bool is_write_ = false;
        std::uint64_t session_id_ = 0;
        bool bypass_tx_ = false;
        bool acquired_ = false;
        bool released_ = true;
    };

    /**
     * @brief FIFO チケットを同期登録して返します。
     * @param is_write 排他書き込み要求かどうか。
     * @param session_id 要求元セッション ID。
     * @param bypass_interactive_tx_wait 強制ロールバック等の割り込み許可フラグ。
     * @return RAII @ref Ticket 。
     */
    [[nodiscard]] VIVARIUM_API Ticket enqueue(bool is_write, std::uint64_t session_id,
                                              bool bypass_interactive_tx_wait = false);

    /**
     * @brief 指定セッションで対話型トランザクション所有を開始します。
     * @param session_id 所有セッション ID。
     * @param tx_id トランザクション ID。
     * @return 開始成功時 `true`、既に別トランザクション稼働中なら `false`。
     */
    VIVARIUM_API bool try_begin_interactive_tx(std::uint64_t session_id, std::uint64_t tx_id);

    /**
     * @brief アクティブな対話型トランザクションの所有権を解放します。
     * @param tx_id 終了対象トランザクション ID（0 指定時は無条件）。
     */
    VIVARIUM_API void end_interactive_tx(std::uint64_t tx_id);

    /**
     * @brief 現在の対話型トランザクション所有者と ID を取得します。
     * @return `(owner_session_id, active_tx_id)`（非稼働時は `(nullopt, 0)`）。
     */
    [[nodiscard]] VIVARIUM_API std::pair<std::optional<std::uint64_t>, std::uint64_t>
    interactive_tx() const;

  private:
    struct QueueEntry {
        std::uint64_t id = 0;
        bool is_write = false;
        std::uint64_t session_id = 0;
        bool bypass_tx = false;
        bool cancelled = false;
    };

    bool can_acquire_locked(const QueueEntry& entry) const;
    void complete_wait_locked(std::uint64_t id, bool acquired, bool is_write);

    mutable std::mutex mutex_;
    std::condition_variable_any cv_;
    std::uint64_t next_id_ = 1;
    std::size_t active_readers_ = 0;
    bool active_writer_ = false;
    std::optional<std::uint64_t> tx_owner_session_;
    std::uint64_t active_tx_id_ = 0;
    std::deque<QueueEntry> queue_;
};

} // namespace vivarium::internal
