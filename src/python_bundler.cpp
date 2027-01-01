/**
 * @file python_bundler.cpp
 * @brief CPython 3.11+ 解決キャッシュ、内蔵 16 エントリマニフェスト、安全展開プロビジョナ実装です。
 */
#include "internal/sha256.hpp"
#include "vivarium/python.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <sstream>
#include <unordered_map>

#ifdef _WIN32
#include <windows.h>
#include <winhttp.h>
#else
#include <fcntl.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

namespace vivarium {

namespace {

std::string path_to_utf8(const std::filesystem::path& p) {
    const std::u8string u8 = p.u8string();
    return std::string(reinterpret_cast<const char*>(u8.data()), u8.size());
}

std::filesystem::path utf8_to_path(std::string_view s) {
    return std::filesystem::path(
        std::u8string_view(reinterpret_cast<const char8_t*>(s.data()), s.size()));
}

#ifdef _WIN32
std::wstring utf8_to_wide(std::string_view s) {
    if (s.empty())
        return {};
    const int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    if (n <= 0)
        return {};
    std::wstring out(static_cast<std::size_t>(n), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), out.data(), n);
    return out;
}

std::string wide_to_utf8(std::wstring_view ws) {
    if (ws.empty())
        return {};
    const int n = WideCharToMultiByte(CP_UTF8, 0, ws.data(), static_cast<int>(ws.size()), nullptr,
                                      0, nullptr, nullptr);
    if (n <= 0)
        return {};
    std::string out(static_cast<std::size_t>(n), '\0');
    WideCharToMultiByte(CP_UTF8, 0, ws.data(), static_cast<int>(ws.size()), out.data(), n, nullptr,
                        nullptr);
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
#endif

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
    return wide_to_utf8(wbuf);
#else
    if (const char* v = std::getenv(name); v != nullptr) {
        return std::string(v);
    }
    return {};
#endif
}

bool parse_major_minor(std::string_view ver, int& major, int& minor) {
    const std::size_t dot = ver.find('.');
    if (dot == std::string_view::npos || dot == 0 || dot + 1 >= ver.size()) {
        return false;
    }
    auto parse_part = [](std::string_view s, int& out) {
        if (s.empty())
            return false;
        int val = 0;
        for (char c : s) {
            if (c < '0' || c > '9')
                break;
            val = val * 10 + (c - '0');
            if (val > 1000)
                return false;
        }
        out = val;
        return std::isdigit(static_cast<unsigned char>(s.front())) != 0;
    };
    return parse_part(ver.substr(0, dot), major) && parse_part(ver.substr(dot + 1), minor);
}

std::string to_lower(std::string_view s) {
    std::string out(s);
    for (char& c : out) {
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    return out;
}

struct ProcessOutput {
    int exit_code = -1;
    std::string stdout_text;
};

ProcessOutput run_process_capture(const std::string& exe, const std::vector<std::string>& args,
                                  std::uint32_t timeout_ms = 300000) {
#ifdef _WIN32
    std::wstring cmd = quote_win_arg(exe);
    for (const auto& a : args) {
        cmd.push_back(L' ');
        cmd += quote_win_arg(a);
    }
    SECURITY_ATTRIBUTES sa{sizeof(SECURITY_ATTRIBUTES), nullptr, TRUE};
    HANDLE r = nullptr, w = nullptr;
    if (!CreatePipe(&r, &w, &sa, 0))
        return {};
    SetHandleInformation(r, HANDLE_FLAG_INHERIT, 0);
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdOutput = w;
    si.hStdError = w;
    PROCESS_INFORMATION pi{};
    if (!CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW, nullptr,
                        nullptr, &si, &pi)) {
        CloseHandle(r);
        CloseHandle(w);
        return {};
    }
    CloseHandle(w);
    std::string out;
    char buf[4096];
    DWORD n = 0;
    while (ReadFile(r, buf, sizeof(buf), &n, nullptr) && n > 0) {
        out.append(buf, n);
    }
    CloseHandle(r);
    const DWORD wait_res = WaitForSingleObject(pi.hProcess, static_cast<DWORD>(timeout_ms));
    DWORD code = 1;
    if (wait_res == WAIT_TIMEOUT) {
        TerminateProcess(pi.hProcess, 1);
    } else {
        GetExitCodeProcess(pi.hProcess, &code);
    }
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return {static_cast<int>(code), std::move(out)};
#else
    (void)timeout_ms;
    // fork() 後にヒープ確保を行わないよう引数配列を事前に構築する。
    std::vector<std::string> storage;
    storage.reserve(args.size() + 1);
    storage.push_back(exe);
    for (const auto& a : args) {
        storage.push_back(a);
    }
    std::vector<char*> argv;
    argv.reserve(storage.size() + 1);
    for (auto& s : storage) {
        argv.push_back(s.data());
    }
    argv.push_back(nullptr);

    int pfd[2]{-1, -1};
    if (::pipe(pfd) != 0)
        return {};
    for (int fd : pfd) {
        const int flags = ::fcntl(fd, F_GETFD);
        if (flags >= 0) {
            (void)::fcntl(fd, F_SETFD, flags | FD_CLOEXEC);
        }
    }
    const pid_t pid = ::fork();
    if (pid < 0) {
        ::close(pfd[0]);
        ::close(pfd[1]);
        return {};
    }
    if (pid == 0) {
        ::dup2(pfd[1], STDOUT_FILENO);
        ::dup2(pfd[1], STDERR_FILENO);
        ::close(pfd[0]);
        ::close(pfd[1]);
        ::execv(exe.c_str(), argv.data());
        ::_exit(127);
    }
    ::close(pfd[1]);
    std::string out;
    char buf[4096];
    ssize_t n = 0;
    while ((n = ::read(pfd[0], buf, sizeof(buf))) > 0) {
        out.append(buf, static_cast<std::size_t>(n));
    }
    ::close(pfd[0]);
    int status = 0;
    while (::waitpid(pid, &status, 0) < 0 && errno == EINTR) {
    }
    const int exit_code = WIFEXITED(status) ? WEXITSTATUS(status) : -1;
    return {exit_code, std::move(out)};
#endif
}

std::string run_capture_stdout(const std::string& exe, const std::vector<std::string>& args) {
    auto res = run_process_capture(exe, args, 10000);
    return res.exit_code == 0 ? std::move(res.stdout_text) : std::string{};
}

bool is_path_within_root(const std::filesystem::path& target, const std::filesystem::path& root) {
    // 文字列前方一致では /tmp/dest と /tmp/dest_outside を誤認するため要素単位で比較する。
    auto r_it = root.begin();
    auto t_it = target.begin();
    for (; r_it != root.end(); ++r_it, ++t_it) {
        if (t_it == target.end() || *t_it != *r_it) {
            return false;
        }
    }
    return true;
}

std::string probe_python_version(const std::string& candidate) {
    const std::filesystem::path cand_fs = utf8_to_path(candidate);
    if (!std::filesystem::exists(cand_fs)) {
        return {};
    }
    static std::mutex cache_mutex;
    static std::unordered_map<std::string, std::string> cache;
    std::error_code ec;
    const auto fsize = std::filesystem::file_size(cand_fs, ec);
    const auto mtime = std::filesystem::last_write_time(cand_fs, ec).time_since_epoch().count();
    const std::string key = candidate + "|" + std::to_string(fsize) + "|" +
                            std::to_string(static_cast<long long>(mtime));
    {
        std::lock_guard lock(cache_mutex);
        if (auto it = cache.find(key); it != cache.end()) {
            return it->second;
        }
    }
    const std::string out = run_capture_stdout(
        candidate,
        {"-c", "import sys; "
               "print(f'{sys.version_info[0]}.{sys.version_info[1]}.{sys.version_info[2]}')"});
    std::string ver;
    for (char c : out) {
        if (c == '\r' || c == '\n' || c == ' ')
            break;
        ver.push_back(c);
    }
    int major = 0, minor = 0;
    if (!parse_major_minor(ver, major, minor) || major < 3 || (major == 3 && minor < 11)) {
        return {};
    }
    {
        std::lock_guard lock(cache_mutex);
        cache[key] = ver;
    }
    return ver;
}

bool is_safe_archive_member_path(std::string_view entry) {
    if (entry.empty())
        return false;
    if (entry.front() == '/' || entry.front() == '\\')
        return false;
    if (entry.size() >= 2 && std::isalpha(static_cast<unsigned char>(entry[0])) &&
        entry[1] == ':') {
        return false;
    }
    std::size_t pos = 0;
    while (pos <= entry.size()) {
        const std::size_t slash = entry.find_first_of("/\\", pos);
        const std::string_view seg =
            entry.substr(pos, slash == std::string_view::npos ? entry.size() - pos : slash - pos);
        if (seg == "..") {
            return false;
        }
        if (slash == std::string_view::npos)
            break;
        pos = slash + 1;
    }
    return true;
}

std::string find_executable_in_path(const std::string& name) {
    const std::string env = get_env_string("PATH");
    if (env.empty())
        return {};
#ifdef _WIN32
    const char sep = ';';
#else
    const char sep = ':';
#endif
    const std::string_view env_sv(env);
    std::size_t pos = 0;
    while (pos <= env_sv.size()) {
        const std::size_t end = env_sv.find(sep, pos);
        const std::string_view dir =
            env_sv.substr(pos, end == std::string_view::npos ? env_sv.size() - pos : end - pos);
        if (!dir.empty()) {
            try {
                const std::filesystem::path cand = utf8_to_path(dir) / utf8_to_path(name);
                std::error_code ec;
                if (std::filesystem::exists(cand, ec) && !std::filesystem::is_directory(cand, ec)) {
                    return path_to_utf8(cand);
                }
            } catch (...) {
            }
        }
        if (end == std::string_view::npos)
            break;
        pos = end + 1;
    }
    return {};
}

std::expected<void, Error> download_https_bounded(const std::string& url,
                                                  const std::string& out_path,
                                                  std::uint64_t max_bytes) {
    if (!url.starts_with("https://")) {
        return std::unexpected(
            Error(ErrorCode::ValidationError, "HTTPS 以外の URL はダウンロードできません: " + url));
    }
    const std::string curl = find_executable_in_path(
#ifdef _WIN32
        "curl.exe"
#else
        "curl"
#endif
    );
    if (curl.empty()) {
        return std::unexpected(
            Error(ErrorCode::InternalError,
                  "HTTPS ダウンロード用 curl が見つかりません。archive_path を指定してください。"));
    }
    const auto dl_res =
        run_process_capture(curl, {"-fsSL", "--proto", "=https", "--tlsv1.2", "--max-filesize",
                                   std::to_string(max_bytes), "-o", out_path, url});
    if (dl_res.exit_code != 0 || !std::filesystem::exists(utf8_to_path(out_path))) {
        std::error_code rm_ec;
        std::filesystem::remove(utf8_to_path(out_path), rm_ec);
        return std::unexpected(Error(ErrorCode::InternalError,
                                     "CPython アーカイブのダウンロードに失敗しました: " + url));
    }
    std::error_code ec;
    const auto sz = std::filesystem::file_size(utf8_to_path(out_path), ec);
    if (ec || sz > max_bytes) {
        std::filesystem::remove(utf8_to_path(out_path), ec);
        return std::unexpected(
            Error(ErrorCode::ValidationError, "ダウンロードサイズが上限を超過しました。"));
    }
    return {};
}

void patch_windows_embed_pth(const std::string& install_dir) {
    // Windows embeddable の ._pth による PYTHONPATH 無視問題を sitecustomize.py
    // ブリッジで解消する。
    namespace fs = std::filesystem;
    std::error_code ec;
    for (const auto& entry : fs::directory_iterator(utf8_to_path(install_dir), ec)) {
        const std::string fname = path_to_utf8(entry.path().filename());
        if (fname.ends_with("._pth")) {
            std::ifstream ifs(entry.path());
            std::string content((std::istreambuf_iterator<char>(ifs)), {});
            if (content.find("import site") == std::string::npos) {
                content += "\nimport site\n";
            } else {
                const std::size_t idx = content.find("#import site");
                if (idx != std::string::npos) {
                    content.replace(idx, 12, "import site");
                }
            }
            std::ofstream ofs(entry.path(), std::ios::binary | std::ios::trunc);
            ofs << content;
        }
    }
    const fs::path site_custom = utf8_to_path(install_dir) / "sitecustomize.py";
    if (!fs::exists(site_custom, ec)) {
        std::ofstream ofs(site_custom, std::ios::binary | std::ios::trunc);
        ofs << "import os, sys\n"
            << "for _p in os.environ.get('PYTHONPATH', '').split(os.pathsep):\n"
            << "    if _p and _p not in sys.path:\n"
            << "        sys.path.insert(0, _p)\n";
    }
}

} // namespace

const std::vector<PythonBundleEntry>& python_bundle_manifest() {
    static const std::vector<PythonBundleEntry> kEntries = {
        // CPython 3.14.11
        {"3.14.11", PythonDistribution::Embed, "win-x64",
         "https://www.python.org/ftp/python/3.14.11/python-3.14.11-embed-amd64.zip",
         "52b9775fe08eb7344068fb2ea161482cd78fdccbbe921603271cd60aaaec5964",
         PythonArchiveFormat::Zip, "python-3.14.11-embed-amd64.zip"},
        {"3.14.11", PythonDistribution::Embed, "win-arm64",
         "https://www.python.org/ftp/python/3.14.11/python-3.14.11-embed-arm64.zip",
         "e3468b4af2bec7dd6390a271f347213b1a18658b0bf33a9d2b73554a2fba536e",
         PythonArchiveFormat::Zip, "python-3.14.11-embed-arm64.zip"},
        {"3.14.11", PythonDistribution::Standalone, "win-x64",
         "https://github.com/astral-sh/python-build-standalone/releases/download/20261215/"
         "cpython-3.14.11%2B20261215-x86_64-pc-windows-msvc-install_only_stripped.tar.gz",
         "2f672c11688b2da2978d8cdad544ae6b8260e015a913f0890b57855da0d7a69d",
         PythonArchiveFormat::TarGz,
         "cpython-3.14.11+20261215-x86_64-pc-windows-msvc-install_only_stripped.tar.gz"},
        {"3.14.11", PythonDistribution::Standalone, "win-arm64",
         "https://github.com/astral-sh/python-build-standalone/releases/download/20261215/"
         "cpython-3.14.11%2B20261215-aarch64-pc-windows-msvc-install_only_stripped.tar.gz",
         "4293429d2be4d04c44dfa43310d4e58a96a4c15e57209285837b92fdf5bc04a6",
         PythonArchiveFormat::TarGz,
         "cpython-3.14.11+20261215-aarch64-pc-windows-msvc-install_only_stripped.tar.gz"},
        {"3.14.11", PythonDistribution::Standalone, "linux-x64",
         "https://github.com/astral-sh/python-build-standalone/releases/download/20261215/"
         "cpython-3.14.11%2B20261215-x86_64-unknown-linux-gnu-install_only_stripped.tar.gz",
         "af8720bd1e0d71d84f3da6cbf0d8ac93fc1bc381e868f173c880a3f134bd0b19",
         PythonArchiveFormat::TarGz,
         "cpython-3.14.11+20261215-x86_64-unknown-linux-gnu-install_only_stripped.tar.gz"},
        {"3.14.11", PythonDistribution::Standalone, "linux-arm64",
         "https://github.com/astral-sh/python-build-standalone/releases/download/20261215/"
         "cpython-3.14.11%2B20261215-aarch64-unknown-linux-gnu-install_only_stripped.tar.gz",
         "0d5e1d3b73331d78d11d2d8653f20fb6efb1ac2fac62845cd7fdd87dc2da2758",
         PythonArchiveFormat::TarGz,
         "cpython-3.14.11+20261215-aarch64-unknown-linux-gnu-install_only_stripped.tar.gz"},
        {"3.14.11", PythonDistribution::Standalone, "osx-x64",
         "https://github.com/astral-sh/python-build-standalone/releases/download/20261215/"
         "cpython-3.14.11%2B20261215-x86_64-apple-darwin-install_only_stripped.tar.gz",
         "9e108fdb39f20ebcd1e618c3ece8d34e9b98731429e5f81729c867e94604b191",
         PythonArchiveFormat::TarGz,
         "cpython-3.14.11+20261215-x86_64-apple-darwin-install_only_stripped.tar.gz"},
        {"3.14.11", PythonDistribution::Standalone, "osx-arm64",
         "https://github.com/astral-sh/python-build-standalone/releases/download/20261215/"
         "cpython-3.14.11%2B20261215-aarch64-apple-darwin-install_only_stripped.tar.gz",
         "31560ea435133f1f81691492e56a84471e618ce242a835eb87e24c79c57c993c",
         PythonArchiveFormat::TarGz,
         "cpython-3.14.11+20261215-aarch64-apple-darwin-install_only_stripped.tar.gz"},
        // CPython 3.15.3
        {"3.15.3", PythonDistribution::Embed, "win-x64",
         "https://www.python.org/ftp/python/3.15.3/python-3.15.3-embed-amd64.zip",
         "7a81e95e5d28752c0a22b3eb6511738ce22749c78d58785bcd41678477b1be50",
         PythonArchiveFormat::Zip, "python-3.15.3-embed-amd64.zip"},
        {"3.15.3", PythonDistribution::Embed, "win-arm64",
         "https://www.python.org/ftp/python/3.15.3/python-3.15.3-embed-arm64.zip",
         "6f31ac98574250e30522ca0e09fce5b1489ac89857b84091c0ec7955afee87d2",
         PythonArchiveFormat::Zip, "python-3.15.3-embed-arm64.zip"},
        {"3.15.3", PythonDistribution::Standalone, "win-x64",
         "https://github.com/astral-sh/python-build-standalone/releases/download/20261215/"
         "cpython-3.15.3%2B20261215-x86_64-pc-windows-msvc-install_only_stripped.tar.gz",
         "54093039080d089b12c3f769ce81cbe7f5b1508de1b228acd9f336d5d41d01ae",
         PythonArchiveFormat::TarGz,
         "cpython-3.15.3+20261215-x86_64-pc-windows-msvc-install_only_stripped.tar.gz"},
        {"3.15.3", PythonDistribution::Standalone, "win-arm64",
         "https://github.com/astral-sh/python-build-standalone/releases/download/20261215/"
         "cpython-3.15.3%2B20261215-aarch64-pc-windows-msvc-install_only_stripped.tar.gz",
         "a42d463c7183f29fcdcacae8ffec343afd54d2479e0e756e60dae9b54e223254",
         PythonArchiveFormat::TarGz,
         "cpython-3.15.3+20261215-aarch64-pc-windows-msvc-install_only_stripped.tar.gz"},
        {"3.15.3", PythonDistribution::Standalone, "linux-x64",
         "https://github.com/astral-sh/python-build-standalone/releases/download/20261215/"
         "cpython-3.15.3%2B20261215-x86_64-unknown-linux-gnu-install_only_stripped.tar.gz",
         "8b24d2ebd7326059c68fabc9101526523421fc54b3a56e89e77b113111677da5",
         PythonArchiveFormat::TarGz,
         "cpython-3.15.3+20261215-x86_64-unknown-linux-gnu-install_only_stripped.tar.gz"},
        {"3.15.3", PythonDistribution::Standalone, "linux-arm64",
         "https://github.com/astral-sh/python-build-standalone/releases/download/20261215/"
         "cpython-3.15.3%2B20261215-aarch64-unknown-linux-gnu-install_only_stripped.tar.gz",
         "f3cc37a6c2bc9e6e7b1dbae6c4b831a9c40721e06030b8421d0dc1669057e46d",
         PythonArchiveFormat::TarGz,
         "cpython-3.15.3+20261215-aarch64-unknown-linux-gnu-install_only_stripped.tar.gz"},
        {"3.15.3", PythonDistribution::Standalone, "osx-x64",
         "https://github.com/astral-sh/python-build-standalone/releases/download/20261215/"
         "cpython-3.15.3%2B20261215-x86_64-apple-darwin-install_only_stripped.tar.gz",
         "db6b7cd50c3ef04829f2d188d1ca78c4c3a5779f3dc9818229d83d08686ad198",
         PythonArchiveFormat::TarGz,
         "cpython-3.15.3+20261215-x86_64-apple-darwin-install_only_stripped.tar.gz"},
        {"3.15.3", PythonDistribution::Standalone, "osx-arm64",
         "https://github.com/astral-sh/python-build-standalone/releases/download/20261215/"
         "cpython-3.15.3%2B20261215-aarch64-apple-darwin-install_only_stripped.tar.gz",
         "84b278fa787bc1df60ca98b94e717170ac663718e63e0babaa5777d152578646",
         PythonArchiveFormat::TarGz,
         "cpython-3.15.3+20261215-aarch64-apple-darwin-install_only_stripped.tar.gz"},
    };
    return kEntries;
}

std::string detect_host_rid() {
#ifdef _WIN32
    const std::string os = "win";
#elif defined(__APPLE__)
    const std::string os = "osx";
#else
    const std::string os = "linux";
#endif
#if defined(_M_ARM64) || defined(__aarch64__)
    const std::string arch = "arm64";
#else
    const std::string arch = "x64";
#endif
    return os + "-" + arch;
}

std::expected<PythonBundleEntry, Error> find_python_bundle_entry(const std::string& version,
                                                                 PythonDistribution distribution,
                                                                 const std::string& rid) {
    std::string norm_ver = version;
    if (norm_ver == "3.14" || norm_ver.empty())
        norm_ver = "3.14.11";
    else if (norm_ver == "3.15")
        norm_ver = "3.15.3";
    const std::string norm_rid = to_lower(rid.empty() ? detect_host_rid() : rid);
    for (const auto& entry : python_bundle_manifest()) {
        if (entry.version == norm_ver && entry.distribution == distribution &&
            entry.rid == norm_rid) {
            return entry;
        }
    }
    return std::unexpected(
        Error(ErrorCode::ValidationError,
              "一致する CPython マニフェストが見つかりません: " + norm_ver + " / " + norm_rid));
}

std::expected<std::string, Error> compute_file_sha256(const std::string& file_path) {
    std::ifstream ifs(utf8_to_path(file_path), std::ios::binary);
    if (!ifs) {
        return std::unexpected(
            Error(ErrorCode::InternalError, "ファイルを開けませんでした: " + file_path));
    }
    internal::Sha256 hasher;
    std::array<char, 65536> buf{};
    while (ifs.read(buf.data(), static_cast<std::streamsize>(buf.size())) || ifs.gcount() > 0) {
        hasher.update(reinterpret_cast<const std::uint8_t*>(buf.data()),
                      static_cast<std::size_t>(ifs.gcount()));
    }
    return hasher.finish_hex();
}

std::expected<PythonResolution, Error> resolve_python(const std::string& explicit_executable,
                                                      const std::string& app_base_dir) {
    if (!explicit_executable.empty()) {
        const std::string ver = probe_python_version(explicit_executable);
        if (ver.empty()) {
            return std::unexpected(
                Error(ErrorCode::ValidationError,
                      "指定された Python 実行ファイルが無効または 3.11 未満です: " +
                          explicit_executable));
        }
        return PythonResolution{explicit_executable, ver, "explicit"};
    }

    namespace fs = std::filesystem;
    const fs::path base = app_base_dir.empty() ? fs::current_path() : utf8_to_path(app_base_dir);
    std::vector<fs::path> bundled_candidates = {
        base / "python" / "python.exe",
        base / "python" / "python" / "python.exe",
        base / "python" / "bin" / "python3",
        base / "python" / "bin" / "python",
        base / "python" / "python" / "bin" / "python3",
        base / "python" / "python" / "bin" / "python",
    };
    for (const auto& cand : bundled_candidates) {
        const std::string cand_utf8 = path_to_utf8(cand);
        const std::string ver = probe_python_version(cand_utf8);
        if (!ver.empty()) {
            return PythonResolution{cand_utf8, ver, "bundle"};
        }
    }

#ifdef _WIN32
    const std::vector<std::string> path_names = {"python.exe", "python3.exe"};
#else
    const std::vector<std::string> path_names = {"python3", "python"};
#endif
    for (const auto& name : path_names) {
        const std::string found = find_executable_in_path(name);
        if (!found.empty()) {
            const std::string ver = probe_python_version(found);
            if (!ver.empty()) {
                return PythonResolution{found, ver, "path"};
            }
        }
    }

    return std::unexpected(
        Error(ErrorCode::InternalError, "Python 3.11 以上の実行環境が見つかりませんでした。"));
}

std::expected<void, Error> extract_archive_safe(const std::string& archive_path,
                                                const std::string& destination_dir,
                                                std::uint64_t max_extracted_bytes) {
    namespace fs = std::filesystem;
    const fs::path arch_fs = utf8_to_path(archive_path);
    const fs::path dest_fs = utf8_to_path(destination_dir);
    if (!fs::exists(arch_fs)) {
        return std::unexpected(
            Error(ErrorCode::ValidationError, "アーカイブが見つかりません: " + archive_path));
    }
    std::string tar_exe;
#ifdef _WIN32
    // Windows の PATH に Git/MSYS の GNU tar が先にあると .zip を読めないため System32 (bsdtar)
    // を優先する。
    wchar_t sys_dir[MAX_PATH] = {};
    const UINT sys_len = GetSystemDirectoryW(sys_dir, MAX_PATH);
    if (sys_len > 0 && sys_len < MAX_PATH) {
        const fs::path bsdtar = fs::path(sys_dir) / L"tar.exe";
        if (fs::exists(bsdtar)) {
            tar_exe = path_to_utf8(bsdtar);
        }
    }
    if (tar_exe.empty()) {
        tar_exe = find_executable_in_path("tar.exe");
    }
#else
    tar_exe = find_executable_in_path("tar");
#endif
    if (tar_exe.empty()) {
        return std::unexpected(
            Error(ErrorCode::InternalError, "展開用 tar バイナリが見つかりません。"));
    }

    // 展開前に全エントリ名を検査し、絶対パス・".." トラバーサルを拒否する。
    const auto listing_res = run_process_capture(tar_exe, {"-tf", archive_path}, 60000);
    if (listing_res.exit_code != 0 || listing_res.stdout_text.empty()) {
        return std::unexpected(Error(ErrorCode::ValidationError,
                                     "アーカイブ内容の検証に失敗しました: " + archive_path));
    }
    std::istringstream iss(listing_res.stdout_text);
    std::string line;
    while (std::getline(iss, line)) {
        while (!line.empty() && (line.back() == '\r' || line.back() == '\n'))
            line.pop_back();
        if (line.empty())
            continue;
        if (!is_safe_archive_member_path(line)) {
            return std::unexpected(
                Error(ErrorCode::ValidationError,
                      "パストラバーサルを含むアーカイブエントリを拒否しました: " + line));
        }
    }

    fs::create_directories(dest_fs);
    const fs::path canon_dest = fs::weakly_canonical(dest_fs);
    const auto extract_res =
        run_process_capture(tar_exe, {"-xf", archive_path, "-C", destination_dir}, 300000);
    if (extract_res.exit_code != 0) {
        std::error_code rm_ec;
        fs::remove_all(dest_fs, rm_ec);
        return std::unexpected(
            Error(ErrorCode::ValidationError,
                  "アーカイブの展開に失敗しました（破損または非対応形式）: " + archive_path));
    }

    // 展開後に symlink 脱出および合計展開サイズ上限を厳密検査する。
    std::uint64_t total_bytes = 0;
    std::error_code ec;
    for (const auto& entry : fs::recursive_directory_iterator(dest_fs, ec)) {
        const auto status = fs::symlink_status(entry.path(), ec);
        if (ec)
            continue;
        if (fs::is_symlink(status)) {
            const fs::path target = fs::read_symlink(entry.path(), ec);
            if (ec || target.is_absolute()) {
                fs::remove_all(dest_fs, ec);
                return std::unexpected(Error(ErrorCode::ValidationError,
                                             "展開先外を指すシンボリックリンクを拒否しました: " +
                                                 path_to_utf8(entry.path().filename())));
            }
            const fs::path lexical = (entry.path().parent_path() / target).lexically_normal();
            const fs::path resolved = fs::weakly_canonical(entry.path().parent_path() / target, ec);
            if (ec || !is_path_within_root(lexical, dest_fs.lexically_normal()) ||
                !is_path_within_root(resolved, canon_dest)) {
                fs::remove_all(dest_fs, ec);
                return std::unexpected(Error(ErrorCode::ValidationError,
                                             "展開先外を指すシンボリックリンクを拒否しました: " +
                                                 path_to_utf8(entry.path().filename())));
            }
            continue;
        }
        if (fs::is_regular_file(status)) {
            total_bytes += fs::file_size(entry.path(), ec);
            if (total_bytes > max_extracted_bytes) {
                fs::remove_all(dest_fs, ec);
                return std::unexpected(
                    Error(ErrorCode::ValidationError, "展開後サイズが上限を超過しました。"));
            }
        }
    }
    return {};
}

std::expected<std::string, Error> ensure_python_bundle(const PythonBundleOptions& options) {
    if (options.output_directory.empty()) {
        return std::unexpected(
            Error(ErrorCode::ValidationError, "output_directory を指定してください。"));
    }
    const std::string rid = options.rid.empty() ? detect_host_rid() : to_lower(options.rid);
    const bool is_win = rid.starts_with("win-");
    PythonDistribution dist =
        (to_lower(options.distribution) == "embed" || (options.distribution.empty() && is_win))
            ? PythonDistribution::Embed
            : PythonDistribution::Standalone;

    std::string archive_path = options.archive_path;
    std::string expected_sha = to_lower(options.expected_sha256);
    std::string temp_download;

    if (archive_path.empty()) {
        std::string url = options.archive_url;
        if (url.empty()) {
            auto entry = find_python_bundle_entry(options.version, dist, rid);
            if (!entry.has_value()) {
                return std::unexpected(entry.error());
            }
            url = entry->url;
            if (expected_sha.empty()) {
                expected_sha = entry->sha256;
            }
        }
        temp_download = path_to_utf8(std::filesystem::temp_directory_path() /
                                     ("vivarium_py_" + internal::random_hex(6) + ".archive"));
        if (options.on_progress)
            options.on_progress("Downloading " + url);
        auto dl = download_https_bounded(url, temp_download, options.max_download_bytes);
        if (!dl.has_value()) {
            return std::unexpected(dl.error());
        }
        archive_path = temp_download;
    }

    if (!expected_sha.empty()) {
        auto actual = compute_file_sha256(archive_path);
        if (!actual.has_value()) {
            if (!temp_download.empty())
                std::filesystem::remove(utf8_to_path(temp_download));
            return std::unexpected(actual.error());
        }
        if (*actual != expected_sha) {
            if (!temp_download.empty())
                std::filesystem::remove(utf8_to_path(temp_download));
            return std::unexpected(
                Error(ErrorCode::ValidationError, "SHA-256 ダイジェストが一致しません: expected=" +
                                                      expected_sha + " actual=" + *actual));
        }
    }

    const std::filesystem::path out_dir_fs = utf8_to_path(options.output_directory);
    const std::filesystem::path staging =
        utf8_to_path(options.output_directory + ".staging-" + internal::random_hex(4));
    auto ex =
        extract_archive_safe(archive_path, path_to_utf8(staging), options.max_extracted_bytes);
    if (!temp_download.empty()) {
        std::error_code ec;
        std::filesystem::remove(utf8_to_path(temp_download), ec);
    }
    if (!ex.has_value()) {
        return std::unexpected(ex.error());
    }

    auto flatten_single_root = [](const std::filesystem::path& staging_dir) {
        namespace fs = std::filesystem;
        std::error_code fec;
        std::vector<fs::directory_entry> entries;
        for (const auto& e : fs::directory_iterator(staging_dir, fec)) {
            entries.push_back(e);
            if (entries.size() > 1) {
                return;
            }
        }
        if (fec || entries.size() != 1) {
            return;
        }
        const auto st = fs::symlink_status(entries[0].path(), fec);
        if (fec || fs::is_symlink(st) || !fs::is_directory(st)) {
            return;
        }
        const std::string leaf = to_lower(path_to_utf8(entries[0].path().filename()));
        if (leaf == "bin" || leaf == "scripts" || leaf == "lib" || leaf == "dlls" ||
            leaf == "include") {
            return;
        }
        const fs::path unwrap =
            utf8_to_path(path_to_utf8(staging_dir) + "-unwrap-" + internal::random_hex(3));
        fs::rename(entries[0].path(), unwrap, fec);
        if (fec) {
            return;
        }
        fs::remove_all(staging_dir, fec);
        fs::rename(unwrap, staging_dir, fec);
    };
    // python-build-standalone 等の単一ルートディレクトリ（python/）を展開直下へ引き上げる。
    flatten_single_root(staging);

    std::error_code ec;
    if (std::filesystem::exists(out_dir_fs, ec)) {
        std::filesystem::remove_all(out_dir_fs, ec);
    }
    std::filesystem::rename(staging, out_dir_fs, ec);
    if (ec) {
        return std::unexpected(
            Error(ErrorCode::InternalError, "ステージングディレクトリ配置に失敗しました。"));
    }

    const std::vector<std::filesystem::path> exe_candidates =
        is_win ? std::vector<std::filesystem::path>{out_dir_fs / "python.exe",
                                                    out_dir_fs / "python" / "python.exe"}
               : std::vector<std::filesystem::path>{out_dir_fs / "bin" / "python3",
                                                    out_dir_fs / "bin" / "python",
                                                    out_dir_fs / "python" / "bin" / "python3",
                                                    out_dir_fs / "python" / "bin" / "python"};
    std::filesystem::path found_exe;
    for (const auto& cand : exe_candidates) {
        if (std::filesystem::exists(cand, ec)) {
            found_exe = cand;
            break;
        }
    }

    if (is_win && dist == PythonDistribution::Embed && options.patch_windows_pth) {
        patch_windows_embed_pth(options.output_directory);
        if (!found_exe.empty() && found_exe.parent_path() != out_dir_fs) {
            patch_windows_embed_pth(path_to_utf8(found_exe.parent_path()));
        }
    }

    if (!found_exe.empty()) {
        return path_to_utf8(found_exe);
    }
    return std::unexpected(Error(ErrorCode::InternalError,
                                 "展開後のディレクトリ内に Python 実行ファイルが見つかりません: " +
                                     options.output_directory));
}

} // namespace vivarium
