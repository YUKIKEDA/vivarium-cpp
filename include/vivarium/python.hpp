/**
 * @file python.hpp
 * @brief CPython 解決（キャッシュ付き）およびポータブル CPython 自動同梱プロビジョナ API です。
 */
#pragma once

#include "vivarium/errors.hpp"
#include "vivarium/export.hpp"

#include <cstdint>
#include <expected>
#include <functional>
#include <string>
#include <vector>

namespace vivarium {

/**
 * @brief サポートする CPython 配布形態です。
 */
enum class PythonDistribution {
    /// @brief Windows 専用軽量 embeddable 配布。
    Embed,
    /// @brief `pip` 同梱の `python-build-standalone` 配布。
    Standalone,
};

/**
 * @brief サポートするアーカイブ形式です。
 */
enum class PythonArchiveFormat {
    /// @brief ZIP アーカイブ。
    Zip,
    /// @brief gzip 圧縮 tar アーカイブ。
    TarGz,
};

/**
 * @brief 内蔵マニフェストにピン留めされた CPython 配布エントリです。
 */
struct PythonBundleEntry {
    /// @brief 厳密バージョン（例: `"3.14.11"`）。
    std::string version;
    /// @brief 配布形態。
    PythonDistribution distribution = PythonDistribution::Standalone;
    /// @brief ターゲット RID（例: `"win-x64"`, `"linux-x64"`, `"osx-arm64"`）。
    std::string rid;
    /// @brief HTTPS 配布 URL。
    std::string url;
    /// @brief 期待する小文字 hex SHA-256 ダイジェスト。
    std::string sha256;
    /// @brief アーカイブコンテナ形式。
    PythonArchiveFormat format = PythonArchiveFormat::TarGz;
    /// @brief 配布ファイル名。
    std::string file_name;
};

/**
 * @brief 解決された Python 実行環境情報です。
 */
struct PythonResolution {
    /// @brief Python 実行ファイル絶対パス。
    std::string executable_path;
    /// @brief バージョン文字列（例: `"3.14.11"`）。
    std::string version;
    /// @brief 解決元（`"explicit"`, `"bundle"`, `"path"`）。
    std::string source;
};

/**
 * @brief ポータブル CPython バンドル構築オプションです。
 */
struct PythonBundleOptions {
    /// @brief 配置先ディレクトリ（`<output_dir>/python` 等）。
    std::string output_directory;
    /// @brief 希望する CPython バージョン（`"3.14"`, `"3.15"` または厳密値）。
    std::string version = "3.14.11";
    /// @brief 配布形態オーバーライド（空時は要件から自動選択）。
    std::string distribution;
    /// @brief ターゲット RID オーバーライド（空時は実行ホスト RID）。
    std::string rid;
    /// @brief オフライン用ローカルアーカイブパス（指定時はダウンロードせず展開）。
    std::string archive_path;
    /// @brief 任意の HTTPS アーカイブ URL オーバーライド。
    std::string archive_url;
    /// @brief 期待する SHA-256 ダイジェスト（ローカル検証・カスタム URL 用）。
    std::string expected_sha256;
    /// @brief 最大ダウンロードサイズ上限（既定 512 MiB）。
    std::uint64_t max_download_bytes = 512ULL * 1024ULL * 1024ULL;
    /// @brief 展開後合計バイト上限（ZipBomb 防止、既定 2 GiB）。
    std::uint64_t max_extracted_bytes = 2ULL * 1024ULL * 1024ULL * 1024ULL;
    /// @brief Windows embeddable で `PYTHONPATH` ブリッジ（`sitecustomize.py`）を構成するか。
    bool patch_windows_pth = true;
    /// @brief 任意の進捗コールバック（メッセージ文字列）。
    std::function<void(const std::string&)> on_progress;
};

/**
 * @brief 内蔵マニフェスト全 16 エントリ（CPython 3.14.11 / 3.15.3）を取得します。
 * @return エントリ一覧参照。
 */
[[nodiscard]] VIVARIUM_API const std::vector<PythonBundleEntry>& python_bundle_manifest();

/**
 * @brief 現在の実行ホストに対応する RID（`win-x64`, `linux-x64`, `osx-arm64` 等）を返します。
 * @return RID 文字列。
 */
[[nodiscard]] VIVARIUM_API std::string detect_host_rid();

/**
 * @brief 条件に一致する内蔵マニフェストエントリを検索します。
 * @param version バージョン（`"3.14"` / `"3.15"` / 厳密値）。
 * @param distribution 配布形態。
 * @param rid ターゲット RID。
 * @return 一致したエントリ、または @ref vivarium::Error 。
 */
[[nodiscard]] VIVARIUM_API std::expected<PythonBundleEntry, Error>
find_python_bundle_entry(const std::string& version, PythonDistribution distribution,
                         const std::string& rid);

/**
 * @brief 明示パス → 同梱ディレクトリ → `PATH` の順で Python 3.11+
 * を探索・検証します（キャッシュ付き）。
 * @param explicit_executable 任意の明示実行ファイルパス。
 * @param app_base_dir 任意の同梱探索起点ディレクトリ。
 * @return 解決結果 @ref PythonResolution 、または @ref vivarium::Error 。
 */
[[nodiscard]] VIVARIUM_API std::expected<PythonResolution, Error>
resolve_python(const std::string& explicit_executable = {}, const std::string& app_base_dir = {});

/**
 * @brief ポータブル CPython を検証付きで展開（必要時は HTTPS ダウンロード）し、実行パスを返します。
 * @param options バンドル構築オプション。
 * @return 配置済み Python 実行ファイルパス、または @ref vivarium::Error 。
 */
[[nodiscard]] VIVARIUM_API std::expected<std::string, Error>
ensure_python_bundle(const PythonBundleOptions& options);

/**
 * @brief ローカルアーカイブをパストラバーサル・symlink
 * 脱出・展開サイズ上限検査付きで安全展開します。
 * @param archive_path 入力アーカイブファイルパス（ .zip / .tar.gz / .tgz ）。
 * @param destination_dir 展開先ディレクトリ。
 * @param max_extracted_bytes 展開後最大合計バイト数。
 * @return 成功時 empty `expected`、失敗時 @ref vivarium::Error 。
 */
[[nodiscard]] VIVARIUM_API std::expected<void, Error>
extract_archive_safe(const std::string& archive_path, const std::string& destination_dir,
                     std::uint64_t max_extracted_bytes = 2ULL * 1024ULL * 1024ULL * 1024ULL);

/**
 * @brief ファイルの FIPS 180-4 SHA-256 ダイジェストを小文字 64 文字 hex で計算します。
 * @param file_path 対象ファイルパス。
 * @return SHA-256 hex 文字列、または @ref vivarium::Error 。
 */
[[nodiscard]] VIVARIUM_API std::expected<std::string, Error>
compute_file_sha256(const std::string& file_path);

} // namespace vivarium
