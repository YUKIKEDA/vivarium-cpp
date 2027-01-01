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
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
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
    vivarium::ErrorCode err_code = vivarium::ErrorCode::InvalidRequest;
    nlohmann::json err_id;
    std::string err_msg;

    // 正常フレーム
    EXPECT_TRUE(vivarium::internal::try_parse_session_frame(
        R"({"jsonrpc":"2.0","id":42,"txId":7,"method":"a.b","params":{"k":1}})", parsed, err_code,
        err_id, err_msg));
    EXPECT_EQ(parsed.method, "a.b");
    ASSERT_TRUE(parsed.tx_id.has_value());
    EXPECT_EQ(*parsed.tx_id, 7u);

    // 不正 JSON は -32700 ParseError を返しつつルート直下 id を救出する。
    EXPECT_FALSE(vivarium::internal::try_parse_session_frame(
        R"({"jsonrpc":"2.0","id":"parse-1","method":"a.b","params":{"x":NaN}})", parsed, err_code,
        err_id, err_msg));
    EXPECT_EQ(err_code, vivarium::ErrorCode::ParseError);
    EXPECT_EQ(err_id, "parse-1");

    // txId 不正が id より先でも id: 42 を救出し -32600 InvalidRequest を返す。
    EXPECT_FALSE(vivarium::internal::try_parse_session_frame(
        R"({"jsonrpc":"2.0","txId":-1,"id":42,"method":"note.list"})", parsed, err_code, err_id,
        err_msg));
    EXPECT_EQ(err_code, vivarium::ErrorCode::InvalidRequest);
    EXPECT_EQ(err_id, 42);

    // 非文字列・空・欠落 method と不正 jsonrpc を -32600 相当で拒否しつつ id を返す。
    EXPECT_FALSE(vivarium::internal::try_parse_session_frame(
        R"({"jsonrpc":"2.0","method":12345,"id":99})", parsed, err_code, err_id, err_msg));
    EXPECT_EQ(err_code, vivarium::ErrorCode::InvalidRequest);
    EXPECT_EQ(err_id, 99);

    EXPECT_FALSE(vivarium::internal::try_parse_session_frame(
        R"({"jsonrpc":"2.0","id":100,"method":true})", parsed, err_code, err_id, err_msg));
    EXPECT_EQ(err_code, vivarium::ErrorCode::InvalidRequest);
    EXPECT_EQ(err_id, 100);

    EXPECT_FALSE(vivarium::internal::try_parse_session_frame(
        R"({"jsonrpc":"2.0","id":7,"params":{}})", parsed, err_code, err_id, err_msg));
    EXPECT_EQ(err_code, vivarium::ErrorCode::InvalidRequest);
    EXPECT_EQ(err_id, 7);

    EXPECT_FALSE(vivarium::internal::try_parse_session_frame(
        R"({"jsonrpc":"1.0","id":8,"method":"a.b"})", parsed, err_code, err_id, err_msg));
    EXPECT_EQ(err_code, vivarium::ErrorCode::InvalidRequest);
    EXPECT_EQ(err_id, 8);

    // 不正 JSON（NaN 等）でもルート直下 id のみを救出する。
    EXPECT_EQ(vivarium::internal::try_extract_raw_json_id(
                  R"({"jsonrpc":"2.0","params":{"id":999,"bad":NaN},"id":"req-7"})"),
              "req-7");
    EXPECT_TRUE(vivarium::internal::try_extract_raw_json_id(
                    R"({"jsonrpc":"2.0","params":{"id":999,"bad":NaN}})")
                    .is_null());

    // jsonrpc 欠落は -32600 InvalidRequest で拒否する。
    EXPECT_FALSE(vivarium::internal::try_parse_session_frame(R"({"id":11,"method":"a.b"})", parsed,
                                                             err_code, err_id, err_msg));
    EXPECT_EQ(err_code, vivarium::ErrorCode::InvalidRequest);
    EXPECT_EQ(err_id, 11);

    // 明示的 "id": null は通知ではなくリクエスト扱い、id 省略時のみ通知扱い。
    EXPECT_TRUE(vivarium::internal::try_parse_session_frame(
        R"({"jsonrpc":"2.0","id":null,"method":"a.b"})", parsed, err_code, err_id, err_msg));
    ASSERT_TRUE(parsed.wire_id.has_value());
    EXPECT_TRUE(parsed.wire_id->is_null());
    EXPECT_EQ(parsed.wire_id_key, "null");

    EXPECT_TRUE(vivarium::internal::try_parse_session_frame(R"({"jsonrpc":"2.0","method":"a.b"})",
                                                            parsed, err_code, err_id, err_msg));
    EXPECT_FALSE(parsed.wire_id.has_value());

    // float 縮小変換で +Inf になる過大値（1e300）を拒否する。
    EXPECT_THROW((void)vivarium::from_json_value<float>(nlohmann::json(1e300), "val"),
                 vivarium::RpcException);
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

    // 上限超過ヘッダー (>16 KiB) および上限超過フレームを拒否する。
    const std::string huge_hdr =
        "Content-Length: 2\r\nX-Pad: " + std::string(17000, 'a') + "\r\n\r\n{}";
    std::size_t h_off = 0;
    auto h_reader = [&](char* dst, std::size_t max_b) -> std::size_t {
        if (h_off >= huge_hdr.size())
            return 0;
        const std::size_t n = std::min(max_b, huge_hdr.size() - h_off);
        std::memcpy(dst, huge_hdr.data() + h_off, n);
        h_off += n;
        return n;
    };
    EXPECT_FALSE(vivarium::internal::read_lsp_frame(h_reader, buf, 4096, body, err));

    const std::string big_frame = "Content-Length: 5000\r\n\r\n";
    std::size_t b_off = 0;
    auto b_reader = [&](char* dst, std::size_t max_b) -> std::size_t {
        if (b_off >= big_frame.size())
            return 0;
        const std::size_t n = std::min(max_b, big_frame.size() - b_off);
        std::memcpy(dst, big_frame.data() + b_off, n);
        b_off += n;
        return n;
    };
    buf.clear();
    EXPECT_FALSE(vivarium::internal::read_lsp_frame(b_reader, buf, 4096, body, err));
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

TEST(SchemaAndWireTest, ExtractArchiveSafeRejectsSiblingPrefixSymlinkAndCorruptTarGz) {
    namespace fs = std::filesystem;
    const fs::path root = fs::temp_directory_path() / "viv_cpp_archive_sec";
    fs::remove_all(root);
    fs::create_directories(root);

    const fs::path outside_dir = root / "dest_outside";
    fs::create_directories(outside_dir);
    {
        std::ofstream secret(outside_dir / "secret.txt", std::ios::binary | std::ios::trunc);
        secret << "top-secret";
    }

    const fs::path symlink_tar = root / "sibling_escape.tar.gz";
    const fs::path corrupt_tar = root / "corrupt.tar.gz";
    const fs::path gen_script = root / "make_archives.py";
    {
        std::ofstream ofs(gen_script, std::ios::binary | std::ios::trunc);
        ofs << "import io, sys, tarfile\n"
               "sym_path, bad_path = sys.argv[1], sys.argv[2]\n"
               "with tarfile.open(sym_path, 'w:gz') as tf:\n"
               "    ti = tarfile.TarInfo('escape.txt')\n"
               "    ti.type = tarfile.SYMTYPE\n"
               "    ti.linkname = '../dest_outside/secret.txt'\n"
               "    tf.addfile(ti)\n"
               "with tarfile.open(bad_path, 'w:gz') as tf:\n"
               "    data = b'X' * 65536\n"
               "    ti = tarfile.TarInfo('payload.bin')\n"
               "    ti.size = len(data)\n"
               "    tf.addfile(ti, io.BytesIO(data))\n"
               "raw = open(bad_path, 'rb').read()\n"
               "open(bad_path, 'wb').write(raw[:max(16, len(raw) // 2)])\n";
    }
    const std::string py_exe = VIVARIUM_PYTHON_EXE;
    const std::string inner = "\"" + py_exe + "\" \"" + gen_script.string() + "\" \"" +
                              symlink_tar.string() + "\" \"" + corrupt_tar.string() + "\"";
#ifdef _WIN32
    const std::string cmd = "\"" + inner + "\"";
#else
    const std::string cmd = inner;
#endif
    ASSERT_EQ(std::system(cmd.c_str()), 0);

    // 1) dest と前方一致する dest_outside への symlink 脱出を拒否する。
    const fs::path dest = root / "dest";
    const auto sym_res = vivarium::extract_archive_safe(symlink_tar.string(), dest.string());
    EXPECT_FALSE(sym_res.has_value());

    // 2) ヘッダのみ読めて後半が破損している .tar.gz で tar -xf 終了コードを検証する。
    const fs::path bad_dest = root / "bad_dest";
    const auto bad_res = vivarium::extract_archive_safe(corrupt_tar.string(), bad_dest.string());
    EXPECT_FALSE(bad_res.has_value());

    std::error_code ec;
    fs::remove_all(root, ec);
}

TEST(SchemaAndWireTest, SchemaRejectsInvalidWireNamesAndEscapedPythonCollisions) {
    vivarium::Contract bad_wire("bad_wire");
    bad_wire.query("math.a$b", []() { return 1; });
    EXPECT_THROW((void)bad_wire.schema(), vivarium::VivariumException);

    vivarium::Contract slash_wire("slash_wire");
    slash_wire.query("math/add", []() { return 1; });
    EXPECT_THROW((void)slash_wire.schema(), vivarium::VivariumException);

    vivarium::Contract dup_method("dup_method");
    dup_method.query("math.get_item", []() { return 1; });
    dup_method.query("math.getItem", []() { return 2; });
    EXPECT_THROW((void)dup_method.schema(), vivarium::VivariumException);

    vivarium::SchemaIr ir;
    ir.package_name = "field_col";
    vivarium::StructSchema s;
    s.id = "CollidingStruct";
    s.fields.push_back(
        {"from", "f1", {vivarium::TypeKind::Int32, false, {}, {}, {}}, false, {}, ""});
    s.fields.push_back(
        {"from_", "f2", {vivarium::TypeKind::Int32, false, {}, {}, {}}, false, {}, ""});
    EXPECT_THROW(ir.register_struct(s), vivarium::VivariumException);
}

TEST(SchemaAndWireTest, EnsurePythonBundleFlattensStandaloneAndPatchesWindowsPth) {
    namespace fs = std::filesystem;
    const fs::path root = fs::temp_directory_path() / "viv_cpp_bundle_happy";
    std::error_code ec;
    fs::remove_all(root, ec);
    fs::create_directories(root);

    const fs::path tar_path = root / "standalone.tar.gz";
    const fs::path zip_path = root / "embed.zip";
    const fs::path gen_script = root / "make_py_archives.py";
    {
        std::ofstream ofs(gen_script, std::ios::binary | std::ios::trunc);
        ofs << "import io, os, stat, sys, tarfile, zipfile\n"
               "tar_p, zip_p, src_py = sys.argv[1], sys.argv[2], sys.argv[3]\n"
               "py_bytes = open(src_py, 'rb').read()\n"
               "with tarfile.open(tar_p, 'w:gz') as tf:\n"
               "    ti = tarfile.TarInfo('python/bin/python3')\n"
               "    ti.size = len(py_bytes)\n"
               "    ti.mode = 0o755\n"
               "    tf.addfile(ti, io.BytesIO(py_bytes))\n"
               "with zipfile.ZipFile(zip_p, 'w') as zf:\n"
               "    zf.writestr('python.exe', b'stub')\n"
               "    zf.writestr('python314._pth', 'python314.zip\\n.\\n#import site\\n')\n";
    }
    const std::string py_exe = VIVARIUM_PYTHON_EXE;
    const std::string inner = "\"" + py_exe + "\" \"" + gen_script.string() + "\" \"" +
                              tar_path.string() + "\" \"" + zip_path.string() + "\" \"" + py_exe +
                              "\"";
#ifdef _WIN32
    const std::string cmd = "\"" + inner + "\"";
#else
    const std::string cmd = inner;
#endif
    ASSERT_EQ(std::system(cmd.c_str()), 0);

#ifdef _WIN32
    // 1) Windows embeddable .zip 展開 + ._pth パッチ + sitecustomize.py 生成検証
    //    （Linux の GNU tar は .zip 非対応のため Windows のみ実行する。）
    const fs::path win_out = root / "win_bundle";
    vivarium::PythonBundleOptions win_opts;
    win_opts.output_directory = win_out.string();
    win_opts.distribution = "embed";
    win_opts.rid = "win-x64";
    win_opts.archive_path = zip_path.string();
    win_opts.patch_windows_pth = true;
    auto win_res = vivarium::ensure_python_bundle(win_opts);
    ASSERT_TRUE(win_res.has_value()) << win_res.error().message;
    EXPECT_TRUE(fs::exists(win_out / "python.exe"));
    std::ifstream pth_in(win_out / "python314._pth");
    const std::string pth_txt((std::istreambuf_iterator<char>(pth_in)),
                              std::istreambuf_iterator<char>());
    EXPECT_NE(pth_txt.find("\nimport site"), std::string::npos);
    EXPECT_TRUE(fs::exists(win_out / "sitecustomize.py"));
#else
    // 2) POSIX standalone .tar.gz のトップ階層 python/ フラット化 + resolve_python 検証
    const fs::path posix_out = root / "posix_app" / "python";
    vivarium::PythonBundleOptions posix_opts;
    posix_opts.output_directory = posix_out.string();
    posix_opts.distribution = "standalone";
    posix_opts.rid = "linux-x64";
    posix_opts.archive_path = tar_path.string();
    auto posix_res = vivarium::ensure_python_bundle(posix_opts);
    ASSERT_TRUE(posix_res.has_value()) << posix_res.error().message;
    EXPECT_TRUE(fs::exists(posix_out / "bin" / "python3"));
    auto resolved = vivarium::resolve_python("", (root / "posix_app").string());
    EXPECT_TRUE(resolved.has_value());
#endif
    fs::remove_all(root, ec);
}
