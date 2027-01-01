/**
 * @file errors.hpp
 * @brief vivarium-cpp の JSON-RPC 2.0 エラーコードおよび例外階層を定義します。
 */
#pragma once

#include "vivarium/export.hpp"

#include <cstdint>
#include <nlohmann/json.hpp>
#include <stdexcept>
#include <string>
#include <utility>

namespace vivarium {

/**
 * @brief JSON-RPC 2.0 標準および Vivarium 固有のエラーコード一覧です。
 */
enum class ErrorCode : std::int32_t {
    /// @brief JSON 解析エラー（`-32700`）。
    ParseError = -32700,
    /// @brief 不正な JSON-RPC リクエスト（`-32600`）。
    InvalidRequest = -32600,
    /// @brief 未定義の RPC メソッド（`-32601`）。
    MethodNotFound = -32601,
    /// @brief 不正な RPC パラメータ（`-32602`）。
    InvalidParams = -32602,
    /// @brief ホスト内部エラー（`-32603`）。
    InternalError = -32603,
    /// @brief 認証失敗または未認証アクセス（`-32001`）。
    Unauthorized = -32001,
    /// @brief 入力検証エラーまたは型付きドメインエラー（`-32002`）。
    ValidationError = -32002,
    /// @brief 協調キャンセルまたはリクエストタイムアウト（`-32003`）。
    OperationCancelled = -32003,
    /// @brief トランザクション失敗・ロールバック・無効化拒否（`-32004`）。
    TransactionAborted = -32004,
    /// @brief 共有メモリ確保・検証・クォータ違反エラー（`-32005`）。
    SharedMemoryError = -32005,
};

/**
 * @brief `std::expected` 返却で使用する軽量エラー値型です。
 */
struct Error {
    /// @brief エラーコード。
    ErrorCode code = ErrorCode::InternalError;
    /// @brief 人間可読なエラーメッセージ。
    std::string message;
    /// @brief 任意の構造化エラー詳細（JSON）。
    nlohmann::json data;

    /**
     * @brief 指定コード・メッセージ・任意詳細でエラー値を構築します。
     * @param err_code エラーコード。
     * @param err_message エラーメッセージ。
     * @param err_data 任意の JSON 詳細。
     */
    Error(ErrorCode err_code, std::string err_message, nlohmann::json err_data = nullptr)
        : code(err_code), message(std::move(err_message)), data(std::move(err_data)) {}
};

/**
 * @brief vivarium-cpp ランタイム全体の基底例外クラスです。
 */
class VIVARIUM_EXCEPTION_API VivariumException : public std::runtime_error {
  public:
    /**
     * @brief メッセージを指定して例外を構築します。
     * @param message エラーメッセージ。
     */
    explicit VivariumException(const std::string& message) : std::runtime_error(message) {}
};

/**
 * @brief JSON-RPC 2.0 ワイヤエラーを表す例外クラスです。
 */
class VIVARIUM_EXCEPTION_API RpcException : public VivariumException {
  public:
    /**
     * @brief エラーコード・メッセージ・任意の JSON 詳細を指定して例外を構築します。
     * @param code JSON-RPC エラーコード。
     * @param message エラーメッセージ。
     * @param data 任意のエラー詳細 JSON。
     */
    RpcException(ErrorCode code, std::string message, nlohmann::json data = nullptr)
        : VivariumException(message), code_(code), message_(std::move(message)),
          data_(std::move(data)) {}

    /**
     * @brief エラーコードを取得します。
     * @return @ref ErrorCode 値。
     */
    [[nodiscard]] ErrorCode code() const noexcept { return code_; }

    /**
     * @brief 装飾されていない元のエラーメッセージを取得します。
     * @return エラーメッセージ参照。
     */
    [[nodiscard]] const std::string& rpc_message() const noexcept { return message_; }

    /**
     * @brief 構造化エラー詳細 JSON を取得します。
     * @return 詳細 JSON 参照（未設定時は `null`）。
     */
    [[nodiscard]] const nlohmann::json& data() const noexcept { return data_; }

  private:
    /// @brief JSON-RPC エラーコード。
    ErrorCode code_;
    /// @brief 元のエラーメッセージ。
    std::string message_;
    /// @brief 任意の JSON 詳細。
    nlohmann::json data_;
};

/**
 * @brief 型付きドメインエラー詳細を運ぶ例外テンプレートです。
 * @tparam TError シリアライズ可能なドメインエラー型。
 */
template <typename TError> class VIVARIUM_EXCEPTION_API DomainException : public VivariumException {
  public:
    /**
     * @brief 詳細オブジェクトとメッセージを指定して例外を構築します。
     * @param detail ドメインエラー詳細。
     * @param message エラーメッセージ。
     */
    DomainException(TError detail, std::string message)
        : VivariumException(message), detail_(std::move(detail)), message_(std::move(message)) {}

    /**
     * @brief 型付きドメインエラー詳細を取得します。
     * @return 詳細オブジェクトへの const 参照。
     */
    [[nodiscard]] const TError& detail() const noexcept { return detail_; }

    /**
     * @brief 元のエラーメッセージを取得します。
     * @return メッセージ参照。
     */
    [[nodiscard]] const std::string& error_message() const noexcept { return message_; }

  private:
    /// @brief ドメインエラー詳細インスタンス。
    TError detail_;
    /// @brief 元のエラーメッセージ。
    std::string message_;
};

} // namespace vivarium
