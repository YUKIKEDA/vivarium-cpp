/**
 * @file execution_gate.cpp
 * @brief 到着順 FIFO チケットによる Read/Write および対話型トランザクション排他ゲート実装です。
 */
#include "internal/execution_gate.hpp"

#include <utility>

namespace vivarium::internal {

ExecutionGate::Ticket::Ticket(ExecutionGate* gate, std::uint64_t id, bool is_write,
                              std::uint64_t session_id, bool bypass_tx)
    : gate_(gate), id_(id), is_write_(is_write), session_id_(session_id), bypass_tx_(bypass_tx),
      acquired_(false), released_(false) {
}

ExecutionGate::Ticket::Ticket(Ticket&& other) noexcept
    : gate_(std::exchange(other.gate_, nullptr)), id_(other.id_), is_write_(other.is_write_),
      session_id_(other.session_id_), bypass_tx_(other.bypass_tx_), acquired_(other.acquired_),
      released_(std::exchange(other.released_, true)) {
}

ExecutionGate::Ticket& ExecutionGate::Ticket::operator=(Ticket&& other) noexcept {
    if (this != &other) {
        release();
        gate_ = std::exchange(other.gate_, nullptr);
        id_ = other.id_;
        is_write_ = other.is_write_;
        session_id_ = other.session_id_;
        bypass_tx_ = other.bypass_tx_;
        acquired_ = other.acquired_;
        released_ = std::exchange(other.released_, true);
    }
    return *this;
}

ExecutionGate::Ticket::~Ticket() {
    release();
}

bool ExecutionGate::Ticket::wait(std::stop_token stop_token) {
    if (gate_ == nullptr || released_) {
        return false;
    }
    if (acquired_) {
        return true;
    }

    std::unique_lock lock(gate_->mutex_);
    const bool ok = gate_->cv_.wait(lock, std::move(stop_token), [&]() {
        for (const auto& entry : gate_->queue_) {
            if (entry.id == id_) {
                return gate_->can_acquire_locked(entry);
            }
        }
        return true;
    });
    if (!ok) {
        gate_->complete_wait_locked(id_, /*acquired=*/false, is_write_);
        released_ = true;
        gate_->cv_.notify_all();
        return false;
    }
    gate_->complete_wait_locked(id_, /*acquired=*/true, is_write_);
    acquired_ = true;
    return true;
}

void ExecutionGate::Ticket::release() noexcept {
    if (gate_ == nullptr || released_) {
        return;
    }
    released_ = true;
    std::lock_guard lock(gate_->mutex_);
    if (acquired_) {
        if (is_write_) {
            gate_->active_writer_ = false;
        } else if (gate_->active_readers_ > 0) {
            --gate_->active_readers_;
        }
    } else {
        for (auto& entry : gate_->queue_) {
            if (entry.id == id_) {
                entry.cancelled = true;
                break;
            }
        }
        while (!gate_->queue_.empty() && gate_->queue_.front().cancelled) {
            gate_->queue_.pop_front();
        }
    }
    gate_->cv_.notify_all();
}

ExecutionGate::Ticket ExecutionGate::enqueue(bool is_write, std::uint64_t session_id,
                                             bool bypass_interactive_tx_wait) {
    std::lock_guard lock(mutex_);
    const std::uint64_t id = next_id_++;
    queue_.push_back({id, is_write, session_id, bypass_interactive_tx_wait, false});
    return Ticket(this, id, is_write, session_id, bypass_interactive_tx_wait);
}

bool ExecutionGate::can_acquire_locked(const QueueEntry& entry) const {
    if (active_writer_) {
        return false;
    }
    if (entry.is_write && active_readers_ > 0) {
        return false;
    }
    // 対話型トランザクション稼働中は、所有セッションと強制ロールバック割り込みのみ通過を許す。
    if (tx_owner_session_.has_value() && !entry.bypass_tx &&
        *tx_owner_session_ != entry.session_id) {
        return false;
    }
    // 強制ロールバックが他待機者に詰まってデッドロックしないよう最優先で通す。
    if (entry.bypass_tx) {
        return true;
    }
    for (const auto& earlier : queue_) {
        if (earlier.id == entry.id) {
            break;
        }
        if (earlier.cancelled) {
            continue;
        }
        // 他セッションが対話型 Tx 所有待ちで並んでいる場合、所有セッションは追い越して完了できる。
        if (tx_owner_session_.has_value() && entry.session_id == *tx_owner_session_ &&
            earlier.session_id != *tx_owner_session_) {
            continue;
        }
        if (earlier.is_write || entry.is_write) {
            return false;
        }
    }
    return true;
}

void ExecutionGate::complete_wait_locked(std::uint64_t id, bool acquired, bool is_write) {
    for (auto it = queue_.begin(); it != queue_.end(); ++it) {
        if (it->id == id) {
            queue_.erase(it);
            break;
        }
    }
    while (!queue_.empty() && queue_.front().cancelled) {
        queue_.pop_front();
    }
    if (acquired) {
        if (is_write) {
            active_writer_ = true;
        } else {
            ++active_readers_;
        }
    }
}

bool ExecutionGate::try_begin_interactive_tx(std::uint64_t session_id, std::uint64_t tx_id) {
    std::lock_guard lock(mutex_);
    if (tx_owner_session_.has_value()) {
        return false;
    }
    tx_owner_session_ = session_id;
    active_tx_id_ = tx_id;
    cv_.notify_all();
    return true;
}

void ExecutionGate::end_interactive_tx(std::uint64_t tx_id) {
    std::lock_guard lock(mutex_);
    if (tx_id == 0 || active_tx_id_ == tx_id) {
        tx_owner_session_.reset();
        active_tx_id_ = 0;
        cv_.notify_all();
    }
}

std::pair<std::optional<std::uint64_t>, std::uint64_t> ExecutionGate::interactive_tx() const {
    std::lock_guard lock(mutex_);
    return {tx_owner_session_, active_tx_id_};
}

} // namespace vivarium::internal
