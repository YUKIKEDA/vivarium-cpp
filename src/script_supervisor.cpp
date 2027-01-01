/**
 * @file script_supervisor.cpp
 * @brief Job Object / プロセスグループによる子孫終了および固定長チャンク切り捨てラッチ実装です。
 */
#include "internal/script_supervisor.hpp"

#include "vivarium/errors.hpp"
#include "vivarium/python.hpp"

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <sstream>
#include <vector>

#ifdef _WIN32
#include <windows.h>
#else
#include <cerrno>
#include <csignal>
#include <fcntl.h>
#include <spawn.h>
#include <sys/resource.h>
#include <sys/wait.h>
#include <unistd.h>
#ifndef __APPLE__
extern char** environ;
#else
#include <crt_externs.h>
#endif
#endif

namespace vivarium::internal {

namespace {

std::string path_to_utf8(const std::filesystem::path& p) {
    const std::u8string u8 = p.u8string();
    return std::string(reinterpret_cast<const char*>(u8.data()), u8.size());
}

std::filesystem::path utf8_to_path(std::string_view s) {
    return std::filesystem::path(
        std::u8string_view(reinterpret_cast<const char8_t*>(s.data()), s.size()));
}

std::string get_env_string(const char* name) {
#ifdef _WIN32
    const std::wstring wname(name, name + std::strlen(name));
    const DWORD needed = GetEnvironmentVariableW(wname.c_str(), nullptr, 0);
    if (needed == 0) {
        return {};
    }
    std::wstring wbuf(needed, L'\0');
    const DWORD written = GetEnvironmentVariableW(wname.c_str(), wbuf.data(), needed);
    if (written == 0) {
        return {};
    }
    wbuf.resize(written);
    const int n = WideCharToMultiByte(CP_UTF8, 0, wbuf.data(), static_cast<int>(wbuf.size()),
                                      nullptr, 0, nullptr, nullptr);
    if (n <= 0) {
        return {};
    }
    std::string out(static_cast<std::size_t>(n), '\0');
    WideCharToMultiByte(CP_UTF8, 0, wbuf.data(), static_cast<int>(wbuf.size()), out.data(), n,
                        nullptr, nullptr);
    return out;
#else
    if (const char* v = std::getenv(name); v != nullptr) {
        return std::string(v);
    }
    return {};
#endif
}

void trim_incomplete_utf8_tail(std::string& s) {
    if (s.empty()) {
        return;
    }
    // 末尾から最大 3 バイト遡って先頭バイトを探し、不完全なマルチバイト列だけを取り除く。
    std::size_t back = 0;
    const std::size_t max_back = std::min<std::size_t>(s.size(), 4);
    while (back < max_back) {
        const std::size_t idx = s.size() - 1 - back;
        const unsigned char b = static_cast<unsigned char>(s[idx]);
        if ((b & 0xC0u) == 0x80u) {
            ++back;
            continue;
        }
        std::size_t expected_len = 1;
        if ((b & 0x80u) == 0x00u) {
            expected_len = 1;
        } else if ((b & 0xE0u) == 0xC0u) {
            expected_len = 2;
        } else if ((b & 0xF0u) == 0xE0u) {
            expected_len = 3;
        } else if ((b & 0xF8u) == 0xF0u) {
            expected_len = 4;
        } else {
            // 不正な単独先頭バイトは切り捨てる。
            s.resize(idx);
            return;
        }
        const std::size_t actual_len = s.size() - idx;
        if (actual_len < expected_len) {
            s.resize(idx);
        }
        return;
    }
    // 4 バイト連続して継続バイト（10xxxxxx）なら末尾の不完全断片を除去する。
    s.resize(s.size() - back);
}

#ifdef _WIN32
std::wstring utf8_to_wide(std::string_view s) {
    if (s.empty())
        return {};
    const int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    std::wstring out(static_cast<std::size_t>(n), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), out.data(), n);
    return out;
}

std::wstring quote_win_arg(std::string_view arg) {
    const std::wstring warg = utf8_to_wide(arg);
    std::wstring w;
    w.reserve(warg.size() + 2);
    w.push_back(L'"');
    std::size_t backslashes = 0;
    for (wchar_t c : warg) {
        if (c == L'\\') {
            ++backslashes;
        } else if (c == L'"') {
            w.append(backslashes * 2 + 1, L'\\');
            w.push_back(L'"');
            backslashes = 0;
        } else {
            w.append(backslashes, L'\\');
            backslashes = 0;
            w.push_back(c);
        }
    }
    w.append(backslashes * 2, L'\\');
    w.push_back(L'"');
    return w;
}

std::wstring build_env_block(const std::map<std::string, std::optional<std::string>>& overrides) {
    std::map<std::wstring, std::wstring> env;
    LPWCH raw = GetEnvironmentStringsW();
    if (raw != nullptr) {
        for (const wchar_t* p = raw; *p != L'\0';) {
            const std::wstring entry(p);
            const std::size_t eq = entry.find(L'=');
            if (eq != std::wstring::npos && eq > 0) {
                env[entry.substr(0, eq)] = entry.substr(eq + 1);
            }
            p += entry.size() + 1;
        }
        FreeEnvironmentStringsW(raw);
    }
    for (const auto& [k, v] : overrides) {
        const std::wstring wk = utf8_to_wide(k);
        if (v.has_value()) {
            env[wk] = utf8_to_wide(*v);
        } else {
            env.erase(wk);
        }
    }
    std::wstring block;
    for (const auto& [k, v] : env) {
        block += k;
        block.push_back(L'=');
        block += v;
        block.push_back(L'\0');
    }
    block.push_back(L'\0');
    return block;
}
#endif

} // namespace

struct ActiveScript::PlatformState {
#ifdef _WIN32
    HANDLE process = nullptr;
    HANDLE job = nullptr;
    HANDLE out_read = nullptr;
    HANDLE err_read = nullptr;
#else
    std::mutex proc_mutex;
    std::condition_variable proc_cv;
    pid_t pid = -1;
    int out_read = -1;
    int err_read = -1;
#endif
};

ActiveScript::ActiveScript(std::uint64_t script_id, const ScriptOptions& options)
    : script_id_(script_id), options_(options), platform_(std::make_unique<PlatformState>()) {
}

ActiveScript::~ActiveScript() {
    cancel();
    if (monitor_thread_.joinable()) {
        monitor_thread_.join();
    }
#ifdef _WIN32
    if (platform_->out_read != nullptr)
        CloseHandle(platform_->out_read);
    if (platform_->err_read != nullptr)
        CloseHandle(platform_->err_read);
    if (platform_->job != nullptr)
        CloseHandle(platform_->job);
    if (platform_->process != nullptr)
        CloseHandle(platform_->process);
#else
    if (platform_->out_read >= 0)
        ::close(platform_->out_read);
    if (platform_->err_read >= 0)
        ::close(platform_->err_read);
#endif
}

void ActiveScript::append_captured(std::string_view chunk, bool is_stderr) {
    std::lock_guard lock(buf_mutex_);
    bool& truncated = is_stderr ? stderr_truncated_ : stdout_truncated_;
    std::string& buf = is_stderr ? stderr_buf_ : stdout_buf_;
    if (truncated) {
        return;
    }
    const std::size_t limit = options_.max_captured_output_bytes == 0
                                  ? 1024ULL * 1024ULL
                                  : options_.max_captured_output_bytes;
    if (buf.size() >= limit) {
        truncated = true;
        return;
    }
    const std::size_t remaining = limit - buf.size();
    if (chunk.size() < remaining) {
        buf.append(chunk);
    } else {
        // chunk.size() == remaining の境界でも不完全 UTF-8 末尾を残さないようトリムしてラッチする。
        buf.append(chunk.substr(0, remaining));
        trim_incomplete_utf8_tail(buf);
        truncated = true;
    }
}

void ActiveScript::kill_tree() noexcept {
#ifdef _WIN32
    if (platform_->job != nullptr) {
        TerminateJobObject(platform_->job, 1);
    } else if (platform_->process != nullptr) {
        TerminateProcess(platform_->process, 1);
    }
#else
    pid_t target = -1;
    {
        std::lock_guard lock(platform_->proc_mutex);
        target = platform_->pid;
    }
    if (target <= 0) {
        return;
    }
    // まず SIGTERM で finally / atexit に猶予を与え、未終了なら SIGKILL へ昇格する。
    (void)::kill(-target, SIGTERM);
    {
        std::unique_lock lock(platform_->proc_mutex);
        if (platform_->proc_cv.wait_for(lock, std::chrono::milliseconds(150),
                                        [&]() { return platform_->pid != target; })) {
            return;
        }
        if (platform_->pid == target) {
            (void)::kill(-target, SIGKILL);
        }
    }
#endif
}

void ActiveScript::cancel() noexcept {
    if (!cancelled_.exchange(true)) {
        kill_tree();
    }
}

ScriptResult ActiveScript::wait() {
    std::unique_lock lock(done_mutex_);
    done_cv_.wait(lock, [this]() { return done_.load(); });
    return result_;
}

std::shared_ptr<ActiveScript>
ActiveScript::start(std::uint64_t script_id, const ScriptOptions& options,
                    const std::string& env_prefix, const std::string& endpoint,
                    const std::string& auth_token, std::stop_token stop_token) {
    if (options.script_path.empty() ||
        !std::filesystem::exists(utf8_to_path(options.script_path))) {
        throw VivariumException("Python スクリプトが見つかりません: " + options.script_path);
    }
    auto py_res = resolve_python(options.python_executable, options.app_base_directory);
    if (!py_res.has_value()) {
        throw VivariumException("Python 3.11+ の解決に失敗しました: " + py_res.error().message);
    }

    auto script = std::shared_ptr<ActiveScript>(new ActiveScript(script_id, options));
    std::map<std::string, std::optional<std::string>> env_overrides = options.environment;
    env_overrides["PYTHONUTF8"] = std::string("1");
    env_overrides["PYTHONIOENCODING"] = std::string("utf-8");
    env_overrides[env_prefix + "_PIPE"] = endpoint;
    env_overrides[env_prefix + "_TOKEN"] = auth_token;
    if (!options.sdk_directory.empty()) {
        const std::string sdk_abs =
            path_to_utf8(std::filesystem::absolute(utf8_to_path(options.sdk_directory)));
        const std::string existing = get_env_string("PYTHONPATH");
#ifdef _WIN32
        const char sep = ';';
#else
        const char sep = ':';
#endif
        env_overrides["PYTHONPATH"] = existing.empty() ? sdk_abs : (sdk_abs + sep + existing);
    }

    const std::filesystem::path script_abs =
        std::filesystem::absolute(utf8_to_path(options.script_path));
    const std::string script_abs_utf8 = path_to_utf8(script_abs);
    const std::string work_dir = path_to_utf8(script_abs.parent_path());

#ifdef _WIN32
    SECURITY_ATTRIBUTES sa{sizeof(SECURITY_ATTRIBUTES), nullptr, TRUE};
    HANDLE out_read = nullptr, out_write = nullptr;
    HANDLE err_read = nullptr, err_write = nullptr;
    if (!CreatePipe(&out_read, &out_write, &sa, 0) || !CreatePipe(&err_read, &err_write, &sa, 0)) {
        throw VivariumException("子プロセス出力パイプの作成に失敗しました。");
    }
    SetHandleInformation(out_read, HANDLE_FLAG_INHERIT, 0);
    SetHandleInformation(err_read, HANDLE_FLAG_INHERIT, 0);

    std::wstring cmdline = utf8_to_wide(py_res->executable_path);
    cmdline = L"\"" + cmdline + L"\" -u " + quote_win_arg(script_abs_utf8);
    for (const auto& arg : options.args) {
        cmdline.push_back(L' ');
        cmdline += quote_win_arg(arg);
    }
    std::wstring env_block = build_env_block(env_overrides);
    STARTUPINFOW si{};
    si.cb = sizeof(STARTUPINFOW);
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdOutput = out_write;
    si.hStdError = err_write;
    si.hStdInput = GetStdHandle(STD_INPUT_HANDLE);
    PROCESS_INFORMATION pi{};
    const std::wstring wdir = utf8_to_wide(work_dir);

    BOOL ok = CreateProcessW(nullptr, cmdline.data(), nullptr, nullptr, TRUE,
                             CREATE_NO_WINDOW | CREATE_UNICODE_ENVIRONMENT, env_block.data(),
                             wdir.empty() ? nullptr : wdir.c_str(), &si, &pi);
    CloseHandle(out_write);
    CloseHandle(err_write);
    if (!ok) {
        CloseHandle(out_read);
        CloseHandle(err_read);
        throw VivariumException("Python サブプロセスの起動に失敗しました。");
    }
    HANDLE job = CreateJobObjectW(nullptr, nullptr);
    if (job != nullptr) {
        JOBOBJECT_EXTENDED_LIMIT_INFORMATION jeli{};
        jeli.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
        SetInformationJobObject(job, JobObjectExtendedLimitInformation, &jeli, sizeof(jeli));
        AssignProcessToJobObject(job, pi.hProcess);
    }
    CloseHandle(pi.hThread);
    script->platform_->process = pi.hProcess;
    script->platform_->job = job;
    script->platform_->out_read = out_read;
    script->platform_->err_read = err_read;
#else
    auto set_cloexec = [](int fd) noexcept {
        if (fd < 0)
            return;
        const int flags = ::fcntl(fd, F_GETFD);
        if (flags >= 0) {
            (void)::fcntl(fd, F_SETFD, flags | FD_CLOEXEC);
        }
    };
    int out_pipe[2]{-1, -1};
    int err_pipe[2]{-1, -1};
    if (::pipe(out_pipe) != 0 || ::pipe(err_pipe) != 0) {
        if (out_pipe[0] >= 0)
            ::close(out_pipe[0]);
        if (out_pipe[1] >= 0)
            ::close(out_pipe[1]);
        if (err_pipe[0] >= 0)
            ::close(err_pipe[0]);
        if (err_pipe[1] >= 0)
            ::close(err_pipe[1]);
        throw VivariumException("子プロセス出力パイプの作成に失敗しました。");
    }
    set_cloexec(out_pipe[0]);
    set_cloexec(out_pipe[1]);
    set_cloexec(err_pipe[0]);
    set_cloexec(err_pipe[1]);

    // fork / posix_spawn 前に argv と envp を完全構築し、子プロセス内のヒープ確保を避ける。
    std::vector<std::string> argv_storage;
    argv_storage.push_back(py_res->executable_path);
    argv_storage.push_back("-u");
    argv_storage.push_back(script_abs_utf8);
    for (const auto& a : options.args)
        argv_storage.push_back(a);
    std::vector<char*> argv;
    argv.reserve(argv_storage.size() + 1);
    for (auto& a : argv_storage)
        argv.push_back(a.data());
    argv.push_back(nullptr);

    std::map<std::string, std::string> merged_env;
#ifdef __APPLE__
    char** base_env = *_NSGetEnviron();
#else
    char** base_env = environ;
#endif
    if (base_env != nullptr) {
        for (char** ep = base_env; *ep != nullptr; ++ep) {
            const std::string_view entry(*ep);
            const std::size_t eq = entry.find('=');
            if (eq != std::string_view::npos && eq > 0) {
                merged_env[std::string(entry.substr(0, eq))] = std::string(entry.substr(eq + 1));
            }
        }
    }
    for (const auto& [k, v] : env_overrides) {
        if (v.has_value()) {
            merged_env[k] = *v;
        } else {
            merged_env.erase(k);
        }
    }
    std::vector<std::string> env_storage;
    env_storage.reserve(merged_env.size());
    for (const auto& [k, v] : merged_env) {
        env_storage.push_back(k + "=" + v);
    }
    std::vector<char*> envp;
    envp.reserve(env_storage.size() + 1);
    for (auto& e : env_storage)
        envp.push_back(e.data());
    envp.push_back(nullptr);

    pid_t pid = -1;
#if defined(VIVARIUM_HAS_SPAWN_CHDIR_STD) || defined(VIVARIUM_HAS_SPAWN_CHDIR_NP)
    posix_spawn_file_actions_t fa;
    posix_spawn_file_actions_init(&fa);
    posix_spawn_file_actions_adddup2(&fa, out_pipe[1], STDOUT_FILENO);
    posix_spawn_file_actions_adddup2(&fa, err_pipe[1], STDERR_FILENO);
    if (!work_dir.empty()) {
#ifdef VIVARIUM_HAS_SPAWN_CHDIR_STD
        posix_spawn_file_actions_addchdir(&fa, work_dir.c_str());
#else
        posix_spawn_file_actions_addchdir_np(&fa, work_dir.c_str());
#endif
    }
    posix_spawnattr_t attr;
    posix_spawnattr_init(&attr);
    posix_spawnattr_setflags(&attr, POSIX_SPAWN_SETPGROUP);
    posix_spawnattr_setpgroup(&attr, 0);
    const int rc =
        ::posix_spawn(&pid, py_res->executable_path.c_str(), &fa, &attr, argv.data(), envp.data());
    posix_spawnattr_destroy(&attr);
    posix_spawn_file_actions_destroy(&fa);
    if (rc != 0) {
        ::close(out_pipe[0]);
        ::close(out_pipe[1]);
        ::close(err_pipe[0]);
        ::close(err_pipe[1]);
        throw VivariumException("posix_spawn に失敗しました。");
    }
#else
    long max_fd = 1024;
    struct rlimit rl{};
    if (::getrlimit(RLIMIT_NOFILE, &rl) == 0 && rl.rlim_cur != RLIM_INFINITY &&
        rl.rlim_cur < 65536) {
        max_fd = static_cast<long>(rl.rlim_cur);
    }
    pid = ::fork();
    if (pid < 0) {
        ::close(out_pipe[0]);
        ::close(out_pipe[1]);
        ::close(err_pipe[0]);
        ::close(err_pipe[1]);
        throw VivariumException("fork に失敗しました。");
    }
    if (pid == 0) {
        // fork 後は async-signal-safe な関数のみを呼び出す。
        ::setpgid(0, 0);
        ::dup2(out_pipe[1], STDOUT_FILENO);
        ::dup2(err_pipe[1], STDERR_FILENO);
        for (int fd = 3; fd < max_fd; ++fd) {
            (void)::close(fd);
        }
        if (!work_dir.empty() && ::chdir(work_dir.c_str()) != 0) {
            ::_exit(126);
        }
        ::execve(py_res->executable_path.c_str(), argv.data(), envp.data());
        ::_exit(127);
    }
    ::setpgid(pid, pid);
#endif
    ::close(out_pipe[1]);
    ::close(err_pipe[1]);
    script->platform_->pid = pid;
    script->platform_->out_read = out_pipe[0];
    script->platform_->err_read = err_pipe[0];
#endif

    script->monitor_thread_ =
        std::thread([raw = script.get(), stop_token = std::move(stop_token)]() {
            std::stop_callback stop_cb(stop_token, [raw]() { raw->cancel(); });
            std::atomic<bool> finished{false};
            std::thread timer_thread;
            if (raw->options_.timeout.count() > 0) {
                timer_thread = std::thread([raw, &finished]() {
                    const auto deadline = std::chrono::steady_clock::now() + raw->options_.timeout;
                    while (!finished.load() && std::chrono::steady_clock::now() < deadline) {
                        std::this_thread::sleep_for(std::chrono::milliseconds(15));
                    }
                    if (!finished.load()) {
                        raw->timed_out_.store(true);
                        raw->kill_tree();
                    }
                });
            }

            auto pump = [raw](bool is_stderr) {
                char buf[4096];
                std::string line_buf;
                bool overflow = false;
                const std::size_t max_line =
                    std::clamp<std::size_t>(raw->options_.max_captured_output_bytes,
                                            std::size_t{4096}, std::size_t{1024} * 1024);
                auto emit_line = [&](const std::string& line) {
                    if (raw->options_.on_output) {
                        try {
                            raw->options_.on_output(ScriptOutputLine{is_stderr, line});
                        } catch (...) {
                        }
                    }
                };
                while (true) {
#ifdef _WIN32
                    DWORD n = 0;
                    HANDLE h = is_stderr ? raw->platform_->err_read : raw->platform_->out_read;
                    if (!ReadFile(h, buf, sizeof(buf), &n, nullptr) || n == 0) {
                        break;
                    }
                    const std::size_t count = static_cast<std::size_t>(n);
#else
                    const int fd = is_stderr ? raw->platform_->err_read : raw->platform_->out_read;
                    const ssize_t n = ::read(fd, buf, sizeof(buf));
                    if (n <= 0) {
                        if (n < 0 && errno == EINTR)
                            continue;
                        break;
                    }
                    const std::size_t count = static_cast<std::size_t>(n);
#endif
                    raw->append_captured(std::string_view(buf, count), is_stderr);
                    if (raw->options_.on_output) {
                        for (std::size_t i = 0; i < count; ++i) {
                            const char c = buf[i];
                            if (c == '\n') {
                                if (!line_buf.empty() && line_buf.back() == '\r') {
                                    line_buf.pop_back();
                                }
                                emit_line(line_buf);
                                line_buf.clear();
                                overflow = false;
                            } else if (!overflow) {
                                if (line_buf.size() < max_line)
                                    line_buf.push_back(c);
                                else
                                    overflow = true;
                            }
                        }
                    }
                }
                if (!line_buf.empty()) {
                    emit_line(line_buf);
                }
            };

            std::thread out_t(pump, false);
            std::thread err_t(pump, true);

            int exit_code = -1;
#ifdef _WIN32
            WaitForSingleObject(raw->platform_->process, INFINITE);
            DWORD code = 0;
            if (GetExitCodeProcess(raw->platform_->process, &code)) {
                exit_code = static_cast<int>(code);
            }
#else
            int status = 0;
            pid_t target_pid = -1;
            {
                std::lock_guard lock(raw->platform_->proc_mutex);
                target_pid = raw->platform_->pid;
            }
            while (target_pid > 0 && ::waitpid(target_pid, &status, 0) < 0 && errno == EINTR) {
            }
            {
                std::lock_guard lock(raw->platform_->proc_mutex);
                raw->platform_->pid = -1;
            }
            raw->platform_->proc_cv.notify_all();
            if (WIFEXITED(status))
                exit_code = WEXITSTATUS(status);
            else if (WIFSIGNALED(status))
                exit_code = 128 + WTERMSIG(status);
#endif
            finished.store(true);
            if (timer_thread.joinable())
                timer_thread.join();
            out_t.join();
            err_t.join();

            ScriptResult res;
            res.exit_code = exit_code;
            res.timed_out = raw->timed_out_.load();
            res.cancelled = raw->cancelled_.load();
            {
                std::lock_guard lock(raw->buf_mutex_);
                res.standard_output = raw->stdout_buf_;
                res.standard_error = raw->stderr_buf_;
            }
            {
                std::lock_guard lock(raw->done_mutex_);
                raw->result_ = std::move(res);
                raw->done_.store(true);
            }
            raw->done_cv_.notify_all();
        });

    return script;
}

} // namespace vivarium::internal
