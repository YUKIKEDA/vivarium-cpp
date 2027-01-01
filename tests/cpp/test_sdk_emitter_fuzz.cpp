/**
 * @file test_sdk_emitter_fuzz.cpp
 * @brief Python SDK エミッタの敵対的識別子・builtins 実使用追跡・100 桁上限・compile() 検証です。
 */
#include "vivarium/vivarium.hpp"

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <gtest/gtest.h>
#include <map>
#include <optional>
#include <string>
#include <variant>
#include <vector>

namespace fuzz_types {

struct EmptyMarker {};

struct ShadowStruct {
    std::string int_val;
    int float_val = 0;
    std::string builtins_val;
};

enum class FastMode { FastPath, SafeMode };

struct NestedDefault {
    std::string label;
    std::vector<int> items;
};

struct DefaultConfig {
    FastMode mode = FastMode::FastPath;
    std::vector<std::string> tags;
    std::map<std::string, int> counts;
    NestedDefault nested;
    std::optional<std::vector<int>> opt_nums;
};

struct SharedLeaf {
    int field = 0;
    std::vector<std::string> tags;
};

struct OtherBranch {
    std::string reason;
};

using MixedUnion = std::variant<SharedLeaf, OtherBranch>;

} // namespace fuzz_types

VIVARIUM_REGISTER_EMPTY_STRUCT(fuzz_types::EmptyMarker, "EmptyMarker", "空マーカー構造体。");
VIVARIUM_REGISTER_STRUCT(
    fuzz_types::ShadowStruct, "ShadowStruct", "組み込み型シャドウ検証構造体。",
    VIVARIUM_FIELD(fuzz_types::ShadowStruct, int_val, "int", "int フィールド。"),
    VIVARIUM_FIELD_DEFAULT(fuzz_types::ShadowStruct, float_val, "float", 3, "float フィールド。"),
    VIVARIUM_FIELD(fuzz_types::ShadowStruct, builtins_val, "builtins", "builtins フィールド。"));
VIVARIUM_REGISTER_ENUM(fuzz_types::FastMode, "FastMode", "実行モード。",
                       {fuzz_types::FastMode::FastPath, "FastPath", "fast", "高速経路。"},
                       {fuzz_types::FastMode::SafeMode, "SafeMode", "safe", "安全経路。"});
VIVARIUM_REGISTER_STRUCT(fuzz_types::NestedDefault, "NestedDefault", "入れ子既定値構造体。",
                         VIVARIUM_FIELD_DEFAULT(fuzz_types::NestedDefault, label, "label",
                                                std::string("init"), "ラベル。"),
                         VIVARIUM_FIELD_DEFAULT(fuzz_types::NestedDefault, items, "items",
                                                (std::vector<int>{1, 2}), "数値配列。"));
VIVARIUM_REGISTER_STRUCT(
    fuzz_types::DefaultConfig, "DefaultConfig", "非プリミティブ既定値検証構造体。",
    VIVARIUM_FIELD_DEFAULT(fuzz_types::DefaultConfig, mode, "mode", fuzz_types::FastMode::FastPath,
                           "実行モード。"),
    VIVARIUM_FIELD_DEFAULT(fuzz_types::DefaultConfig, tags, "tags",
                           (std::vector<std::string>{"a", "b"}), "タグ配列。"),
    VIVARIUM_FIELD_DEFAULT(fuzz_types::DefaultConfig, counts, "counts",
                           (std::map<std::string, int>{{"x", 1}}), "カウント辞書。"),
    VIVARIUM_FIELD_DEFAULT(fuzz_types::DefaultConfig, nested, "nested",
                           (fuzz_types::NestedDefault{"base", {3, 4}}), "入れ子設定。"),
    VIVARIUM_FIELD_DEFAULT(fuzz_types::DefaultConfig, opt_nums, "optNums",
                           (std::optional<std::vector<int>>{std::vector<int>{7}}), "任意配列。"));
VIVARIUM_REGISTER_STRUCT(fuzz_types::SharedLeaf, "SharedLeaf", "共用体と単独参照の併用構造体。",
                         VIVARIUM_FIELD_DEFAULT(fuzz_types::SharedLeaf, field, "field", 1,
                                                "field シャドウ確認用。"),
                         VIVARIUM_FIELD_DEFAULT(fuzz_types::SharedLeaf, tags, "tags",
                                                (std::vector<std::string>{"a"}), "タグ一覧。"));
VIVARIUM_REGISTER_STRUCT(fuzz_types::OtherBranch, "OtherBranch", "共用体の他バリアント。",
                         VIVARIUM_FIELD(fuzz_types::OtherBranch, reason, "reason", "理由。"));
VIVARIUM_REGISTER_UNION(fuzz_types::MixedUnion, "MixedUnion", "kind", "併用検証判別共用体。",
                        VIVARIUM_VARIANT("leaf", fuzz_types::SharedLeaf),
                        VIVARIUM_VARIANT("other", fuzz_types::OtherBranch));

namespace {

bool run_python_check(const std::string& sdk_dir, const std::string& pkg_name) {
    const std::string py_exe = VIVARIUM_PYTHON_EXE;
    const std::filesystem::path sdk_path(sdk_dir);
    const std::filesystem::path checker_path = sdk_path / "_check_sdk.py";
    const std::filesystem::path init_path = sdk_path / pkg_name / "__init__.py";
    {
        std::ofstream ofs(checker_path, std::ios::binary | std::ios::trunc);
        ofs << "import ast\n"
               "import pathlib\n"
               "import sys\n"
               "p = pathlib.Path(sys.argv[1])\n"
               "s = p.read_text(encoding='utf-8')\n"
               "t = ast.parse(s, str(p))\n"
               "compile(s, str(p), 'exec')\n"
               "exempt = {'__init__', '__enter__', '__exit__', '__aenter__', '__aexit__'}\n"
               "assert ast.get_docstring(t)\n"
               "for n in ast.walk(t):\n"
               "    if isinstance(n, ast.ClassDef) and not ast.get_docstring(n):\n"
               "        raise AssertionError(n.name)\n"
               "    if isinstance(n, (ast.FunctionDef, ast.AsyncFunctionDef)):\n"
               "        if n.name not in exempt and not ast.get_docstring(n):\n"
               "            raise AssertionError(n.name)\n";
    }
    const std::string inner =
        "\"" + py_exe + "\" \"" + checker_path.string() + "\" \"" + init_path.string() + "\"";
#ifdef _WIN32
    const std::string cmd = "\"" + inner + "\"";
#else
    const std::string cmd = inner;
#endif
    return std::system(cmd.c_str()) == 0;
}

} // namespace

TEST(SdkEmitterFuzzTest, BuiltinsImportOmittedWhenOnlyInDocstringOrDefault) {
    vivarium::Contract contract("prose_only");
    contract.query(
        "op.describe", [](const std::string& prefix) { return prefix; },
        vivarium::Arg<std::string>("prefix", "builtins.str", "builtins.dict と同等のキー。"),
        vivarium::Doc("Python の builtins.dict と同等のキー名を返します。"));

    const std::string py = contract.emit_python_sdk_init();
    EXPECT_EQ(py.find("import builtins"), std::string::npos);

    const auto tmp = std::filesystem::temp_directory_path() / "viv_cpp_sdk_prose";
    std::filesystem::remove_all(tmp);
    contract.export_python_sdk(tmp.string());
    EXPECT_TRUE(run_python_check(tmp.string(), "prose_only"));
    std::filesystem::remove_all(tmp);
}

TEST(SdkEmitterFuzzTest, HostileBuiltinsAndEmptyStructCompileAndQualifyBothClients) {
    vivarium::Contract contract("hostile_sdk");
    contract.query(
        "object", [](const fuzz_types::EmptyMarker& m) { return m; },
        vivarium::Arg<fuzz_types::EmptyMarker>("marker", "空マーカー。"),
        vivarium::Doc("組み込み object 同名トップレベルメソッド。"));
    contract.query(
        "builtins",
        [](const vivarium::Bytes& base64, int cast, const std::string& _viv_raw) {
            return fuzz_types::ShadowStruct{_viv_raw, static_cast<int>(base64.data.size()) + cast,
                                            "ok"};
        },
        vivarium::Arg<vivarium::Bytes>("base64", "バイナリ。"),
        vivarium::Arg<int>("cast", 1, "値。"),
        vivarium::Arg<std::string>("_viv_raw", "x", "内部名衝突引数。"),
        vivarium::Doc("組み込み builtins 同名メソッド。"));
    contract.command(
        "list",
        [](const std::map<std::string, std::vector<int>>& dict) {
            return static_cast<int>(dict.size());
        },
        vivarium::Arg<std::map<std::string, std::vector<int>>>("dict", "ネスト辞書。"),
        vivarium::Doc("組み込み list 同名コマンド。"));

    const std::string py = contract.emit_python_sdk_init();
    EXPECT_NE(py.find("import builtins as _viv_builtins"), std::string::npos);
    EXPECT_NE(py.find("def __exit__(self, *_exc: _viv_builtins.object) -> None:"),
              std::string::npos);
    EXPECT_NE(py.find("async def __aexit__(self, *_exc: _viv_builtins.object) -> None:"),
              std::string::npos);
    EXPECT_NE(py.find("return {}"), std::string::npos);
    EXPECT_NE(py.find("return cls()"), std::string::npos);

    const auto tmp = std::filesystem::temp_directory_path() / "viv_cpp_sdk_hostile";
    std::filesystem::remove_all(tmp);
    contract.export_python_sdk(tmp.string());
    EXPECT_TRUE(run_python_check(tmp.string(), "hostile_sdk"));
    std::filesystem::remove_all(tmp);
}

TEST(SdkEmitterFuzzTest, CollectionStructAndEnumDefaultsImportRoundTripAndIsolateInstances) {
    vivarium::Contract contract("defaults_sdk");
    contract.query(
        "cfg.apply",
        [](const fuzz_types::DefaultConfig& cfg, fuzz_types::FastMode mode,
           const std::vector<std::string>& tags, const std::map<std::string, int>& counts,
           const std::optional<std::vector<int>>& opt_nums,
           const std::optional<std::vector<int>>& opt_none) {
            fuzz_types::DefaultConfig out = cfg;
            out.mode = mode;
            out.tags = tags;
            out.counts = counts;
            out.opt_nums = opt_nums.has_value() ? opt_nums : opt_none;
            return out;
        },
        vivarium::Arg<fuzz_types::DefaultConfig>(
            "cfg",
            fuzz_types::DefaultConfig{
                fuzz_types::FastMode::SafeMode, {"p"}, {{"k", 2}}, {"arg", {9}}, std::nullopt},
            "設定。"),
        vivarium::Arg<fuzz_types::FastMode>("mode", fuzz_types::FastMode::FastPath, "モード。"),
        vivarium::Arg<std::vector<std::string>>("tags", std::vector<std::string>{"t1"}, "タグ。"),
        vivarium::Arg<std::map<std::string, int>>("counts", std::map<std::string, int>{{"c", 5}},
                                                  "辞書。"),
        vivarium::Arg<std::optional<std::vector<int>>>(
            "optNums", std::optional<std::vector<int>>{std::vector<int>{8, 9}}, "任意配列。"),
        vivarium::Arg<std::optional<std::vector<int>>>("optNone", std::nullopt, "空任意配列。"),
        vivarium::Doc("非プリミティブ既定値引数と構造体既定値の検証メソッド。"));

    const std::string py = contract.emit_python_sdk_init();
    EXPECT_NE(py.find("FastMode.FAST_PATH"), std::string::npos);
    EXPECT_EQ(py.find("FastMode.FAST\n"), std::string::npos);
    EXPECT_NE(py.find("default_factory="), std::string::npos);
    EXPECT_NE(py.find("_VIV_UNSET"), std::string::npos);

    const auto tmp = std::filesystem::temp_directory_path() / "viv_cpp_sdk_defaults";
    std::filesystem::remove_all(tmp);
    contract.export_python_sdk(tmp.string());
    ASSERT_TRUE(run_python_check(tmp.string(), "defaults_sdk"));

    const auto probe = tmp / "_probe_defaults.py";
    {
        std::ofstream ofs(probe, std::ios::binary | std::ios::trunc);
        ofs << "import sys\n"
               "sys.path.insert(0, sys.argv[1])\n"
               "import defaults_sdk as sdk\n"
               "assert sdk.FastMode.FAST_PATH.value == 'fast'\n"
               "assert sdk.FastMode.SAFE_MODE.value == 'safe'\n"
               "a = sdk.DefaultConfig()\n"
               "b = sdk.DefaultConfig()\n"
               "assert a.mode is sdk.FastMode.FAST_PATH\n"
               "assert a.tags == ['a', 'b']\n"
               "assert a.counts == {'x': 1}\n"
               "assert a.nested.label == 'base' and a.nested.items == [3, 4]\n"
               "assert a.opt_nums == [7]\n"
               "a.tags.append('mut')\n"
               "a.counts['y'] = 2\n"
               "a.nested.items.append(99)\n"
               "assert b.tags == ['a', 'b']\n"
               "assert b.counts == {'x': 1}\n"
               "assert b.nested.items == [3, 4]\n"
               "rt = sdk.DefaultConfig.from_wire(b.to_wire())\n"
               "assert rt == b\n"
               "print('DEFAULTS_PY_PROBE_OK')\n";
    }
    const std::string py_exe = VIVARIUM_PYTHON_EXE;
    const std::string inner =
        "\"" + py_exe + "\" \"" + probe.string() + "\" \"" + tmp.string() + "\"";
#ifdef _WIN32
    const std::string cmd = "\"" + inner + "\"";
#else
    const std::string cmd = inner;
#endif
    EXPECT_EQ(std::system(cmd.c_str()), 0);
    std::filesystem::remove_all(tmp);
}

TEST(SdkEmitterFuzzTest, StructUsedAsBothUnionVariantAndStandaloneAndShadowedFieldImport) {
    vivarium::Contract contract("dual_use_sdk");
    contract.query(
        "mix.pick",
        [](const fuzz_types::MixedUnion& u) {
            return std::holds_alternative<fuzz_types::SharedLeaf>(u)
                       ? std::get<fuzz_types::SharedLeaf>(u)
                       : fuzz_types::SharedLeaf{2, {"fallback"}};
        },
        vivarium::Arg<fuzz_types::MixedUnion>("u", "判別共用体。"),
        vivarium::Doc("共用体バリアントを単独型でも返すメソッド。"));
    contract.query(
        "mode.get", []() { return fuzz_types::FastMode::FastPath; },
        vivarium::Doc("出力専用 Enum の不要 import 抑止確認。"));

    const std::string py = contract.emit_python_sdk_init();
    EXPECT_NE(py.find("class SharedLeaf:"), std::string::npos);
    EXPECT_NE(py.find("class MixedUnionSharedLeaf:"), std::string::npos);
    EXPECT_NE(py.find("from dataclasses import dataclass\n"
                      "from dataclasses import field as _viv_field\n"),
              std::string::npos);
    EXPECT_EQ(py.find("from dataclasses import dataclass, field as _viv_field"), std::string::npos);
    EXPECT_NE(py.find("from enum import StrEnum\n"), std::string::npos);
    EXPECT_EQ(py.find("from enum import Enum, StrEnum\n"), std::string::npos);

    const auto tmp = std::filesystem::temp_directory_path() / "viv_cpp_sdk_dual_use";
    std::filesystem::remove_all(tmp);
    contract.export_python_sdk(tmp.string());
    ASSERT_TRUE(run_python_check(tmp.string(), "dual_use_sdk"));

    const auto probe = tmp / "_probe_dual_use.py";
    {
        std::ofstream ofs(probe, std::ios::binary | std::ios::trunc);
        ofs << "import sys\n"
               "sys.path.insert(0, sys.argv[1])\n"
               "import dual_use_sdk as sdk\n"
               "leaf = sdk.SharedLeaf()\n"
               "v = sdk.MixedUnionSharedLeaf()\n"
               "assert leaf.field == 1 and leaf.tags == ['a']\n"
               "assert v.field == 1 and v.tags == ['a']\n"
               "assert sdk.SharedLeaf.from_wire(leaf.to_wire()) == leaf\n"
               "assert sdk.MixedUnionSharedLeaf.from_wire(v.to_wire()) == v\n"
               "assert sdk.FastMode.FAST_PATH.value == 'fast'\n"
               "print('DUAL_USE_PY_PROBE_OK')\n";
    }
    const std::string py_exe = VIVARIUM_PYTHON_EXE;
    const std::string inner =
        "\"" + py_exe + "\" \"" + probe.string() + "\" \"" + tmp.string() + "\"";
#ifdef _WIN32
    const std::string cmd = "\"" + inner + "\"";
#else
    const std::string cmd = inner;
#endif
    EXPECT_EQ(std::system(cmd.c_str()), 0);
    std::filesystem::remove_all(tmp);
}
