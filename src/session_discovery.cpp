/**
 * @file session_discovery.cpp
 * @brief 外部アタッチ用セッションディスカバリ JSON のアトミック書き出し実装です。
 */
#include "internal/session_discovery.hpp"

#include "internal/sha256.hpp"
#include "internal/transport.hpp"

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <nlohmann/json.hpp>
#include <sstream>

#ifdef _WIN32
#include <windows.h>
#else
#include <fcntl.h>
#include <unistd.h>
#ifdef __APPLE__
#include <sys/sysctl.h>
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

std::string iso8601_utc_now() {
    const auto now = std::chrono::system_clock::now();
    const auto tt = std::chrono::system_clock::to_time_t(now);
    std::tm utc{};
#ifdef _WIN32
    gmtime_s(&utc, &tt);
#else
    gmtime_r(&tt, &utc);
#endif
    std::ostringstream oss;
    oss << std::put_time(&utc, "%Y-%m-%dT%H:%M:%SZ");
    return oss.str();
}

std::string resolve_discovery_dir(const std::string& base_dir, const std::string& app_folder) {
    const std::string safe_app = sanitize_segment(app_folder);
#ifdef _WIN32
    std::string root = base_dir;
    if (root.empty()) {
        const std::string local = get_env_string("LOCALAPPDATA");
        if (!local.empty()) {
            root = local + "\\Vivarium";
        } else {
            root = path_to_utf8(std::filesystem::temp_directory_path()) + "\\Vivarium";
        }
    }
    return ensure_private_subtree(root, {"sessions", safe_app});
#else
    std::string root = base_dir;
    if (root.empty()) {
        if (const char* xdg = std::getenv("XDG_RUNTIME_DIR"); xdg != nullptr && *xdg != '\0') {
            root = xdg;
        } else if (const char* tmp = std::getenv("TMPDIR"); tmp != nullptr && *tmp != '\0') {
            root = tmp;
        } else {
            root = "/tmp";
        }
    }
    const std::string user_bucket =
        "vivarium-" + std::to_string(static_cast<unsigned long>(::geteuid()));
    return ensure_private_subtree(root, {user_bucket, "sessions", safe_app});
#endif
}

} // namespace

std::string sanitize_segment(std::string_view raw) {
    std::string out;
    out.reserve(raw.size());
    for (unsigned char c : raw) {
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
            c == '-' || c == '_' || c == '.') {
            out.push_back(static_cast<char>(c));
        } else {
            out.push_back('_');
        }
    }
    if (out.empty()) {
        return "_";
    }
    // "." / ".." によるパストラバーサルを完全に無害化する。
    bool all_dots = true;
    for (char c : out) {
        if (c != '.') {
            all_dots = false;
            break;
        }
    }
    if (all_dots) {
        return std::string(out.size(), '_');
    }
    return out;
}

std::uint64_t current_process_start_time() noexcept {
#ifdef _WIN32
    FILETIME create_ft{}, exit_ft{}, kernel_ft{}, user_ft{};
    if (!GetProcessTimes(GetCurrentProcess(), &create_ft, &exit_ft, &kernel_ft, &user_ft)) {
        return 0;
    }
    return (static_cast<std::uint64_t>(create_ft.dwHighDateTime) << 32u) |
           static_cast<std::uint64_t>(create_ft.dwLowDateTime);
#elif defined(__linux__)
    std::ifstream stat_file("/proc/self/stat");
    std::string line;
    if (!std::getline(stat_file, line)) {
        return 0;
    }
    const std::size_t close_paren = line.rfind(')');
    if (close_paren == std::string::npos || close_paren + 2 >= line.size()) {
        return 0;
    }
    std::istringstream iss(line.substr(close_paren + 2));
    std::string tok;
    for (int field = 0; field < 20; ++field) {
        if (!(iss >> tok)) {
            return 0;
        }
    }
    try {
        return std::stoull(tok);
    } catch (...) {
        return 0;
    }
#elif defined(__APPLE__)
    int mib[4] = {CTL_KERN, KERN_PROC, KERN_PROC_PID, ::getpid()};
    struct kinfo_proc kp{};
    std::size_t size = sizeof(kp);
    if (::sysctl(mib, 4, &kp, &size, nullptr, 0) != 0) {
        return 0;
    }
    return static_cast<std::uint64_t>(kp.kp_proc.p_starttime.tv_sec) * 1000000ULL +
           static_cast<std::uint64_t>(kp.kp_proc.p_starttime.tv_usec);
#else
    return 0;
#endif
}

std::string write_session_file(const std::string& base_dir, const std::string& app_folder,
                               const std::string& instance_id, const std::string& package_name,
                               const std::string& endpoint, const std::string& token,
                               const std::string& window_title) {
    const std::string dir = resolve_discovery_dir(base_dir, app_folder);
    const std::string file_name = sanitize_segment(instance_id) + ".json";
#ifdef _WIN32
    const std::string final_path = dir + "\\" + file_name;
    const std::string tmp_path = final_path + ".tmp-" + random_hex(4);
    const std::uint64_t pid = GetCurrentProcessId();
#else
    const std::string final_path = dir + "/" + file_name;
    const std::string tmp_path = final_path + ".tmp-" + random_hex(4);
    const std::uint64_t pid = static_cast<std::uint64_t>(::getpid());
#endif

    nlohmann::json payload = {
        {"instanceId", instance_id},
        {"packageName", package_name},
        {"pid", pid},
        {"processStartTime", current_process_start_time()},
        {"endpoint", endpoint},
        {"token", token},
        {"windowTitle", window_title},
        {"startedAt", iso8601_utc_now()},
    };
    const std::string text = payload.dump(2);

#ifdef _WIN32
    {
        std::ofstream ofs(tmp_path, std::ios::binary | std::ios::trunc);
        ofs.write(text.data(), static_cast<std::streamsize>(text.size()));
    }
    std::filesystem::rename(tmp_path, final_path);
#else
    // POSIX では最初から 0600 で一時ファイルを作成し、トークン露出窓を排除する。
    const int fd = ::open(tmp_path.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW, 0600);
    if (fd < 0) {
        return {};
    }
    std::size_t off = 0;
    while (off < text.size()) {
        const ssize_t n = ::write(fd, text.data() + off, text.size() - off);
        if (n <= 0) {
            ::close(fd);
            ::unlink(tmp_path.c_str());
            return {};
        }
        off += static_cast<std::size_t>(n);
    }
    ::close(fd);
    ::rename(tmp_path.c_str(), final_path.c_str());
#endif
    return final_path;
}

void delete_session_file(const std::string& path) noexcept {
    if (path.empty()) {
        return;
    }
    std::error_code ec;
    std::filesystem::remove(path, ec);
}

} // namespace vivarium::internal
