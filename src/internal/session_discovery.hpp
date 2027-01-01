/**
 * @file session_discovery.hpp
 * @brief 外部 VS Code / Jupyter アタッチ用セッションディスカバリ JSON の読み書き管理です。
 */
#pragma once

#include "vivarium/export.hpp"

#include <cstdint>
#include <string>
#include <string_view>

namespace vivarium::internal {

/**
 * @brief ファイル名・ディレクトリセグメントとして安全な文字列へ無害化します（`.`/`..` 回避）。
 * @param raw 入力文字列。
 * @return サニタイズ済みセグメント。
 */
[[nodiscard]] VIVARIUM_API std::string sanitize_segment(std::string_view raw);

/**
 * @brief 現在のプロセスの起動時刻トークン（PID 再利用検知用）を取得します。
 * @return OS 固有起動時刻整数（取得不可時は 0）。
 */
[[nodiscard]] std::uint64_t current_process_start_time() noexcept;

/**
 * @brief セッションディスカバリ JSON を `0600` 一時ファイル経由でアトミックに書き出します。
 * @param base_dir ルートディレクトリオーバーライド（空時は OS 既定）。
 * @param app_folder アプリフォルダ名。
 * @param instance_id ホスト固有インスタンス ID。
 * @param package_name パッケージ名。
 * @param endpoint エンドポイントパス。
 * @param token 認証トークン。
 * @param window_title ウィンドウタイトル。
 * @return 書き出した JSON ファイル絶対パス。
 */
[[nodiscard]] std::string write_session_file(const std::string& base_dir,
                                             const std::string& app_folder,
                                             const std::string& instance_id,
                                             const std::string& package_name,
                                             const std::string& endpoint, const std::string& token,
                                             const std::string& window_title);

/**
 * @brief セッションディスカバリ JSON ファイルを安全に削除します。
 * @param path 削除対象ファイルパス（空時は何もしない）。
 */
void delete_session_file(const std::string& path) noexcept;

} // namespace vivarium::internal
