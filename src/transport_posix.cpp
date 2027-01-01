/**
 * @file transport_posix.cpp
 * @brief POSIX AF_UNIX ドメインソケット（0700 管理サブツリー・lstat symlink/FIFO 保護）実装です。
 */
#ifndef _WIN32

#include "internal/sha256.hpp"
#include "internal/transport.hpp"
#include "vivarium/errors.hpp"

#include <atomic>
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <filesystem>
#include <mutex>
#include <poll.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>
#include <utility>
#include <vector>

namespace vivarium::internal {

namespace {

class PosixUnixConnection final : public IpcConnection {
  public:
    explicit PosixUnixConnection(int fd) : fd_(fd), active_ops_(fd >= 0 ? 1 : 0) {}
    ~PosixUnixConnection() override { close(); }

    std::size_t read_some(char* dst, std::size_t max_bytes) override {
        FdLease lease(this);
        if (lease.fd < 0) {
            return 0;
        }
        while (true) {
            const ssize_t n = ::read(lease.fd, dst, max_bytes);
            if (n > 0) {
                return static_cast<std::size_t>(n);
            }
            if (n == 0) {
                return 0;
            }
            if (errno == EINTR) {
                continue;
            }
            return 0;
        }
    }

    bool write_all(const char* src, std::size_t len) override {
        std::lock_guard wlock(write_mutex_);
        FdLease lease(this);
        if (lease.fd < 0) {
            return false;
        }
        std::size_t offset = 0;
        while (offset < len) {
#ifdef MSG_NOSIGNAL
            const ssize_t n = ::send(lease.fd, src + offset, len - offset, MSG_NOSIGNAL);
#else
            const ssize_t n = ::send(lease.fd, src + offset, len - offset, 0);
#endif
            if (n > 0) {
                offset += static_cast<std::size_t>(n);
                continue;
            }
            if (n < 0 && errno == EINTR) {
                continue;
            }
            return false;
        }
        return true;
    }

    void close() noexcept override {
        int fd = -1;
        {
            std::lock_guard lock(io_mutex_);
            if (closed_) {
                return;
            }
            closed_ = true;
            fd = fd_;
        }
        if (fd >= 0) {
            ::shutdown(fd, SHUT_RDWR);
            // 進行中の read/send が終了してから最後の参照保持者が ::close() する。
            release_fd();
        }
    }

  private:
    struct FdLease {
        PosixUnixConnection* self;
        int fd;
        explicit FdLease(PosixUnixConnection* s) noexcept : self(s), fd(s->acquire_fd()) {}
        FdLease(const FdLease&) = delete;
        FdLease& operator=(const FdLease&) = delete;
        ~FdLease() {
            if (fd >= 0) {
                self->release_fd();
            }
        }
    };

    int acquire_fd() noexcept {
        std::lock_guard lock(io_mutex_);
        if (closed_ || fd_ < 0) {
            return -1;
        }
        ++active_ops_;
        return fd_;
    }

    void release_fd() noexcept {
        int to_close = -1;
        {
            std::lock_guard lock(io_mutex_);
            if (active_ops_ > 0) {
                --active_ops_;
                if (active_ops_ == 0) {
                    to_close = std::exchange(fd_, -1);
                }
            }
        }
        if (to_close >= 0) {
            ::close(to_close);
        }
    }

    std::mutex io_mutex_;
    int fd_ = -1;
    std::size_t active_ops_ = 0;
    bool closed_ = false;
    std::mutex write_mutex_;
};

void set_cloexec(int fd) noexcept {
    if (fd < 0) {
        return;
    }
    const int flags = ::fcntl(fd, F_GETFD);
    if (flags >= 0) {
        (void)::fcntl(fd, F_SETFD, flags | FD_CLOEXEC);
    }
}

void prepare_custom_socket_path(const std::string& path) {
    struct stat st{};
    if (::lstat(path.c_str(), &st) != 0) {
        if (errno == ENOENT) {
            return;
        }
        throw VivariumException("ソケットパスの状態確認に失敗しました: " + path);
    }
    if (S_ISLNK(st.st_mode)) {
        throw VivariumException("シンボリックリンク上にはソケットを作成できません: " + path);
    }
    if (!S_ISSOCK(st.st_mode)) {
        // 通常ファイルや FIFO を誤って unlink しないよう lstat で厳密拒否する。
        throw VivariumException("ソケット以外の既存パスは削除できません: " + path);
    }
    if (::unlink(path.c_str()) != 0 && errno != ENOENT) {
        throw VivariumException("古いソケットファイルの削除に失敗しました: " + path);
    }
}

class PosixUnixListener final : public IpcListener {
  public:
    explicit PosixUnixListener(std::string endpoint, bool auto_owned_path)
        : endpoint_(std::move(endpoint)), auto_owned_(auto_owned_path) {
        if (!auto_owned_) {
            prepare_custom_socket_path(endpoint_);
        }
        sockaddr_un addr{};
        if (endpoint_.size() >= sizeof(addr.sun_path)) {
            throw VivariumException("Unix ドメインソケットパスが OS 上限を超えています: " +
                                    endpoint_);
        }
        int sock_type = SOCK_STREAM;
#ifdef SOCK_CLOEXEC
        sock_type |= SOCK_CLOEXEC;
#endif
        fd_ = ::socket(AF_UNIX, sock_type, 0);
        if (fd_ < 0) {
            throw VivariumException("AF_UNIX ソケット作成に失敗しました。");
        }
        set_cloexec(fd_);
        addr.sun_family = AF_UNIX;
        std::memcpy(addr.sun_path, endpoint_.c_str(), endpoint_.size() + 1);
        if (::bind(fd_, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
            const int err = errno;
            ::close(fd_);
            fd_ = -1;
            throw VivariumException("AF_UNIX bind に失敗しました (" + endpoint_ +
                                    "): " + std::strerror(err));
        }
        ::chmod(endpoint_.c_str(), 0600);
        if (::listen(fd_, 64) != 0) {
            ::close(fd_);
            fd_ = -1;
            ::unlink(endpoint_.c_str());
            throw VivariumException("AF_UNIX listen に失敗しました。");
        }
        active_ops_ = 1;
    }

    ~PosixUnixListener() override { close(); }

    const std::string& endpoint() const noexcept override { return endpoint_; }

    std::unique_ptr<IpcConnection> accept() override {
        while (!is_closed()) {
            FdLease lease(this);
            if (lease.fd < 0) {
                return nullptr;
            }
            pollfd pfd{};
            pfd.fd = lease.fd;
            pfd.events = POLLIN;
            const int pr = ::poll(&pfd, 1, 25);
            if (pr < 0) {
                if (errno == EINTR)
                    continue;
                return nullptr;
            }
            if (pr == 0) {
                continue;
            }
#if defined(__linux__) && defined(SOCK_CLOEXEC)
            const int client_fd = ::accept4(lease.fd, nullptr, nullptr, SOCK_CLOEXEC);
#else
            const int client_fd = ::accept(lease.fd, nullptr, nullptr);
#endif
            if (client_fd < 0) {
                if (errno == EINTR)
                    continue;
                return nullptr;
            }
            set_cloexec(client_fd);
#ifdef SO_NOSIGPIPE
            int one = 1;
            ::setsockopt(client_fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
#endif
            return std::make_unique<PosixUnixConnection>(client_fd);
        }
        return nullptr;
    }

    void close() noexcept override {
        int fd = -1;
        {
            std::lock_guard lock(io_mutex_);
            if (closed_) {
                return;
            }
            closed_ = true;
            fd = fd_;
        }
        if (fd >= 0) {
            ::shutdown(fd, SHUT_RDWR);
            ::unlink(endpoint_.c_str());
            release_fd();
        }
    }

  private:
    struct FdLease {
        PosixUnixListener* self;
        int fd;
        explicit FdLease(PosixUnixListener* s) noexcept : self(s), fd(s->acquire_fd()) {}
        FdLease(const FdLease&) = delete;
        FdLease& operator=(const FdLease&) = delete;
        ~FdLease() {
            if (fd >= 0) {
                self->release_fd();
            }
        }
    };

    bool is_closed() const noexcept {
        std::lock_guard lock(io_mutex_);
        return closed_;
    }

    int acquire_fd() noexcept {
        std::lock_guard lock(io_mutex_);
        if (closed_ || fd_ < 0) {
            return -1;
        }
        ++active_ops_;
        return fd_;
    }

    void release_fd() noexcept {
        int to_close = -1;
        {
            std::lock_guard lock(io_mutex_);
            if (active_ops_ > 0) {
                --active_ops_;
                if (active_ops_ == 0) {
                    to_close = std::exchange(fd_, -1);
                }
            }
        }
        if (to_close >= 0) {
            ::close(to_close);
        }
    }

    std::string endpoint_;
    bool auto_owned_ = false;
    mutable std::mutex io_mutex_;
    int fd_ = -1;
    std::size_t active_ops_ = 0;
    bool closed_ = false;
};

} // namespace

void reject_symlink(const std::string& path) {
    struct stat st{};
    if (::lstat(path.c_str(), &st) == 0 && S_ISLNK(st.st_mode)) {
        throw VivariumException("シンボリックリンクは拒否されました: " + path);
    }
}

std::string ensure_private_subtree(const std::string& base_dir,
                                   const std::vector<std::string>& subdirs) {
    // 呼び出し元指定ルート自体は chmod せず、配下の管理サブディレクトリのみ 0700 + 所有者検証する。
    std::string cur = base_dir;
    while (cur.size() > 1 && cur.back() == '/') {
        cur.pop_back();
    }
    if (::mkdir(cur.c_str(), 0755) != 0 && errno != EEXIST) {
        if (errno == ENOENT) {
            std::error_code ec;
            std::filesystem::create_directories(std::filesystem::path(cur), ec);
            struct stat base_st{};
            if (ec || ::stat(cur.c_str(), &base_st) != 0 || !S_ISDIR(base_st.st_mode)) {
                throw VivariumException("ルートディレクトリの作成に失敗しました: " + cur);
            }
        } else {
            throw VivariumException("ルートディレクトリの作成に失敗しました: " + cur);
        }
    }
    for (const auto& seg : subdirs) {
        if (seg.empty() || seg == "." || seg == ".." || seg.find('/') != std::string::npos) {
            throw VivariumException("不正なサブディレクトリ名です: '" + seg + "'");
        }
        cur += "/" + seg;
        reject_symlink(cur);
        if (::mkdir(cur.c_str(), 0700) != 0 && errno != EEXIST) {
            throw VivariumException("管理ディレクトリの作成に失敗しました: " + cur);
        }
        struct stat st{};
        if (::lstat(cur.c_str(), &st) != 0 || S_ISLNK(st.st_mode) || !S_ISDIR(st.st_mode)) {
            throw VivariumException("管理ディレクトリが不正です（symlink 不可）: " + cur);
        }
        if (st.st_uid != ::geteuid()) {
            throw VivariumException("管理ディレクトリの所有 UID が一致しません: " + cur);
        }
        if (::chmod(cur.c_str(), 0700) != 0) {
            throw VivariumException("管理ディレクトリの 0700 権限設定に失敗しました: " + cur);
        }
    }
    return cur;
}

std::unique_ptr<IpcListener> create_ipc_listener(const std::string&,
                                                 const std::string& custom_endpoint,
                                                 const std::string& xdg_runtime_dir_override) {
    if (!custom_endpoint.empty()) {
        return std::make_unique<PosixUnixListener>(custom_endpoint, /*auto_owned_path=*/false);
    }
    std::string base = xdg_runtime_dir_override;
    if (base.empty()) {
        if (const char* xdg = std::getenv("XDG_RUNTIME_DIR"); xdg != nullptr && *xdg != '\0') {
            base = xdg;
        } else {
            // macOS の sun_path 104 バイト制限を回避するため短縮パス /tmp を既定にする。
            base = "/tmp";
        }
    }
    const std::string user_bucket = "v-" + std::to_string(static_cast<unsigned long>(::geteuid()));
    const std::string dir = ensure_private_subtree(base, {user_bucket});
    const std::string path = dir + "/v-" + std::to_string(static_cast<unsigned long>(::getpid())) +
                             "-" + random_hex(4) + ".sock";
    return std::make_unique<PosixUnixListener>(path, /*auto_owned_path=*/true);
}

} // namespace vivarium::internal

#endif // !_WIN32
