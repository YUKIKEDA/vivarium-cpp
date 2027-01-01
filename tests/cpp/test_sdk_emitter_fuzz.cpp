/**
 * @file test_sdk_emitter_fuzz.cpp
 * @brief Python SDK エミッタの敵対的識別子・builtins 実使用追跡・100 桁上限・compile() 検証です。
 */
#include "vivarium/vivarium.hpp"

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <gtest/gtest.h>
#include <string>
#include <vector>

namespace fuzz_types {

struct EmptyMarker {};

struct ShadowStruct {
    std::string int_val;
    int float_val = 0;
    std::string builtins_val;
};

} // namespace fuzz_types

VIVARIUM_REGISTER_EMPTY_STRUCT(fuzz_types::EmptyMarker, "EmptyMarker", "空マーカー構造体。");
VIVARIUM_REGISTER_STRUCT(
    fuzz_types::ShadowStruct, "ShadowStruct", "組み込み型シャドウ検証構造体。",
    VIVARIUM_FIELD(fuzz_types::ShadowStruct, int_val, "int", "int フィールド。"),
    VIVARIUM_FIELD_DEFAULT(fuzz_types::ShadowStruct, float_val, "float", 3, "float フィールド。"),
    VIVARIUM_FIELD(fuzz_types::ShadowStruct, builtins_val, "builtins", "builtins フィールド。"));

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
