/**
 * @file test_host_and_ui_queue.cpp
 * @brief HostOptions 既定値・対話型 Tx Opt-in ガード・ExecutionGate・UiTaskQueue 単体テストです。
 */
#include "internal/execution_gate.hpp"
#include "internal/transaction_coordinator.hpp"
#include "vivarium/vivarium.hpp"

#include <atomic>
#include <chrono>
#include <gtest/gtest.h>
#include <stdexcept>
#include <thread>

namespace {

class CountingTxHandler final : public vivarium::TransactionHandler {
  public:
    void begin(std::uint64_t, const std::string&) override { ++begins; }
    void commit(std::uint64_t) override { ++commits; }
    void rollback(std::uint64_t) override { ++rollbacks; }

    std::atomic<int> begins{0};
    std::atomic<int> commits{0};
    std::atomic<int> rollbacks{0};
};

} // namespace

TEST(HostAndUiQueueTest, HostOptionsDefaultsToSafeOptInAnd30SecondTimeout) {
    vivarium::HostOptions opts;
    EXPECT_FALSE(opts.allow_interactive_transactions);
    EXPECT_EQ(opts.interactive_transaction_timeout, std::chrono::seconds(30));
    EXPECT_TRUE(opts.include_exception_details);
}

TEST(HostAndUiQueueTest, InteractiveTxRejectedWhenDisabledWhileBatchWorks) {
    vivarium::internal::ExecutionGate gate;
    CountingTxHandler handler;
    vivarium::MethodDescriptor noop{
        "cmd.noop", false,
        [](vivarium::RequestContext&, const nlohmann::json&) { return nlohmann::json(1); }};
    vivarium::internal::TransactionCoordinator coord(
        gate, &handler, std::chrono::seconds(30), 100, /*allow_interactive=*/false, true,
        [&](const std::string& name) { return name == "cmd.noop" ? &noop : nullptr; },
        [&](const vivarium::MethodDescriptor&, std::uint64_t, std::uint64_t, std::uint64_t,
            const nlohmann::json&, std::stop_token,
            vivarium::TransactionLeaseTracker*) { return nlohmann::json(1); },
        [](const std::string&, std::uint64_t) {}, {});

    vivarium::internal::SessionTxState state;
    try {
        (void)coord.handle_tx_begin(1, state, nlohmann::json::object());
        FAIL() << "Expected RpcException(TransactionAborted)";
    } catch (const vivarium::RpcException& ex) {
        EXPECT_EQ(ex.code(), vivarium::ErrorCode::TransactionAborted);
    }

    const auto batch = coord.handle_batch(
        1, 10, {{"label", "BatchOk"}, {"commands", {{{"method", "cmd.noop"}, {"params", {}}}}}},
        {});
    EXPECT_EQ(batch["results"][0], 1);
    EXPECT_EQ(handler.begins.load(), 1);
    EXPECT_EQ(handler.commits.load(), 1);
}

TEST(HostAndUiQueueTest, UiTaskQueueExecutesSyncAndPropagatesException) {
    vivarium::UiTaskQueue queue;
    std::thread::id executed_on;
    std::atomic<bool> done{false};
    std::thread worker([&]() {
        queue.invoke_sync([&]() { executed_on = std::this_thread::get_id(); });
        EXPECT_THROW(queue.invoke_sync([]() { throw std::runtime_error("ui-boom"); }),
                     std::runtime_error);
        done.store(true);
    });
    while (!done.load()) {
        queue.drain();
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    queue.drain();
    worker.join();
    EXPECT_EQ(executed_on, std::this_thread::get_id());
}

TEST(HostAndUiQueueTest, ExecutionGateBypassInterruptsInteractiveTx) {
    vivarium::internal::ExecutionGate gate;
    ASSERT_TRUE(gate.try_begin_interactive_tx(1, 100));

    auto other_ticket = gate.enqueue(/*is_write=*/true, /*session_id=*/2, /*bypass=*/false);
    auto bypass_ticket = gate.enqueue(/*is_write=*/true, /*session_id=*/1, /*bypass=*/true);

    // 強制ロールバックチケットは他セッションの待ちを追い越して即取得できる。
    EXPECT_TRUE(bypass_ticket.wait());
    gate.end_interactive_tx(100);
    bypass_ticket.release();

    EXPECT_TRUE(other_ticket.wait());
    other_ticket.release();
}
