/**
 * @file sha256.hpp
 * @brief FIPS 180-4 SHA-256 および暗号学的乱数 hex 生成の内部ユーティリティです。
 */
#pragma once

#include "vivarium/export.hpp"

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

namespace vivarium::internal {

/**
 * @brief インクリメンタル SHA-256 計算器です。
 */
class Sha256 {
  public:
    /// @brief 初期ハッシュ状態で計算器を初期化します。
    VIVARIUM_API Sha256();

    /**
     * @brief 入力バイト列をハッシュへ取り込みます。
     * @param data 入力先頭ポインタ。
     * @param len 入力バイト長。
     */
    VIVARIUM_API void update(const std::uint8_t* data, std::size_t len);

    /**
     * @brief 最終ダイジェストを小文字 64 文字 hex で返します。
     * @return SHA-256 hex 文字列。
     */
    [[nodiscard]] VIVARIUM_API std::string finish_hex();

  private:
    void transform(const std::uint8_t block[64]);

    std::uint32_t state_[8]{};
    std::uint64_t bit_len_ = 0;
    std::uint8_t buffer_[64]{};
    std::size_t buffer_len_ = 0;
};

/**
 * @brief 2 つの文字列を定数時間で比較します（認証トークン照合用）。
 * @param a 文字列 A。
 * @param b 文字列 B。
 * @return 内容が完全一致する場合 `true`。
 */
[[nodiscard]] VIVARIUM_API bool constant_time_equals(std::string_view a,
                                                     std::string_view b) noexcept;

/**
 * @brief 暗号学的に安全な乱数バイト列を小文字 hex 文字列として生成します。
 * @param byte_count 生成バイト数（例: 32 で 256-bit / 64 文字 hex）。
 * @return hex 文字列。
 */
[[nodiscard]] std::string random_hex(std::size_t byte_count);

} // namespace vivarium::internal
