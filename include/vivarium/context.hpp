/**
 * @file context.hpp
 * @brief RPC リクエストコンテキスト、進捗通知、トランザクションハンドラ、汎用 UI
 * スレッドキューを定義します。
 */
#pragma once

#include "vivarium/export.hpp"
#include "vivarium/shared_memory.hpp"

#include <chrono>
#include <cstdint>
#include <functional>
#include <mutex>
#include <queue>
#include <span>
#include <stop_token>
#include <string>
#include <utility>
#include <vector>

namespace vivarium {

class Host;

/**
 * @brief 進捗通知（`$/progress`）のペイロードです。
 */
struct Progress {
    /// @brief 進捗率（`0.0`〜`1.0` にクランプして送信されます）。
    double value = 0.0;
    /// @brief 任意の進捗メッセージ。
    std::string message;
};

/**
 * @brief ハンドラ内から `$/progress` を送信するための軽量レポーターです。
 */
class ProgressReporter {
  public:
    /// @brief 通知先を持たない no-op レポーターを構築します。
    ProgressReporter() = default;

    /**
     * @brief 送信コールバックを指定してレポーターを構築します。
     * @param callback 進捗送信用コールバック。
     */
    explicit ProgressReporter(std::function<void(const Progress&)> callback)
        : callback_(std::move(callback)) {}

    /**
     * @brief 進捗率とメッセージを通知します。
     * @param value 進捗率（`0.0`〜`1.0`）。
     * @param message 任意のメッセージ。
     */
    void report(double value, std::string message = {}) const {
        if (callback_) {
            callback_(Progress{value, std::move(message)});
        }
    }

  private:
    /// @brief 進捗通知コールバック。
    std::function<void(const Progress&)> callback_;
};

/**
 * @brief トランザクション内で確保された共有メモリリースを追跡し、失敗時に一括回収します。
 */
class TransactionLeaseTracker {
  public:
    /**
     * @brief 所有セッション ID を指定してトラッカーを初期化します。
     * @param session_id 対象セッション ID。
     */
    explicit TransactionLeaseTracker(std::uint64_t session_id) : session_id_(session_id) {}

    /**
     * @brief 確保済みリース ID を追跡対象へ追加します。
     * @param lease_id リース ID。
     */
    void track(std::string lease_id) {
        std::lock_guard lock(mutex_);
        lease_ids_.push_back(std::move(lease_id));
    }

    /**
     * @brief 正常コミット後に追跡リストをクリアします。
     */
    void clear() {
        std::lock_guard lock(mutex_);
        lease_ids_.clear();
    }

    /**
     * @brief 失敗またはロールバック時に全追跡リースを解放コールバックへ渡して回収します。
     * @param release_fn `(lease_id, session_id)` を受け取る解放処理。
     */
    void rollback(const std::function<void(const std::string&, std::uint64_t)>& release_fn) {
        std::vector<std::string> copy;
        {
            std::lock_guard lock(mutex_);
            copy.swap(lease_ids_);
        }
        for (const auto& lid : copy) {
            release_fn(lid, session_id_);
        }
    }

  private:
    /// @brief 対象セッション ID。
    std::uint64_t session_id_;
    /// @brief 追跡配列保護ロック。
    std::mutex mutex_;
    /// @brief 追跡中のリース ID 一覧。
    std::vector<std::string> lease_ids_;
};

/**
 * @brief 個別の RPC 呼び出しに紐づく実行コンテキストです。
 *
 * ハンドラの任意引数位置に `RequestContext&` を宣言すると自動注入されます。
 */
class RequestContext {
  public:
    /**
     * @brief リクエストコンテキストを構築します。
     * @param shm 共有メモリマネージャー。
     * @param request_id 内部リクエスト ID。
     * @param tx_id アクティブなトランザクション ID（トランザクション外は 0）。
     * @param session_id 呼び出し元セッション ID。
     * @param stop_token 協調キャンセルトークン。
     * @param progress 進捗レポーター。
     * @param tx_tracker 任意のトランザクションリーストラッカー。
     */
    RequestContext(SharedMemoryManager& shm, std::uint64_t request_id, std::uint64_t tx_id,
                   std::uint64_t session_id, std::stop_token stop_token, ProgressReporter progress,
                   TransactionLeaseTracker* tx_tracker = nullptr)
        : shm_(shm), request_id_(request_id), tx_id_(tx_id), session_id_(session_id),
          stop_token_(std::move(stop_token)), progress_(std::move(progress)),
          tx_tracker_(tx_tracker) {}

    /**
     * @brief 内部リクエスト ID を取得します。
     * @return リクエスト ID。
     */
    [[nodiscard]] std::uint64_t request_id() const noexcept { return request_id_; }

    /**
     * @brief 現在のトランザクション ID を取得します（非 Tx 時は 0）。
     * @return トランザクション ID。
     */
    [[nodiscard]] std::uint64_t tx_id() const noexcept { return tx_id_; }

    /**
     * @brief 呼び出し元セッション ID を取得します。
     * @return セッション ID。
     */
    [[nodiscard]] std::uint64_t session_id() const noexcept { return session_id_; }

    /**
     * @brief 協調キャンセルトークンを取得します。
     * @return `std::stop_token`。
     */
    [[nodiscard]] std::stop_token stop_token() const noexcept { return stop_token_; }

    /**
     * @brief 進捗レポーターを取得します。
     * @return @ref ProgressReporter 参照。
     */
    [[nodiscard]] const ProgressReporter& progress() const noexcept { return progress_; }

    /**
     * @brief 呼び出し元セッション所有の共有メモリバイトバッファを確保します。
     * @param byte_length バイト長。
     * @param client_read_only ゲスト側で読み取り専用にするか。
     * @return ピン留め済み @ref SharedBlob 。
     */
    [[nodiscard]] SharedBlob alloc_blob(std::int64_t byte_length, bool client_read_only = false) {
        SharedBlob blob = shm_.alloc_blob(byte_length, client_read_only, session_id_);
        record_lease(blob.descriptor().lease_id);
        return blob;
    }

    /**
     * @brief 呼び出し元セッション所有の共有メモリテンソルを確保します。
     * @tparam T 要素型。
     * @param shape テンソル形状。
     * @param client_read_only ゲスト側で読み取り専用にするか。
     * @return ピン留め済み @ref SharedTensor 。
     */
    template <typename T>
    [[nodiscard]] SharedTensor<T> alloc_tensor(std::span<const std::int64_t> shape,
                                               bool client_read_only = false) {
        SharedTensor<T> tensor = shm_.alloc_tensor<T>(shape, client_read_only, session_id_);
        record_lease(tensor.descriptor().blob.lease_id);
        return tensor;
    }

    /**
     * @brief 既存 @ref BlobRef をホスト正本検証付きでピン留めします。
     * @param ref 入力記述子。
     * @return ピン留め済み @ref SharedBlob 。
     */
    [[nodiscard]] SharedBlob pin_blob(const BlobRef& ref) { return shm_.pin_blob(ref); }

    /**
     * @brief 既存 @ref TensorRef をホスト正本検証付きでピン留めします。
     * @tparam T 期待要素型。
     * @param ref 入力記述子。
     * @return ピン留め済み @ref SharedTensor 。
     */
    template <typename T> [[nodiscard]] SharedTensor<T> pin_tensor(const TensorRef& ref) {
        return shm_.pin_tensor<T>(ref);
    }

    /**
     * @brief ハンドラが例外送出した際に、当該呼び出しで確保した未返却リースを回収します。
     */
    void rollback_allocated_leases() noexcept {
        for (const auto& lid : allocated_leases_) {
            try {
                shm_.release_lease(lid, session_id_, /*enforce_owner=*/false);
            } catch (...) {
            }
        }
        allocated_leases_.clear();
    }

  private:
    void record_lease(const std::string& lease_id) {
        allocated_leases_.push_back(lease_id);
        if (tx_tracker_ != nullptr) {
            tx_tracker_->track(lease_id);
        }
    }

    /// @brief 共有メモリマネージャー。
    SharedMemoryManager& shm_;
    /// @brief 内部リクエスト ID。
    std::uint64_t request_id_;
    /// @brief トランザクション ID（非 Tx 時は 0）。
    std::uint64_t tx_id_;
    /// @brief セッション ID。
    std::uint64_t session_id_;
    /// @brief 協調キャンセルトークン。
    std::stop_token stop_token_;
    /// @brief 進捗レポーター。
    ProgressReporter progress_;
    /// @brief トランザクションリーストラッカー（任意）。
    TransactionLeaseTracker* tx_tracker_;
    /// @brief 当該リクエスト内で確保したリース一覧。
    std::vector<std::string> allocated_leases_;
};

/**
 * @brief バッチ／対話型トランザクションをホストの Undo/Redo
 * や状態スナップショットと連動させるインターフェースです。
 */
class VIVARIUM_EXCEPTION_API TransactionHandler {
  public:
    virtual ~TransactionHandler() = default;

    /**
     * @brief トランザクション開始時に呼び出されます。
     * @param tx_id ホスト採番トランザクション ID。
     * @param label ゲスト指定ラベル。
     */
    virtual void begin(std::uint64_t tx_id, const std::string& label) = 0;

    /**
     * @brief トランザクション確定時に呼び出されます。
     * @param tx_id トランザクション ID。
     */
    virtual void commit(std::uint64_t tx_id) = 0;

    /**
     * @brief 失敗・タイムアウト・ゲスト切断によるロールバック時に呼び出されます。
     * @param tx_id トランザクション ID。
     */
    virtual void rollback(std::uint64_t tx_id) = 0;
};

/**
 * @brief Qt / Win32 / ImGui / GLFW 等の任意メインイベントループと安全に連携する UI
 * スレッドディスパッチキューです。
 *
 * RPC ワーカースレッドから投入されたタスクを、ホストの描画／UI スレッド側で
 * @ref drain を定期呼び出しして直列実行し、完了まで同期待機させます。
 */
class UiTaskQueue {
  public:
    /**
     * @brief タスクをキューへ投入し、UI スレッドでの実行完了（または例外伝播）を待ちます。
     * @param fn UI スレッドで実行する処理。
     * @throws RpcException キューが @ref close 済みまたは閉鎖された場合。
     */
    VIVARIUM_API void invoke_sync(std::function<void()> fn);

    /**
     * @brief タスクをキューへ投入し、完了を待たずに戻ります。
     * @param fn UI スレッドで実行する処理。
     */
    VIVARIUM_API void post(std::function<void()> fn);

    /**
     * @brief 取消コールバック付きでタスクをキューへ投入します（内部・ホスト統合用）。
     * @param fn UI スレッドで実行する処理。
     * @param on_cancel @ref close 時に未実行タスクへ呼び出す取消処理。
     * @return キューへ登録できた場合 `true`、既に閉鎖済みの場合 `false`。
     */
    VIVARIUM_API bool post_cancellable(std::function<void()> fn, std::function<void()> on_cancel);

    /**
     * @brief 現在キューに積まれているタスクをすべて UI スレッド上で実行します。
     * @param max_tasks 1 回の呼び出しで処理する最大件数（0 は無制限）。
     * @return 実行したタスク件数。
     */
    VIVARIUM_API std::size_t drain(std::size_t max_tasks = 0);

    /**
     * @brief キューを閉鎖し、待機中の @ref invoke_sync を即座に例外解除します（冪等）。
     */
    VIVARIUM_API void close() noexcept;

    /**
     * @brief キューが既に閉鎖されているかどうかを返します。
     * @return 閉鎖済みなら `true`。
     */
    [[nodiscard]] VIVARIUM_API bool is_closed() const noexcept;

    /**
     * @brief 現在キュー内で待機しているタスク件数を返します。
     * @return 待機タスク数。
     */
    [[nodiscard]] VIVARIUM_API std::size_t pending_count() const;

  private:
    /// @brief 実行本体と閉鎖時取消処理を束ねたキュー項目。
    struct QueueItem {
        /// @brief UI スレッドで実行する処理。
        std::function<void()> run;
        /// @brief キュー閉鎖時に未実行の項目へ呼ぶ取消処理。
        std::function<void()> cancel;
    };

    /// @brief タスクキュー保護ロック。
    mutable std::mutex mutex_;
    /// @brief 実行待ちタスク FIFO キュー。
    std::queue<QueueItem> queue_;
    /// @brief 閉鎖済みフラグ。
    bool closed_ = false;
};

} // namespace vivarium
