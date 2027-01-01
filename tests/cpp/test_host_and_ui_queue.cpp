/**
 * @file test_host_and_ui_queue.cpp
 * @brief HostOptions 既定値・対話型 Tx Opt-in ガード・ExecutionGate・UiTaskQueue 単体テストです。
 */
#include "internal/execution_gate.hpp"
#include "internal/transaction_coordinator.hpp"
#include "vivarium/vivarium.hpp"

#include <atomic>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <gtest/gtest.h>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#ifdef _WIN32
#include <windows.h>
#else
#include <cstring>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>
#endif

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

TEST(HostAndUiQueueTest, UiTaskQueueCloseUnblocksInvokeSync) {
    vivarium::UiTaskQueue queue;
    std::atomic<bool> caught_cancelled{false};
    std::thread worker([&]() {
        try {
            queue.invoke_sync([]() {});
        } catch (const vivarium::RpcException& ex) {
            caught_cancelled.store(ex.code() == vivarium::ErrorCode::OperationCancelled);
        }
    });

    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    while (queue.pending_count() == 0 && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    EXPECT_EQ(queue.pending_count(), 1u);
    queue.close();
    worker.join();
    EXPECT_TRUE(queue.is_closed());
    EXPECT_TRUE(caught_cancelled.load());
}

TEST(HostAndUiQueueTest, HostStopOnUiThreadDoesNotDeadlockWithBlockedUiQueue) {
    vivarium::Contract contract("ui_stop_test");
    vivarium::UiTaskQueue ui_queue;
    std::atomic<bool> cmd_entered{false};
    contract.command("ui.op", [&]() {
        cmd_entered.store(true);
        return 1;
    });

    const auto sdk_dir = std::filesystem::temp_directory_path() / "viv_cpp_ui_stop_sdk";
    std::filesystem::remove_all(sdk_dir);
    contract.export_python_sdk(sdk_dir.string());

    const auto script_dir = std::filesystem::temp_directory_path() / "viv_cpp_ui_stop_scripts";
    std::filesystem::create_directories(script_dir);
    const auto script = script_dir / "viv_cpp_ui_stop.py";
    {
        std::ofstream ofs(script, std::ios::binary | std::ios::trunc);
        ofs << "import ui_stop_test\n"
               "with ui_stop_test.connect() as app:\n"
               "    try:\n"
               "        app.ui.op()\n"
               "    except BaseException:\n"
               "        pass\n";
    }

    vivarium::HostOptions opts;
    opts.command_ui_queue = &ui_queue;
    vivarium::Host host(contract, opts);
    host.start();

    vivarium::ScriptOptions s_opts;
    s_opts.script_path = script.string();
    s_opts.sdk_directory = sdk_dir.string();
    s_opts.timeout = std::chrono::seconds(10);
    (void)host.spawn_script(s_opts);

    // UI スレッドで drain() を呼ばずに待機タスクが積まれるまで待つ。
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (ui_queue.pending_count() == 0 && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    EXPECT_GT(ui_queue.pending_count(), 0u);

    // UI スレッド上で host.stop() を呼んでもデッドロックしないこと。
    host.stop();
    EXPECT_FALSE(cmd_entered.load());
    std::filesystem::remove(script);
    std::filesystem::remove_all(script_dir);
    std::filesystem::remove_all(sdk_dir);
}

TEST(HostAndUiQueueTest, HandshakeTimeoutAndRequestTimeoutAndUtf8BoundaryTrim) {
    vivarium::Contract contract("timeout_test");
    contract.query("slow.op", [](std::stop_token st) {
        const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        while (!st.stop_requested() && std::chrono::steady_clock::now() < until) {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        if (st.stop_requested()) {
            throw vivarium::RpcException(vivarium::ErrorCode::OperationCancelled, "timed out");
        }
        return 42;
    });

    const auto sdk_dir = std::filesystem::temp_directory_path() / "viv_cpp_timeout_sdk";
    std::filesystem::remove_all(sdk_dir);
    contract.export_python_sdk(sdk_dir.string());

    const auto script_dir = std::filesystem::temp_directory_path() / "viv_cpp_timeout_scripts";
    std::filesystem::create_directories(script_dir);

    vivarium::HostOptions opts;
    opts.handshake_timeout = std::chrono::milliseconds(150);
    opts.request_timeout = std::chrono::milliseconds(150);
    vivarium::Host host(contract, opts);
    host.start();

    // 1) request_timeout による協調キャンセル (-32003)
    const auto slow_script = script_dir / "viv_cpp_slow_req.py";
    {
        std::ofstream ofs(slow_script, std::ios::binary | std::ios::trunc);
        ofs << "import timeout_test\n"
               "with timeout_test.connect() as app:\n"
               "    try:\n"
               "        app.slow.op()\n"
               "        raise AssertionError('expected cancellation')\n"
               "    except timeout_test.VivariumCancelledError as ex:\n"
               "        assert ex.code == -32003, ex\n"
               "print('REQ_TIMEOUT_OK')\n";
    }
    vivarium::ScriptOptions s_opts;
    s_opts.script_path = slow_script.string();
    s_opts.sdk_directory = sdk_dir.string();
    s_opts.timeout = std::chrono::seconds(15);
    const auto slow_res = host.run_script(s_opts);
    EXPECT_EQ(slow_res.exit_code, 0) << slow_res.standard_output << "\n" << slow_res.standard_error;
    EXPECT_NE(slow_res.standard_output.find("REQ_TIMEOUT_OK"), std::string::npos);

    // 2) handshake_timeout による未認証無通信クライアント切断
    const auto idle_script = script_dir / "viv_cpp_idle_hs.py";
    {
        std::ofstream ofs(idle_script, std::ios::binary | std::ios::trunc);
        ofs << "import os, socket, sys, time\n"
               "ep = os.environ['TIMEOUT_TEST_PIPE']\n"
               "t0 = time.monotonic()\n"
               "if sys.platform == 'win32':\n"
               "    f = open(ep, 'r+b', buffering=0)\n"
               "    try:\n"
               "        data = f.read(1)\n"
               "    except OSError:\n"
               "        data = b''\n"
               "    f.close()\n"
               "else:\n"
               "    s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)\n"
               "    s.connect(ep)\n"
               "    s.settimeout(3.0)\n"
               "    data = s.recv(1)\n"
               "    s.close()\n"
               "elapsed = time.monotonic() - t0\n"
               "assert data == b'', data\n"
               "assert elapsed < 2.5, elapsed\n"
               "print('HS_TIMEOUT_OK')\n";
    }
    vivarium::ScriptOptions i_opts;
    i_opts.script_path = idle_script.string();
    i_opts.timeout = std::chrono::seconds(10);
    const auto idle_res = host.run_script(i_opts);
    EXPECT_EQ(idle_res.exit_code, 0) << idle_res.standard_output << "\n" << idle_res.standard_error;
    EXPECT_NE(idle_res.standard_output.find("HS_TIMEOUT_OK"), std::string::npos);

    // 3) ちょうど上限境界 (chunk.size() == remaining) にまたがるマルチバイト UTF-8 切断
    const auto utf8_script = script_dir / "viv_cpp_utf8_trim.py";
    {
        std::ofstream ofs(utf8_script, std::ios::binary | std::ios::trunc);
        ofs << "import sys\n"
               "sys.stdout.buffer.write(b'A' * 63 + 'あ'.encode('utf-8') + b'TAIL')\n"
               "sys.stdout.buffer.flush()\n";
    }
    vivarium::ScriptOptions u_opts;
    u_opts.script_path = utf8_script.string();
    u_opts.max_captured_output_bytes = 64;
    u_opts.timeout = std::chrono::seconds(10);
    const auto utf8_res = host.run_script(u_opts);
    host.stop();
    std::filesystem::remove(slow_script);
    std::filesystem::remove(idle_script);
    std::filesystem::remove(utf8_script);
    std::filesystem::remove_all(script_dir);
    std::filesystem::remove_all(sdk_dir);

    EXPECT_EQ(utf8_res.exit_code, 0);
    EXPECT_EQ(utf8_res.standard_output, std::string(63, 'A'));
}

TEST(HostAndUiQueueTest, NonStdExceptionAndHandshakeDrainAndConcurrentTxPause) {
    vivarium::Contract contract("nonstd_test");
    std::atomic<bool> should_throw{true};
    contract.query("bad.nonstd", [&]() -> int {
        if (should_throw.load()) {
            throw 42;
        }
        return 0;
    });
    contract.query(
        "tx.slow_read",
        [](int ms) {
            std::this_thread::sleep_for(std::chrono::milliseconds(ms));
            return ms;
        },
        vivarium::Arg<int>("ms", "待機ミリ秒。"));
    contract.command("cmd.nonstd", [&]() {
        if (should_throw.load()) {
            throw 99;
        }
    });

    const auto sdk_dir = std::filesystem::temp_directory_path() / "viv_cpp_nonstd_sdk";
    std::filesystem::remove_all(sdk_dir);
    contract.export_python_sdk(sdk_dir.string());

    const auto script_dir = std::filesystem::temp_directory_path() / "viv_cpp_nonstd_scripts";
    std::filesystem::create_directories(script_dir);

    vivarium::HostOptions opts;
    opts.allow_interactive_transactions = true;
    opts.interactive_transaction_timeout = std::chrono::milliseconds(200);
    vivarium::Host host(contract, opts);
    host.start();

    // 1) 非 std::exception 送出時にゲートや inflight_id がリークせず -32603 を返す。
    // 2) ハンドシェイク失敗時にエラー応答が 20/20 回受信できる。
    // 3) 対話型 Tx 中の並行読み取りクエリ（80ms / 320ms）で短い方完了後もタイマーが再開しない。
    const auto py_script = script_dir / "test_nonstd_and_tx.py";
    {
        std::ofstream ofs(py_script, std::ios::binary | std::ios::trunc);
        ofs << "import asyncio, json, os, socket, struct, sys\n"
               "import nonstd_test\n"
               "ep = os.environ['NONSTD_TEST_PIPE']\n"
               "def send_frame(write_fn, obj):\n"
               "    b = json.dumps(obj).encode('utf-8')\n"
               "    write_fn(f'Content-Length: {len(b)}\\r\\n\\r\\n'.encode('ascii') + b)\n"
               "def read_frame(read_fn):\n"
               "    hdr = b''\n"
               "    while b'\\r\\n\\r\\n' not in hdr:\n"
               "        c = read_fn(1)\n"
               "        if not c:\n"
               "            return None\n"
               "        hdr += c\n"
               "    length = "
               "int(hdr.decode('ascii').split('Content-Length:')[1].split('\\r\\n')[0].strip())\n"
               "    body = b''\n"
               "    while len(body) < length:\n"
               "        c = read_fn(length - len(body))\n"
               "        if not c:\n"
               "            return None\n"
               "        body += c\n"
               "    return json.loads(body.decode('utf-8'))\n"
               "for i in range(20):\n"
               "    tr = nonstd_test._runtime._open_transport(ep)\n"
               "    try:\n"
               "        send_frame(tr.write_all, {'jsonrpc': '2.0', 'id': i, 'method': "
               "'rpc.handshake', 'params': {'token': 'bad'}})\n"
               "        resp = read_frame(tr.read_some)\n"
               "    finally:\n"
               "        tr.close()\n"
               "    assert resp is not None and resp['error']['code'] == -32001, (i, resp)\n"
               "with nonstd_test.connect() as app:\n"
               "    try:\n"
               "        app.bad.nonstd()\n"
               "        raise AssertionError('expected -32603')\n"
               "    except nonstd_test.VivariumHostError as ex:\n"
               "        assert ex.code == -32603\n"
               "    try:\n"
               "        with app.transaction('NonStdBatch'):\n"
               "            app.cmd.nonstd()\n"
               "        raise AssertionError('expected tx abort')\n"
               "    except nonstd_test.VivariumTransactionError as ex:\n"
               "        assert ex.code == -32004\n"
               "    assert app.tx.slow_read(10) == 10\n"
               "async def check_parallel_tx():\n"
               "    async with await nonstd_test.connect_async() as aapp:\n"
               "        async with aapp.transaction('ParReads', interactive=True):\n"
               "            r = await asyncio.gather(aapp.tx.slow_read(60), "
               "aapp.tx.slow_read(320))\n"
               "            assert r == [60, 320], r\n"
               "asyncio.run(check_parallel_tx())\n"
               "print('NONSTD_DRAIN_PARTX_OK')\n";
    }
    vivarium::ScriptOptions s_opts;
    s_opts.script_path = py_script.string();
    s_opts.sdk_directory = sdk_dir.string();
    s_opts.timeout = std::chrono::seconds(20);
    const auto res = host.run_script(s_opts);
    host.stop();
    std::filesystem::remove_all(script_dir);
    std::filesystem::remove_all(sdk_dir);

    EXPECT_EQ(res.exit_code, 0) << res.standard_output << "\n" << res.standard_error;
    EXPECT_NE(res.standard_output.find("NONSTD_DRAIN_PARTX_OK"), std::string::npos);
}

TEST(HostAndUiQueueTest, NonStdCommitExceptionReleasesGateAndWatchdogStopSafe) {
    struct ThrowingCommitHandler final : public vivarium::TransactionHandler {
        std::atomic<int> rollbacks{0};
        void begin(std::uint64_t, const std::string&) override {}
        void commit(std::uint64_t) override { throw 123; }
        void rollback(std::uint64_t) override { ++rollbacks; }
    } tx_handler;

    vivarium::internal::ExecutionGate gate;
    vivarium::internal::TransactionCoordinator coord(
        gate, &tx_handler, std::chrono::milliseconds(50), 100, /*allow_interactive=*/true, true,
        [](const std::string&) -> const vivarium::MethodDescriptor* { return nullptr; },
        [](const vivarium::MethodDescriptor&, std::uint64_t, std::uint64_t, std::uint64_t,
           const nlohmann::json&, std::stop_token,
           vivarium::TransactionLeaseTracker*) { return nlohmann::json(nullptr); },
        [](const std::string&, std::uint64_t) {}, {});

    vivarium::internal::SessionTxState st;
    const auto began = coord.handle_tx_begin(1, st, {{"label", "BadCommit"}});
    const auto tx_id = began["txId"].get<std::uint64_t>();
    EXPECT_THROW((void)coord.handle_tx_commit(1, st, tx_id), vivarium::RpcException);
    EXPECT_EQ(tx_handler.rollbacks.load(), 1);
    EXPECT_FALSE(gate.interactive_tx().first.has_value());

    // 並行 pause / resume 参照カウントの検証（1 件目の resume で期限が再開しないこと）。
    const auto began2 = coord.handle_tx_begin(1, st, {{"label", "NestedPause"}});
    const auto tx2 = began2["txId"].get<std::uint64_t>();
    const auto p1 = coord.pause_timer_if_owner(1);
    const auto p2 = coord.pause_timer_if_owner(1);
    EXPECT_EQ(p1, tx2);
    EXPECT_EQ(p2, tx2);
    coord.resume_timer_if_owner(1, p1);
    std::this_thread::sleep_for(std::chrono::milliseconds(120));
    EXPECT_TRUE(gate.interactive_tx().first.has_value());
    coord.resume_timer_if_owner(1, p2);
    std::this_thread::sleep_for(std::chrono::milliseconds(140));
    EXPECT_FALSE(gate.interactive_tx().first.has_value());
    coord.shutdown();
}

TEST(HostAndUiQueueTest, RapidStartConnectAndStopDoesNotDeadlockListener) {
    vivarium::Contract contract("rapid_stop_test");
    for (int iter = 0; iter < 25; ++iter) {
        vivarium::HostOptions opts;
        opts.handshake_timeout = std::chrono::milliseconds(200);
        vivarium::Host host(contract, opts);
        host.start();
        const std::string ep = host.endpoint();
        std::atomic<bool> stop_clients{false};
        std::vector<std::thread> clients;
        clients.reserve(4);
        for (int c = 0; c < 4; ++c) {
            clients.emplace_back([&ep, &stop_clients]() {
                while (!stop_clients.load(std::memory_order_acquire)) {
#ifdef _WIN32
                    const int wlen = MultiByteToWideChar(CP_UTF8, 0, ep.data(),
                                                         static_cast<int>(ep.size()), nullptr, 0);
                    if (wlen > 0) {
                        std::wstring wep(static_cast<std::size_t>(wlen), L'\0');
                        MultiByteToWideChar(CP_UTF8, 0, ep.data(), static_cast<int>(ep.size()),
                                            wep.data(), wlen);
                        HANDLE h = CreateFileW(wep.c_str(), GENERIC_READ | GENERIC_WRITE, 0,
                                               nullptr, OPEN_EXISTING, 0, nullptr);
                        if (h != INVALID_HANDLE_VALUE) {
                            CloseHandle(h);
                        }
                    }
#else
                    sockaddr_un addr{};
                    if (ep.size() < sizeof(addr.sun_path)) {
                        const int fd = ::socket(AF_UNIX, SOCK_STREAM, 0);
                        if (fd >= 0) {
                            addr.sun_family = AF_UNIX;
                            std::memcpy(addr.sun_path, ep.c_str(), ep.size() + 1);
                            (void)::connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr));
                            ::close(fd);
                        }
                    }
#endif
                    std::this_thread::yield();
                }
            });
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
        host.stop();
        stop_clients.store(true, std::memory_order_release);
        for (auto& t : clients) {
            t.join();
        }
    }
}
