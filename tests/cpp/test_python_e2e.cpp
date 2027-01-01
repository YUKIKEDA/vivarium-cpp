/**
 * @file test_python_e2e.cpp
 * @brief 実 Python サブプロセスを用いた E2E（Opt-in ガード・対話型 Tx
 * 進捗継承・SHM・出力ラッチ）検証です。
 */
#include "vivarium/vivarium.hpp"

#include <atomic>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <gtest/gtest.h>
#include <map>
#include <mutex>
#include <numeric>
#include <optional>
#include <string>
#include <thread>
#include <vector>

namespace e2e {

struct Note {
    int id = 0;
    std::string text;
};

struct NoteErr {
    std::string reason;
};

enum class E2EMode { FastPath, SafeMode };

} // namespace e2e

VIVARIUM_REGISTER_STRUCT(e2e::Note, "Note", "E2E ノート。",
                         VIVARIUM_FIELD(e2e::Note, id, "id", "ID。"),
                         VIVARIUM_FIELD(e2e::Note, text, "text", "本文。"));
VIVARIUM_REGISTER_STRUCT(e2e::NoteErr, "NoteErr", "E2E エラー。",
                         VIVARIUM_FIELD(e2e::NoteErr, reason, "reason", "理由。"));
VIVARIUM_REGISTER_ENUM(e2e::E2EMode, "E2EMode", "E2E モード。",
                       {e2e::E2EMode::FastPath, "FastPath", "fast", "高速。"},
                       {e2e::E2EMode::SafeMode, "SafeMode", "safe", "安全。"});

namespace {

std::filesystem::path write_temp_script(const std::string& name, const std::string& content) {
    const auto dir = std::filesystem::temp_directory_path() / "viv_cpp_e2e_scripts";
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    const auto path = dir / name;
    std::ofstream ofs(path, std::ios::binary | std::ios::trunc);
    ofs << content;
    return path;
}

} // namespace

TEST(PythonE2ETest, DefaultHostRejectsInteractiveTxAndAllowsBatchAndRedactsErrors) {
    vivarium::Contract contract("e2e_default");
    std::vector<e2e::Note> notes;
    std::mutex mu;
    contract.command(
        "note.add",
        [&](const std::string& text) {
            std::lock_guard lock(mu);
            e2e::Note n{static_cast<int>(notes.size()) + 1, text};
            notes.push_back(n);
            return n;
        },
        vivarium::Arg<std::string>("text", "本文。"));
    contract.query("note.list", [&]() {
        std::lock_guard lock(mu);
        return notes;
    });
    contract.query("op.secret", [&]() -> int {
        std::lock_guard lock(mu);
        if (notes.size() < 1000000) {
            throw std::runtime_error("TOP_SECRET_999");
        }
        return 0;
    });

    const auto sdk_dir = std::filesystem::temp_directory_path() / "viv_cpp_e2e_sdk1";
    std::filesystem::remove_all(sdk_dir);
    contract.export_python_sdk(sdk_dir.string());

    vivarium::HostOptions opts;
    opts.include_exception_details = false;
    vivarium::Host host(contract, opts);
    host.start();

    const auto script = write_temp_script("test_default_optin.py", R"(
import asyncio
import e2e_default

with e2e_default.connect() as app:
    try:
        with app.transaction("Nope", interactive=True):
            app.note.add("x")
        raise AssertionError("expected VivariumTransactionError")
    except e2e_default.VivariumTransactionError as ex:
        assert ex.code == -32004, ex

    with app.transaction("BatchOk"):
        app.note.add("one")
        app.note.add("two")
    assert [n.text for n in app.note.list()] == ["one", "two"]

    try:
        app.op.secret()
        raise AssertionError("expected VivariumHostError")
    except e2e_default.VivariumHostError as ex:
        assert ex.code == -32603
        assert "TOP_SECRET_999" not in ex.message

async def run_async() -> None:
    async with await e2e_default.connect_async() as aapp:
        try:
            async with aapp.transaction("NopeAsync", interactive=True):
                await aapp.note.add("y")
            raise AssertionError("expected VivariumTransactionError")
        except e2e_default.VivariumTransactionError as ex:
            assert ex.code == -32004, ex
        async with aapp.transaction("BatchAsyncOk"):
            await aapp.note.add("three")
        assert [n.text for n in await aapp.note.list()] == ["one", "two", "three"]

asyncio.run(run_async())
print("DEFAULT_OPTIN_E2E_OK")
)");

    vivarium::ScriptOptions s_opts;
    s_opts.script_path = script.string();
    s_opts.sdk_directory = sdk_dir.string();
    s_opts.timeout = std::chrono::seconds(20);
    const auto res = host.run_script(s_opts);
    host.stop();
    std::filesystem::remove_all(sdk_dir);

    EXPECT_EQ(res.exit_code, 0) << res.standard_output << "\n" << res.standard_error;
    EXPECT_NE(res.standard_output.find("DEFAULT_OPTIN_E2E_OK"), std::string::npos);
}

TEST(PythonE2ETest, InteractiveTxProgressEventNoDeadlockAndOutputTruncationLatch) {
    vivarium::Contract contract("e2e_adv");
    vivarium::Host* host_ptr = nullptr;
    contract.event<int>("tx.note", "通知。");
    contract.command("tx.work", [&](vivarium::ProgressReporter progress) {
        if (host_ptr != nullptr)
            host_ptr->publish_event("tx.note", 1);
        progress.report(0.5, "half");
        return 1;
    });
    contract.query("tx.read", []() { return 99; });

    const auto sdk_dir = std::filesystem::temp_directory_path() / "viv_cpp_e2e_sdk2";
    std::filesystem::remove_all(sdk_dir);
    contract.export_python_sdk(sdk_dir.string());

    vivarium::HostOptions opts;
    opts.allow_interactive_transactions = true;
    vivarium::Host host(contract, opts);
    host_ptr = &host;
    host.start();

    const auto script = write_temp_script("test_tx_progress.py", R"(
import threading
import e2e_adv

with e2e_adv.connect() as app:
    ev_done = threading.Event()
    ev_errs = []
    prog_vals = []

    def on_ev(_t, _p):
        try:
            app.tx.read()
        except BaseException as ex:
            ev_errs.append(ex)
        finally:
            ev_done.set()

    def on_prog(_p, _m):
        prog_vals.append(app.tx.read())

    app.add_event_listener(on_ev)
    with app.transaction("LiveDl", interactive=True):
        assert app.tx.work(on_progress=on_prog) == 1
    assert ev_done.wait(timeout=3.0)
    assert prog_vals == [99], prog_vals
    assert len(ev_errs) == 1 and isinstance(ev_errs[0], e2e_adv.VivariumTransactionError), ev_errs

print("LIVE_TX_PROGRESS_CPP_OK")
)");

    vivarium::ScriptOptions s_opts;
    s_opts.script_path = script.string();
    s_opts.sdk_directory = sdk_dir.string();
    s_opts.timeout = std::chrono::seconds(20);
    const auto res = host.run_script(s_opts);
    EXPECT_EQ(res.exit_code, 0) << res.standard_output << "\n" << res.standard_error;
    EXPECT_NE(res.standard_output.find("LIVE_TX_PROGRESS_CPP_OK"), std::string::npos);

    // 改行なし大量出力 + 後続短い行で切り捨てラッチが機能することを検証。
    const auto flood = write_temp_script("test_flood.py", R"(
import sys
sys.stdout.write("A" * 200)
sys.stdout.write("\nAFTER_TAIL\n")
sys.stdout.flush()
)");
    vivarium::ScriptOptions f_opts;
    f_opts.script_path = flood.string();
    f_opts.max_captured_output_bytes = 64;
    f_opts.timeout = std::chrono::seconds(15);
    const auto f_res = host.run_script(f_opts);
    host.stop();
    std::filesystem::remove_all(sdk_dir);

    EXPECT_EQ(f_res.exit_code, 0);
    EXPECT_EQ(f_res.standard_output, std::string(64, 'A'));
    EXPECT_EQ(f_res.standard_output.find("AFTER_TAIL"), std::string::npos);
}

TEST(PythonE2ETest, SessionDiscoveryWithoutEnvVarsAndNonPrimitiveDefaultsEndToEnd) {
    vivarium::Contract contract("e2e_disc");
    contract.query(
        "cfg.echo",
        [](e2e::E2EMode mode, const std::vector<std::string>& tags,
           const std::map<std::string, int>& counts, const e2e::Note& note) {
            return note.text + ":" + (mode == e2e::E2EMode::FastPath ? "fast" : "safe") + ":" +
                   std::to_string(tags.size()) + ":" + std::to_string(counts.size());
        },
        vivarium::Arg<e2e::E2EMode>("mode", e2e::E2EMode::FastPath, "モード。"),
        vivarium::Arg<std::vector<std::string>>("tags", std::vector<std::string>{"a", "b"},
                                                "タグ。"),
        vivarium::Arg<std::map<std::string, int>>("counts", std::map<std::string, int>{{"k", 1}},
                                                  "辞書。"),
        vivarium::Arg<e2e::Note>("note", e2e::Note{1, "hi"}, "ノート。"));

    const auto sdk_dir = std::filesystem::temp_directory_path() / "viv_cpp_e2e_sdk_disc";
    const auto disc_dir = std::filesystem::temp_directory_path() / "viv_cpp_e2e_disc_root";
    std::filesystem::remove_all(sdk_dir);
    std::filesystem::remove_all(disc_dir);
    contract.export_python_sdk(sdk_dir.string());

    vivarium::HostOptions opts;
    opts.window_title = "DiscoveryE2E";
    opts.enable_session_discovery = true;
    opts.session_discovery_base_dir = disc_dir.string();
    vivarium::Host host(contract, opts);
    host.start();

    const auto script = write_temp_script("test_discovery_defaults.py", R"(
import os, sys
import e2e_disc

# ホストが run_script() で自動注入する接続環境変数を消去し、ディスカバリ経路のみを検証する。
os.environ.pop("E2E_DISC_PIPE", None)
os.environ.pop("E2E_DISC_TOKEN", None)
sessions = e2e_disc.discover_sessions(session_base_dir=sys.argv[1])
assert len(sessions) == 1, sessions
assert sessions[0]["windowTitle"] == "DiscoveryE2E", sessions[0]
with e2e_disc.connect(session_base_dir=sys.argv[1]) as app:
    assert app.cfg.echo() == "hi:fast:2:1"
    assert app.cfg.echo(mode=e2e_disc.E2EMode.SAFE_MODE, tags=["x"]) == "hi:safe:1:1"
print("DISCOVERY_AND_DEFAULTS_OK")
)");

    vivarium::ScriptOptions s_opts;
    s_opts.script_path = script.string();
    s_opts.sdk_directory = sdk_dir.string();
    s_opts.args = {disc_dir.string()};
    s_opts.timeout = std::chrono::seconds(20);
    const auto res = host.run_script(s_opts);
    host.stop();
    std::filesystem::remove_all(sdk_dir);
    std::filesystem::remove_all(disc_dir);

    EXPECT_EQ(res.exit_code, 0) << res.standard_output << "\n" << res.standard_error;
    EXPECT_NE(res.standard_output.find("DISCOVERY_AND_DEFAULTS_OK"), std::string::npos);
}

TEST(PythonE2ETest, ZeroByteShmAndPosixFdNoLeakAndInteractiveIdleTimeout) {
    vivarium::Contract contract("e2e_shm_fd");
    contract.query("noop.ok", []() { return 1; });

    const auto sdk_dir = std::filesystem::temp_directory_path() / "viv_cpp_e2e_sdk_shm0";
    std::filesystem::remove_all(sdk_dir);
    contract.export_python_sdk(sdk_dir.string());

    vivarium::HostOptions opts;
    opts.allow_interactive_transactions = true;
    opts.interactive_transaction_timeout = std::chrono::milliseconds(120);
    vivarium::Host host(contract, opts);
    host.start();

    const auto script = write_temp_script("test_zero_shm_and_fd.py", R"(
import os, stat, sys, time
import e2e_shm_fd

# POSIX では子プロセスへホストの Unix ドメイン待受ソケット FD が継承されないことを検査する。
if sys.platform != "win32":
    for entry in os.listdir("/proc/self/fd") if os.path.isdir("/proc/self/fd") else []:
        fd = int(entry)
        if fd <= 2:
            continue
        try:
            st = os.fstat(fd)
        except OSError:
            continue
        assert not stat.S_ISSOCK(st.st_mode), f"leaked socket fd={fd}"

with e2e_shm_fd.connect() as app:
    b0 = app.alloc_blob(0)
    assert len(b0.as_memoryview()) == 0
    b0.close()
    t0 = app.alloc_tensor([0, 4], "f32")
    assert t0.ref.shape == [0, 4]
    t0.close()

    # 対話型 Tx のアイドルタイムアウト自動ロールバック検証
    tx = app.transaction("IdleRollback", interactive=True)
    tx.__enter__()
    time.sleep(0.35)
    try:
        app.noop.ok()
        raise AssertionError("expected idle timeout abort")
    except e2e_shm_fd.VivariumTransactionError as ex:
        assert ex.code == -32004, ex
    finally:
        try:
            tx.__exit__(None, None, None)
        except e2e_shm_fd.VivariumTransactionError:
            pass

print("ZERO_SHM_FD_IDLE_OK")
)");

    vivarium::ScriptOptions s_opts;
    s_opts.script_path = script.string();
    s_opts.sdk_directory = sdk_dir.string();
    s_opts.timeout = std::chrono::seconds(20);
    const auto res = host.run_script(s_opts);
    host.stop();
    std::filesystem::remove_all(sdk_dir);

    EXPECT_EQ(res.exit_code, 0) << res.standard_output << "\n" << res.standard_error;
    EXPECT_NE(res.standard_output.find("ZERO_SHM_FD_IDLE_OK"), std::string::npos);
}
