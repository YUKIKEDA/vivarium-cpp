/**
 * @file wire_codec.hpp
 * @brief LSP `Content-Length` フレーミングおよび JSON-RPC 2.0 解析・構築の内部宣言です。
 */
#pragma once

#include "vivarium/errors.hpp"
#include "vivarium/export.hpp"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <nlohmann/json.hpp>
#include <optional>
#include <string>
#include <string_view>

namespace vivarium::internal {

/// @brief LSP ヘッダーの最大許容バイト数（16 KiB）。
inline constexpr std::size_t kMaxHeaderBytes = 16ULL * 1024ULL;

/**
 * @brief 解析済み JSON-RPC 2.0 セッションフレーム情報です。
 */
struct ParsedSessionFrame {
    /// @brief RPC メソッド名。
    std::string method;
    /// @brief 生 JSON `id` トークン（通知時は `std::nullopt`）。
    std::optional<nlohmann::json> wire_id;
    /// @brief 実行中重複判定用キー文字列。
    std::string wire_id_key;
    /// @brief `params` JSON 値（省略時は空オブジェクト）。
    nlohmann::json params = nlohmann::json::object();
    /// @brief 対話型トランザクション ID（指定時）。
    std::optional<std::uint64_t> tx_id;
};

/**
 * @brief `Content-Length` ヘッダー付き LSP フレームをエンコードします。
 * @param body UTF-8 JSON 本文。
 * @return 送信可能なフレーミング済みバイト文字列。
 */
[[nodiscard]] VIVARIUM_API std::string encode_lsp_frame(std::string_view body);

/**
 * @brief ストリーム読み取りコールバックから 1 フレームの JSON 本文を読み出します。
 * @param read_some 最大指定バイト数を読み込む関数（EOF 時 0 を返す）。
 * @param buffer 呼び出し間で保持する受信バッファ。
 * @param max_frame_bytes 最大許容ペイロードバイト数。
 * @param out_body 成功時に格納される JSON 本文。
 * @param out_error 失敗時のエラー理由。
 * @return フレーム取得時 `true`、正常 EOF 時 `false`（`out_error` 空）、エラー時
 * `false`（`out_error` 非空）。
 */
VIVARIUM_API bool read_lsp_frame(const std::function<std::size_t(char*, std::size_t)>& read_some,
                                 std::string& buffer, std::size_t max_frame_bytes,
                                 std::string& out_body, std::string& out_error);

/**
 * @brief 認証済み JSON-RPC 2.0 フレームをキー順序非依存で厳密検証・解析します。
 * @param frame UTF-8 JSON 本文。
 * @param out_parsed 成功時の解析結果。
 * @param out_error_code 失敗時の JSON-RPC エラーコード（構文不正時は @ref ErrorCode::ParseError
 * ）。
 * @param out_error_id 失敗時にエラー応答へ付与する救出済み `id`。
 * @param out_error_msg 失敗時のメッセージ。
 * @return 有効なフレームなら `true`。
 */
VIVARIUM_API bool try_parse_session_frame(std::string_view frame, ParsedSessionFrame& out_parsed,
                                          ErrorCode& out_error_code, nlohmann::json& out_error_id,
                                          std::string& out_error_msg);

/**
 * @brief 不正 JSON 文字列からルート直下の `"id"` トークンのみを救出します。
 * @param raw 不正 JSON 本文。
 * @return 救出された JSON `id`（失敗時は `null`）。
 */
[[nodiscard]] VIVARIUM_API nlohmann::json try_extract_raw_json_id(std::string_view raw);

/**
 * @brief JSON-RPC 成功応答フレームを構築します。
 * @param wire_id 応答 ID。
 * @param result 結果 JSON。
 * @return LSP フレーム済み文字列。
 */
[[nodiscard]] std::string build_ok_response(const nlohmann::json& wire_id,
                                            const nlohmann::json& result);

/**
 * @brief JSON-RPC エラー応答フレームを構築します。
 * @param wire_id 応答 ID。
 * @param code エラーコード。
 * @param message メッセージ。
 * @param data 任意の構造化詳細。
 * @return LSP フレーム済み文字列。
 */
[[nodiscard]] std::string build_error_response(const nlohmann::json& wire_id, ErrorCode code,
                                               std::string_view message,
                                               const nlohmann::json& data = nullptr);

/**
 * @brief イベントブロードキャスト通知フレームを構築します。
 * @param topic トピック名。
 * @param payload ペイロード JSON。
 * @return LSP フレーム済み文字列。
 */
[[nodiscard]] std::string build_event_notification(std::string_view topic,
                                                   const nlohmann::json& payload);

/**
 * @brief `$/progress` 進捗通知フレームを構築します。
 * @param wire_id 対象リクエスト ID。
 * @param progress 進捗率（`0.0..1.0` へクランプ）。
 * @param message 任意メッセージ。
 * @return LSP フレーム済み文字列。
 */
[[nodiscard]] std::string build_progress_notification(const nlohmann::json& wire_id,
                                                      double progress, const std::string& message);

} // namespace vivarium::internal
