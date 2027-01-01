/**
 * @file test_schema_and_wire.cpp
 * @brief C++23 concepts ホワイトリスト・Base64・SHA-256・wire_codec・アーカイブ安全性テストです。
 */
#include "internal/session_discovery.hpp"
#include "internal/sha256.hpp"
#include "internal/wire_codec.hpp"
#include "vivarium/vivarium.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <gtest/gtest.h>
#include <limits>
#include <set>
#include <string>
#include <vector>

namespace {

struct UnregisteredType {
    int x = 0;
};

static_assert(vivarium::Serializable<bool>);
static_assert(vivarium::Serializable<int>);
static_assert(vivarium::Serializable<double>);
static_assert(vivarium::Serializable<std::string>);
static_assert(vivarium::Serializable<vivarium::Bytes>);
static_assert(vivarium::Serializable<std::vector<std::optional<int>>>);
static_assert(!vivarium::Serializable<char>);
static_assert(!vivarium::Serializable<void*>);
static_assert(!vivarium::Serializable<std::set<int>>);
static_assert(!vivarium::Serializable<UnregisteredType>);

} // namespace

TEST(SchemaAndWireTest, Base64StrictRoundTripAndRejectsInvalidInput) {
    const std::vector<std::uint8_t> raw = {0x00, 0x01, 0x02, 0xff, 0x7f, 0x42};
    const std::string enc = vivarium::base64_encode(raw);
    EXPECT_EQ(vivarium::base64_decode_strict(enc), raw);
    EXPECT_TRUE(vivarium::base64_decode_strict("").empty());

    EXPECT_THROW((void)vivarium::base64_decode_strict("abc"), vivarium::RpcException);
    EXPECT_THROW((void)vivarium::base64_decode_strict("AB==\n"), vivarium::RpcException);
    EXPECT_THROW((void)vivarium::base64_decode_strict("ab=c"), vivarium::RpcException);
    // 非正規パディングビット（余剰ビットが非 0）を拒否する。
    EXPECT_THROW((void)vivarium::base64_decode_strict("AB=="), vivarium::RpcException);
}

TEST(SchemaAndWireTest, NonFiniteFloatsRejectedInJsonAndDefaults) {
    EXPECT_THROW((void)vivarium::to_json_value(std::numeric_limits<double>::quiet_NaN()),
                 vivarium::RpcException);
    EXPECT_THROW((void)vivarium::to_json_value(std::numeric_limits<float>::infinity()),
                 vivarium::RpcException);

    vivarium::Contract contract("float_guard");
    EXPECT_THROW(
        contract.query(
            "m.nan", [](double x) { return x; },
            vivarium::Arg<double>("x", std::numeric_limits<double>::quiet_NaN(), "非有限値。")),
        vivarium::RpcException);
}

TEST(SchemaAndWireTest, WireCodecKeyOrderIndependentIdRescueAndMethodValidation) {
    vivarium::internal::ParsedSessionFrame parsed;
    nlohmann::json err_id;
    std::string err_msg;

    // 正常フレーム
    EXPECT_TRUE(vivarium::internal::try_parse_session_frame(
        R"({"jsonrpc":"2.0","id":42,"txId":7,"method":"a.b","params":{"k":1}})", parsed, err_id,
        err_msg));
    EXPECT_EQ(parsed.method, "a.b");
    ASSERT_TRUE(parsed.tx_id.has_value());
    EXPECT_EQ(*parsed.tx_id, 7u);

    // txId 不正が id より先でも id: 42 を救出する。
    EXPECT_FALSE(vivarium::internal::try_parse_session_frame(
        R"({"jsonrpc":"2.0","txId":-1,"id":42,"method":"note.list"})", parsed, err_id, err_msg));
    EXPECT_EQ(err_id, 42);

    // 非文字列・空・欠落 method と不正 jsonrpc を -32600 相当で拒否しつつ id を返す。
    EXPECT_FALSE(vivarium::internal::try_parse_session_frame(
        R"({"jsonrpc":"2.0","method":12345,"id":99})", parsed, err_id, err_msg));
    EXPECT_EQ(err_id, 99);

    EXPECT_FALSE(vivarium::internal::try_parse_session_frame(
        R"({"jsonrpc":"2.0","id":100,"method":true})", parsed, err_id, err_msg));
    EXPECT_EQ(err_id, 100);

    EXPECT_FALSE(vivarium::internal::try_parse_session_frame(
        R"({"jsonrpc":"2.0","id":7,"params":{}})", parsed, err_id, err_msg));
    EXPECT_EQ(err_id, 7);

    EXPECT_FALSE(vivarium::internal::try_parse_session_frame(
        R"({"jsonrpc":"1.0","id":8,"method":"a.b"})", parsed, err_id, err_msg));
    EXPECT_EQ(err_id, 8);

    // 不正 JSON（NaN 等）でもルート直下 id のみを救出する。
    EXPECT_EQ(vivarium::internal::try_extract_raw_json_id(
                  R"({"jsonrpc":"2.0","params":{"id":999,"bad":NaN},"id":"req-7"})"),
              "req-7");
    EXPECT_TRUE(vivarium::internal::try_extract_raw_json_id(
                    R"({"jsonrpc":"2.0","params":{"id":999,"bad":NaN}})")
                    .is_null());
}

TEST(SchemaAndWireTest, LspFrameRejectsDuplicateContentLength) {
    const std::string raw = "Content-Length: 2\r\nContent-Length: 2\r\n\r\n{}";
    std::size_t off = 0;
    auto reader = [&](char* dst, std::size_t max_b) -> std::size_t {
        if (off >= raw.size())
            return 0;
        const std::size_t n = std::min(max_b, raw.size() - off);
        std::memcpy(dst, raw.data() + off, n);
        off += n;
        return n;
    };
    std::string buf, body, err;
    EXPECT_FALSE(vivarium::internal::read_lsp_frame(reader, buf, 4096, body, err));
    EXPECT_FALSE(err.empty());
}

TEST(SchemaAndWireTest, Sha256MatchesFips180VectorAndConstantTimeEquals) {
    vivarium::internal::Sha256 sha;
    const std::string msg = "abc";
    sha.update(reinterpret_cast<const std::uint8_t*>(msg.data()), msg.size());
    EXPECT_EQ(sha.finish_hex(), "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
    EXPECT_TRUE(vivarium::internal::constant_time_equals("secret-1", "secret-1"));
    EXPECT_FALSE(vivarium::internal::constant_time_equals("secret-1", "secret-2"));
    EXPECT_FALSE(vivarium::internal::constant_time_equals("short", "longer-token"));
}

TEST(SchemaAndWireTest, SanitizeSegmentNeutralizesTraversalAndManifestHas16Entries) {
    EXPECT_EQ(vivarium::internal::sanitize_segment("."), "_");
    EXPECT_EQ(vivarium::internal::sanitize_segment(".."), "__");
    EXPECT_EQ(vivarium::internal::sanitize_segment("my/app.1"), "my_app.1");
    EXPECT_EQ(vivarium::python_bundle_manifest().size(), 16u);
}
