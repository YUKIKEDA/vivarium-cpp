/**
 * @file transaction_coordinator.cpp
 * @brief バッチおよび Experimental / Opt-in 対話型トランザクションの状態機械・監視実装です。
 */
#include "internal/transaction_coordinator.hpp"

#include "vivarium/errors.hpp"

#include <utility>
#include <vector>

namespace vivarium::internal {

TransactionCoordinator::TransactionCoordinator(ExecutionGate& gate, TransactionHandler* handler,
                                               std::chrono::milliseconds idle_timeout,
                                               std::size_t max_batch_commands,
                                               bool allow_interactive_transactions,
                                               bool include_exception_details,
                                               MethodLookup method_lookup, MethodInvoker invoker,
                                               LeaseReleaser lease_releaser, TxScheduler ui_runner)
    : gate_(gate), handler_(handler), idle_timeout_(idle_timeout),
      max_batch_commands_(max_batch_commands), allow_interactive_(allow_interactive_transactions),
      include_exception_details_(include_exception_details),
      method_lookup_(std::move(method_lookup)), invoker_(std::move(invoker)),
      lease_releaser_(std::move(lease_releaser)), ui_runner_(std::move(ui_runner)) {
    watchdog_thread_ = std::thread([this]() { watchdog_loop(); });
}

TransactionCoordinator::~TransactionCoordinator() {
    shutdown();
}

void TransactionCoordinator::shutdown() noexcept {
    std::thread to_join;
    {
        std::lock_guard lock(state_mutex_);
        stopping_ = true;
        has_deadline_ = false;
        active_owner_requests_ = 0;
        if (watchdog_thread_.joinable()) {
            to_join = std::move(watchdog_thread_);
        }
    }
    timer_cv_.notify_all();
    if (to_join.joinable()) {
        to_join.join();
    }
}

void TransactionCoordinator::set_on_timeout_callback(std::function<void(std::uint64_t)> cb) {
    std::lock_guard lock(state_mutex_);
    on_timeout_callback_ = std::move(cb);
}

std::pair<std::uint64_t, TransactionLeaseTracker*> TransactionCoordinator::active_context() const {
    auto [owner, tx_id] = gate_.interactive_tx();
    if (!owner.has_value() || tx_id == 0) {
        return {0, nullptr};
    }
    std::lock_guard lock(state_mutex_);
    return {tx_id, active_lease_tracker_.get()};
}

void TransactionCoordinator::ensure_no_stale_interactive_tx(
    std::uint64_t session_id, SessionTxState& state, std::optional<std::uint64_t> req_tx_id) {
    auto [owner, active_tx_id] = gate_.interactive_tx();
    if (req_tx_id.has_value()) {
        if (!owner.has_value() || *owner != session_id || active_tx_id != *req_tx_id) {
            state.timed_out.store(false);
            throw RpcException(ErrorCode::TransactionAborted,
                               "対話型トランザクションは既に終了またはタイムアウトによりロールバッ"
                               "クされています。");
        }
        state.saw_explicit_tx_id.store(true);
        return;
    }
    if (state.timed_out.load() && !state.saw_explicit_tx_id.load()) {
        throw RpcException(
            ErrorCode::TransactionAborted,
            "直前の対話型トランザクションはアイドルタイムアウトによりロールバックされました。rpc."
            "tx.rollback または新規 rpc.tx.begin でリセットしてください。");
    }
}

nlohmann::json TransactionCoordinator::handle_batch(std::uint64_t session_id, std::uint64_t req_id,
                                                    const nlohmann::json& params,
                                                    const std::stop_token& stop_token) {
    auto [owner, _] = gate_.interactive_tx();
    if (owner.has_value()) {
        throw RpcException(ErrorCode::TransactionAborted,
                           "対話型トランザクション中はバッチトランザクションを開始できません。");
    }
    if (!params.is_object()) {
        throw RpcException(ErrorCode::InvalidParams,
                           "rpc.batch_transaction の params はオブジェクトである必要があります。");
    }
    std::string label = "Batch";
    if (auto lit = params.find("label"); lit != params.end() && lit->is_string()) {
        label = lit->get<std::string>();
    }
    const auto cmds_it = params.find("commands");
    if (cmds_it == params.end() || !cmds_it->is_array()) {
        throw RpcException(ErrorCode::InvalidParams, "commands 配列が必要です。");
    }

    struct BatchStep {
        const MethodDescriptor* desc;
        nlohmann::json params;
    };
    std::vector<BatchStep> steps;
    steps.reserve(cmds_it->size());
    for (const auto& cmd : *cmds_it) {
        if (max_batch_commands_ > 0 && steps.size() >= max_batch_commands_) {
            throw RpcException(ErrorCode::InvalidParams, "バッチコマンド数が上限を超えています。");
        }
        if (!cmd.is_object()) {
            throw RpcException(ErrorCode::InvalidParams,
                               "各コマンドはオブジェクトである必要があります。");
        }
        const auto mit = cmd.find("method");
        if (mit == cmd.end() || !mit->is_string()) {
            throw RpcException(ErrorCode::InvalidParams,
                               "各コマンドに文字列の method が必要です。");
        }
        const std::string method_name = mit->get<std::string>();
        const MethodDescriptor* desc = method_lookup_(method_name);
        if (desc == nullptr) {
            throw RpcException(ErrorCode::MethodNotFound, "未知のメソッド: '" + method_name + "'");
        }
        if (desc->is_query) {
            throw RpcException(ErrorCode::TransactionAborted, "バッチトランザクション内でクエリ '" +
                                                                  method_name +
                                                                  "' は実行できません。");
        }
        nlohmann::json p = nlohmann::json::object();
        if (auto pit = cmd.find("params"); pit != cmd.end()) {
            p = *pit;
        }
        steps.push_back({desc, std::move(p)});
    }

    const std::uint64_t tx_id = next_tx_id_.fetch_add(1);
    if (handler_ != nullptr) {
        run_tx_callback([&]() { handler_->begin(tx_id, label); });
    }

    TransactionLeaseTracker tracker(session_id);
    nlohmann::json results = nlohmann::json::array();
    try {
        for (const auto& step : steps) {
            results.push_back(
                invoker_(*step.desc, session_id, req_id, tx_id, step.params, stop_token, &tracker));
        }
        if (handler_ != nullptr) {
            run_tx_callback([&]() { handler_->commit(tx_id); });
        }
        tracker.clear();
    } catch (const RpcException& ex) {
        tracker.rollback(lease_releaser_);
        if (handler_ != nullptr) {
            try {
                run_tx_callback([&]() { handler_->rollback(tx_id); });
            } catch (...) {
            }
        }
        throw RpcException(ErrorCode::TransactionAborted,
                           "バッチトランザクションをロールバックしました: " + ex.rpc_message(),
                           ex.data());
    } catch (const std::exception& ex) {
        tracker.rollback(lease_releaser_);
        if (handler_ != nullptr) {
            try {
                run_tx_callback([&]() { handler_->rollback(tx_id); });
            } catch (...) {
            }
        }
        const std::string detail =
            include_exception_details_ ? ex.what() : "ホスト内部でエラーが発生しました。";
        throw RpcException(ErrorCode::TransactionAborted,
                           "バッチトランザクションをロールバックしました: " + detail);
    } catch (...) {
        tracker.rollback(lease_releaser_);
        if (handler_ != nullptr) {
            try {
                run_tx_callback([&]() { handler_->rollback(tx_id); });
            } catch (...) {
            }
        }
        const std::string detail = include_exception_details_
                                       ? "非標準例外が発生しました。"
                                       : "ホスト内部でエラーが発生しました。";
        throw RpcException(ErrorCode::TransactionAborted,
                           "バッチトランザクションをロールバックしました: " + detail);
    }

    return {{"txId", tx_id}, {"results", std::move(results)}};
}

nlohmann::json TransactionCoordinator::handle_tx_begin(std::uint64_t session_id,
                                                       SessionTxState& state,
                                                       const nlohmann::json& params) {
    // 実験的機能のためホスト側が明示的に opt-in しない限り入口で即座に拒否する。
    if (!allow_interactive_) {
        throw RpcException(ErrorCode::TransactionAborted,
                           "このホストでは対話型トランザクション（実験的機能）は無効化されています"
                           "。バッチトランザクション（interactive=False）を使用するか、HostOptions:"
                           ":allow_interactive_transactions = true を設定してください。");
    }
    std::string label = "Transaction";
    if (params.is_object()) {
        if (auto lit = params.find("label"); lit != params.end() && lit->is_string()) {
            label = lit->get<std::string>();
        }
    }

    const std::uint64_t tx_id = next_tx_id_.fetch_add(1);
    if (!gate_.try_begin_interactive_tx(session_id, tx_id)) {
        throw RpcException(ErrorCode::TransactionAborted,
                           "既に別の対話型トランザクションが開始されています。");
    }

    if (handler_ != nullptr) {
        try {
            run_tx_callback([&]() { handler_->begin(tx_id, label); });
        } catch (...) {
            gate_.end_interactive_tx(tx_id);
            throw;
        }
    }

    state.timed_out.store(false);
    {
        std::lock_guard lock(state_mutex_);
        active_lease_tracker_ = std::make_shared<TransactionLeaseTracker>(session_id);
        arm_timer_locked(tx_id);
    }
    timer_cv_.notify_all();
    return {{"txId", tx_id}};
}

nlohmann::json TransactionCoordinator::handle_tx_commit(std::uint64_t session_id,
                                                        SessionTxState& state,
                                                        std::optional<std::uint64_t> req_tx_id) {
    auto [owner, active_tx_id] = gate_.interactive_tx();
    if (!owner.has_value() || *owner != session_id ||
        (req_tx_id.has_value() && *req_tx_id != active_tx_id)) {
        throw RpcException(ErrorCode::TransactionAborted,
                           "有効な対話型トランザクションを所有していません。");
    }
    disarm_timer();

    std::shared_ptr<TransactionLeaseTracker> tracker;
    {
        std::lock_guard lock(state_mutex_);
        tracker = active_lease_tracker_;
        active_lease_tracker_.reset();
    }

    try {
        if (handler_ != nullptr) {
            run_tx_callback([&]() { handler_->commit(active_tx_id); });
        }
        if (tracker) {
            tracker->clear();
        }
    } catch (const std::exception& ex) {
        if (tracker) {
            tracker->rollback(lease_releaser_);
        }
        if (handler_ != nullptr) {
            try {
                run_tx_callback([&]() { handler_->rollback(active_tx_id); });
            } catch (...) {
            }
        }
        state.timed_out.store(false);
        gate_.end_interactive_tx(active_tx_id);
        const std::string detail =
            include_exception_details_ ? ex.what() : "ホスト内部でエラーが発生しました。";
        throw RpcException(ErrorCode::TransactionAborted,
                           "コミット失敗によりロールバックしました: " + detail);
    } catch (...) {
        if (tracker) {
            tracker->rollback(lease_releaser_);
        }
        if (handler_ != nullptr) {
            try {
                run_tx_callback([&]() { handler_->rollback(active_tx_id); });
            } catch (...) {
            }
        }
        state.timed_out.store(false);
        gate_.end_interactive_tx(active_tx_id);
        const std::string detail = include_exception_details_
                                       ? "非標準例外が発生しました。"
                                       : "ホスト内部でエラーが発生しました。";
        throw RpcException(ErrorCode::TransactionAborted,
                           "コミット失敗によりロールバックしました: " + detail);
    }

    state.timed_out.store(false);
    gate_.end_interactive_tx(active_tx_id);
    return {{"txId", active_tx_id}, {"committed", true}};
}

nlohmann::json TransactionCoordinator::handle_tx_rollback(std::uint64_t session_id,
                                                          SessionTxState& state,
                                                          std::optional<std::uint64_t> req_tx_id) {
    auto [owner, active_tx_id] = gate_.interactive_tx();
    if (!owner.has_value() || *owner != session_id ||
        (req_tx_id.has_value() && *req_tx_id != active_tx_id)) {
        state.timed_out.store(false);
        return {{"txId", req_tx_id.value_or(0)}, {"rolledBack", false}};
    }
    disarm_timer();
    std::shared_ptr<TransactionLeaseTracker> tracker;
    {
        std::lock_guard lock(state_mutex_);
        tracker = active_lease_tracker_;
        active_lease_tracker_.reset();
    }
    if (tracker) {
        tracker->rollback(lease_releaser_);
    }
    if (handler_ != nullptr) {
        try {
            run_tx_callback([&]() { handler_->rollback(active_tx_id); });
        } catch (...) {
        }
    }
    state.timed_out.store(false);
    gate_.end_interactive_tx(active_tx_id);
    return {{"txId", active_tx_id}, {"rolledBack", true}};
}

void TransactionCoordinator::rollback_expired_on_gate(
    const std::function<SessionTxState*(std::uint64_t)>& lookup_state) {
    std::uint64_t expired_tx_id = 0;
    {
        std::lock_guard lock(state_mutex_);
        if (has_deadline_ && active_owner_requests_ == 0 &&
            std::chrono::steady_clock::now() >= deadline_) {
            expired_tx_id = timer_tx_id_;
            has_deadline_ = false;
            timer_tx_id_ = 0;
        }
    }
    if (expired_tx_id == 0) {
        return;
    }
    auto [owner, active_tx_id] = gate_.interactive_tx();
    if (!owner.has_value() || active_tx_id != expired_tx_id) {
        return;
    }
    std::shared_ptr<TransactionLeaseTracker> tracker;
    {
        std::lock_guard lock(state_mutex_);
        tracker = active_lease_tracker_;
        active_lease_tracker_.reset();
    }
    if (tracker) {
        tracker->rollback(lease_releaser_);
    }
    if (handler_ != nullptr) {
        try {
            run_tx_callback([&]() { handler_->rollback(active_tx_id); });
        } catch (...) {
        }
    }
    if (SessionTxState* st = lookup_state(*owner); st != nullptr) {
        st->timed_out.store(true);
    }
    gate_.end_interactive_tx(active_tx_id);
}

std::uint64_t TransactionCoordinator::pause_timer_if_owner(std::uint64_t session_id) {
    auto [owner, active_tx_id] = gate_.interactive_tx();
    if (!owner.has_value() || *owner != session_id || active_tx_id == 0) {
        return 0;
    }
    std::lock_guard lock(state_mutex_);
    if (timer_tx_id_ == active_tx_id) {
        ++active_owner_requests_;
        has_deadline_ = false;
        return active_tx_id;
    }
    return 0;
}

void TransactionCoordinator::resume_timer_if_owner(std::uint64_t session_id,
                                                   std::uint64_t paused_tx_id) {
    if (paused_tx_id == 0) {
        return;
    }
    auto [owner, active_tx_id] = gate_.interactive_tx();
    if (!owner.has_value() || *owner != session_id || active_tx_id != paused_tx_id) {
        return;
    }
    bool rearmed = false;
    {
        std::lock_guard lock(state_mutex_);
        if (timer_tx_id_ == paused_tx_id && active_owner_requests_ > 0) {
            if (--active_owner_requests_ == 0) {
                arm_timer_locked(active_tx_id);
                rearmed = true;
            }
        }
    }
    if (rearmed) {
        timer_cv_.notify_all();
    }
}

void TransactionCoordinator::touch_timer_if_owner(std::uint64_t session_id) {
    auto [owner, active_tx_id] = gate_.interactive_tx();
    if (!owner.has_value() || *owner != session_id || active_tx_id == 0) {
        return;
    }
    bool rearmed = false;
    {
        std::lock_guard lock(state_mutex_);
        if (active_owner_requests_ == 0 && timer_tx_id_ == active_tx_id) {
            arm_timer_locked(active_tx_id);
            rearmed = true;
        }
    }
    if (rearmed) {
        timer_cv_.notify_all();
    }
}

void TransactionCoordinator::force_rollback(std::uint64_t session_id, std::uint64_t tx_id,
                                            bool mark_timed_out, SessionTxState* state) {
    auto ticket = gate_.enqueue(/*is_write=*/true, session_id, /*bypass_interactive_tx_wait=*/true);
    if (!ticket.wait()) {
        return;
    }
    auto [owner, active_tx_id] = gate_.interactive_tx();
    if (!owner.has_value() || *owner != session_id || (tx_id != 0 && active_tx_id != tx_id)) {
        return;
    }
    disarm_timer();
    std::shared_ptr<TransactionLeaseTracker> tracker;
    {
        std::lock_guard lock(state_mutex_);
        tracker = active_lease_tracker_;
        active_lease_tracker_.reset();
    }
    if (tracker) {
        tracker->rollback(lease_releaser_);
    }
    if (handler_ != nullptr) {
        try {
            run_tx_callback([&]() { handler_->rollback(active_tx_id); });
        } catch (...) {
        }
    }
    if (mark_timed_out && state != nullptr) {
        state->timed_out.store(true);
    }
    gate_.end_interactive_tx(active_tx_id);
}

void TransactionCoordinator::disarm_timer() {
    std::lock_guard lock(state_mutex_);
    timer_tx_id_ = 0;
    has_deadline_ = false;
    active_owner_requests_ = 0;
}

void TransactionCoordinator::run_tx_callback(std::function<void()> fn) {
    if (ui_runner_) {
        ui_runner_(std::move(fn));
    } else {
        fn();
    }
}

void TransactionCoordinator::arm_timer_locked(std::uint64_t tx_id) {
    if (idle_timeout_.count() <= 0) {
        has_deadline_ = false;
        timer_tx_id_ = tx_id;
        return;
    }
    timer_tx_id_ = tx_id;
    deadline_ = std::chrono::steady_clock::now() + idle_timeout_;
    has_deadline_ = true;
}

void TransactionCoordinator::watchdog_loop() {
    while (true) {
        std::uint64_t target_tx = 0;
        {
            std::unique_lock lock(state_mutex_);
            if (stopping_) {
                return;
            }
            if (!has_deadline_ || active_owner_requests_ > 0) {
                timer_cv_.wait(lock, [&]() {
                    return stopping_ || (has_deadline_ && active_owner_requests_ == 0);
                });
                continue;
            }
            const auto target_deadline = deadline_;
            if (std::chrono::steady_clock::now() < target_deadline) {
                timer_cv_.wait_until(lock, target_deadline);
                continue;
            }
            target_tx = timer_tx_id_;
            has_deadline_ = false;
            timer_tx_id_ = 0;
        }
        auto [owner, active_tx_id] = gate_.interactive_tx();
        if (owner.has_value() && active_tx_id == target_tx) {
            std::function<void(std::uint64_t)> cb;
            {
                std::lock_guard lock(state_mutex_);
                cb = on_timeout_callback_;
            }
            if (cb) {
                cb(*owner);
            }
            force_rollback(*owner, target_tx, /*mark_timed_out=*/true, nullptr);
        }
    }
}

} // namespace vivarium::internal
