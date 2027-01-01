/**
 * @file transport_win32.cpp
 * @brief Windows Named Pipe（現ユーザー SID 限定 DACL・Overlapped
 * I/O・先行生成）トランスポート実装です。
 */
#ifdef _WIN32

#include "internal/sha256.hpp"
#include "internal/transport.hpp"
#include "vivarium/errors.hpp"

#include <atomic>
#include <filesystem>
#include <mutex>
#include <vector>
#include <windows.h>
#include <sddl.h>

namespace vivarium::internal {

namespace {

std::wstring utf8_to_wide(std::string_view s) {
    if (s.empty()) {
        return {};
    }
    const int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    if (n <= 0) {
        return {};
    }
    std::wstring out(static_cast<std::size_t>(n), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), out.data(), n);
    return out;
}

bool build_current_user_security_descriptor(SECURITY_ATTRIBUTES& out_sa,
                                            PSECURITY_DESCRIPTOR& out_sd, std::string& out_sddl) {
    HANDLE token = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token)) {
        return false;
    }
    DWORD size = 0;
    GetTokenInformation(token, TokenUser, nullptr, 0, &size);
    std::vector<BYTE> buf(size);
    if (!GetTokenInformation(token, TokenUser, buf.data(), size, &size)) {
        CloseHandle(token);
        return false;
    }
    CloseHandle(token);

    LPSTR sid_str = nullptr;
    auto* user = reinterpret_cast<TOKEN_USER*>(buf.data());
    if (!ConvertSidToStringSidA(user->User.Sid, &sid_str)) {
        return false;
    }
    // 現ユーザー SID のみにパイプアクセスを許可し、別 OS ユーザーからの接続をカーネル層で遮断する。
    out_sddl = std::string("D:(A;;GA;;;") + sid_str + ")";
    LocalFree(sid_str);

    if (!ConvertStringSecurityDescriptorToSecurityDescriptorA(out_sddl.c_str(), SDDL_REVISION_1,
                                                              &out_sd, nullptr)) {
        return false;
    }
    out_sa.nLength = sizeof(SECURITY_ATTRIBUTES);
    out_sa.lpSecurityDescriptor = out_sd;
    out_sa.bInheritHandle = FALSE;
    return true;
}

class WinPipeConnection final : public IpcConnection {
  public:
    explicit WinPipeConnection(HANDLE pipe) : pipe_(pipe) {
        read_evt_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        write_evt_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    }

    ~WinPipeConnection() override {
        close();
        if (read_evt_ != nullptr)
            CloseHandle(read_evt_);
        if (write_evt_ != nullptr)
            CloseHandle(write_evt_);
    }

    std::size_t read_some(char* dst, std::size_t max_bytes) override {
        if (closed_.load() || pipe_ == INVALID_HANDLE_VALUE) {
            return 0;
        }
        ResetEvent(read_evt_);
        OVERLAPPED ov{};
        ov.hEvent = read_evt_;
        DWORD read_bytes = 0;
        const auto to_read = static_cast<DWORD>(max_bytes > 0x100000 ? 0x100000 : max_bytes);
        BOOL ok = ReadFile(pipe_, dst, to_read, &read_bytes, &ov);
        if (!ok) {
            const DWORD err = GetLastError();
            if (err == ERROR_IO_PENDING) {
                if (!GetOverlappedResult(pipe_, &ov, &read_bytes, TRUE)) {
                    return 0;
                }
            } else {
                return 0;
            }
        }
        return static_cast<std::size_t>(read_bytes);
    }

    bool write_all(const char* src, std::size_t len) override {
        std::lock_guard lock(write_mutex_);
        if (closed_.load() || pipe_ == INVALID_HANDLE_VALUE) {
            return false;
        }
        std::size_t offset = 0;
        while (offset < len) {
            ResetEvent(write_evt_);
            OVERLAPPED ov{};
            ov.hEvent = write_evt_;
            const DWORD chunk =
                static_cast<DWORD>((len - offset) > 0x100000 ? 0x100000 : (len - offset));
            DWORD written = 0;
            BOOL ok = WriteFile(pipe_, src + offset, chunk, &written, &ov);
            if (!ok) {
                const DWORD err = GetLastError();
                if (err == ERROR_IO_PENDING) {
                    if (!GetOverlappedResult(pipe_, &ov, &written, TRUE)) {
                        return false;
                    }
                } else {
                    return false;
                }
            }
            if (written == 0) {
                return false;
            }
            offset += written;
        }
        return true;
    }

    void close() noexcept override {
        if (closed_.exchange(true)) {
            return;
        }
        HANDLE h = pipe_.exchange(INVALID_HANDLE_VALUE);
        if (h != INVALID_HANDLE_VALUE) {
            CancelIoEx(h, nullptr);
            DisconnectNamedPipe(h);
            CloseHandle(h);
        }
    }

  private:
    std::atomic<HANDLE> pipe_{INVALID_HANDLE_VALUE};
    HANDLE read_evt_ = nullptr;
    HANDLE write_evt_ = nullptr;
    std::mutex write_mutex_;
    std::atomic<bool> closed_{false};
};

class WinPipeListener final : public IpcListener {
  public:
    explicit WinPipeListener(std::string endpoint) : endpoint_(std::move(endpoint)) {
        connect_evt_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        if (connect_evt_ == nullptr) {
            throw VivariumException("Named Pipe 接続イベントの作成に失敗しました。");
        }
        // Start() 完了直後の即時接続で ENOENT にならないよう先頭インスタンスを先行生成する。
        pending_pipe_ = create_instance(/*first=*/true);
    }

    ~WinPipeListener() override {
        close();
        if (connect_evt_ != nullptr) {
            CloseHandle(connect_evt_);
        }
    }

    const std::string& endpoint() const noexcept override { return endpoint_; }

    std::unique_ptr<IpcConnection> accept() override {
        HANDLE server = INVALID_HANDLE_VALUE;
        {
            std::lock_guard lock(mutex_);
            if (closed_) {
                return nullptr;
            }
            server = std::exchange(pending_pipe_, INVALID_HANDLE_VALUE);
        }
        if (server == INVALID_HANDLE_VALUE) {
            try {
                server = create_instance(/*first=*/false);
            } catch (...) {
                return nullptr;
            }
        }

        ResetEvent(connect_evt_);
        OVERLAPPED ov{};
        ov.hEvent = connect_evt_;
        BOOL connected = ConnectNamedPipe(server, &ov);
        if (!connected) {
            const DWORD err = GetLastError();
            if (err == ERROR_PIPE_CONNECTED) {
                connected = TRUE;
            } else if (err == ERROR_IO_PENDING) {
                DWORD dummy = 0;
                connected = GetOverlappedResult(server, &ov, &dummy, TRUE);
            }
        }
        if (!connected || closed_.load()) {
            CloseHandle(server);
            return nullptr;
        }

        // 次クライアント受け入れ用のインスタンスを即座に補充しておく。
        {
            std::lock_guard lock(mutex_);
            if (!closed_ && pending_pipe_ == INVALID_HANDLE_VALUE) {
                try {
                    pending_pipe_ = create_instance(/*first=*/false);
                } catch (...) {
                    pending_pipe_ = INVALID_HANDLE_VALUE;
                }
            }
        }
        return std::make_unique<WinPipeConnection>(server);
    }

    void close() noexcept override {
        if (closed_.exchange(true)) {
            return;
        }
        HANDLE p = INVALID_HANDLE_VALUE;
        {
            std::lock_guard lock(mutex_);
            p = std::exchange(pending_pipe_, INVALID_HANDLE_VALUE);
        }
        if (p != INVALID_HANDLE_VALUE) {
            CancelIoEx(p, nullptr);
            CloseHandle(p);
        }
        if (connect_evt_ != nullptr) {
            SetEvent(connect_evt_);
        }
    }

  private:
    HANDLE create_instance(bool first) {
        const std::wstring wpath = utf8_to_wide(endpoint_);
        DWORD open_mode = PIPE_ACCESS_DUPLEX | FILE_FLAG_OVERLAPPED;
        if (first) {
            open_mode |= FILE_FLAG_FIRST_PIPE_INSTANCE;
        }
        SECURITY_ATTRIBUTES sa{};
        PSECURITY_DESCRIPTOR sd = nullptr;
        std::string sddl;
        const bool has_sd = build_current_user_security_descriptor(sa, sd, sddl);
        HANDLE pipe = CreateNamedPipeW(
            wpath.c_str(), open_mode,
            PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS,
            PIPE_UNLIMITED_INSTANCES, 65536, 65536, 0, has_sd ? &sa : nullptr);
        if (sd != nullptr) {
            LocalFree(sd);
        }
        if (pipe == INVALID_HANDLE_VALUE) {
            throw VivariumException("Named Pipe の作成に失敗しました: " + endpoint_);
        }
        return pipe;
    }

    std::string endpoint_;
    HANDLE connect_evt_ = nullptr;
    std::mutex mutex_;
    HANDLE pending_pipe_ = INVALID_HANDLE_VALUE;
    std::atomic<bool> closed_{false};
};

} // namespace

void reject_symlink(const std::string& path) {
    const std::wstring wpath = utf8_to_wide(path);
    const DWORD attrs = GetFileAttributesW(wpath.c_str());
    if (attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_REPARSE_POINT) != 0) {
        throw VivariumException("シンボリックリンク / ジャンクションは拒否されました: " + path);
    }
}

std::string ensure_private_subtree(const std::string& base_dir,
                                   const std::vector<std::string>& subdirs) {
    std::string cur = base_dir;
    while (cur.size() > 2 && (cur.back() == '\\' || cur.back() == '/')) {
        cur.pop_back();
    }
    const std::filesystem::path base_path(
        std::u8string_view(reinterpret_cast<const char8_t*>(cur.data()), cur.size()));
    std::error_code ec;
    std::filesystem::create_directories(base_path, ec);
    if (ec || !std::filesystem::is_directory(base_path, ec)) {
        throw VivariumException("ベースディレクトリの作成に失敗しました: " + cur);
    }
    reject_symlink(cur);
    for (const auto& seg : subdirs) {
        if (seg.empty() || seg == "." || seg == ".." || seg.find('/') != std::string::npos ||
            seg.find('\\') != std::string::npos) {
            throw VivariumException("不正なサブディレクトリ名です: '" + seg + "'");
        }
        cur += "\\" + seg;
        const std::wstring wcur = utf8_to_wide(cur);
        if (!CreateDirectoryW(wcur.c_str(), nullptr) && GetLastError() != ERROR_ALREADY_EXISTS) {
            throw VivariumException("管理ディレクトリの作成に失敗しました: " + cur);
        }
        reject_symlink(cur);
        const DWORD attrs = GetFileAttributesW(wcur.c_str());
        if (attrs == INVALID_FILE_ATTRIBUTES || (attrs & FILE_ATTRIBUTE_DIRECTORY) == 0) {
            throw VivariumException("管理ディレクトリが不正です: " + cur);
        }
    }
    return cur;
}

std::unique_ptr<IpcListener> create_ipc_listener(const std::string& package_name,
                                                 const std::string& custom_endpoint,
                                                 const std::string&) {
    std::string ep = custom_endpoint;
    if (ep.empty()) {
        ep = "\\\\.\\pipe\\vivarium-" + package_name + "-" + std::to_string(GetCurrentProcessId()) +
             "-" + random_hex(8);
    }
    return std::make_unique<WinPipeListener>(std::move(ep));
}

} // namespace vivarium::internal

#endif // _WIN32
