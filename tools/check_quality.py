#!/usr/bin/env python3
"""vivarium-cpp の品質ゲート（format・Doxygen・網羅性・compile・Sphinx）を実行します。"""

from __future__ import annotations

import argparse
import json
import os
import re
import shutil
import subprocess
import sys
import tempfile
import xml.etree.ElementTree as ET
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
DOCS_DIR = ROOT / "docs"
REFERENCE_CPP_GLOB = "cpp-*.md"
DOXYGEN_XML_INDEX = DOCS_DIR / "_doxygen" / "xml" / "index.xml"
COMPILE_FENCE_RE = re.compile(r"```cpp\s+compile\r?\n(.*?)\r?\n```", re.DOTALL)


def find_tool(name: str, extra_candidates: list[Path]) -> str | None:
    """PATH または既知のインストール先から実行ファイルを探します。"""
    found = shutil.which(name)
    if found:
        return found
    for cand in extra_candidates:
        if cand.is_file():
            return str(cand)
    return None


def find_doxygen() -> str:
    """Doxygen 実行ファイルのパスを返します。"""
    candidates = [
        Path(r"C:\Program Files\doxygen\bin\doxygen.exe"),
        Path("/usr/bin/doxygen"),
        Path("/opt/homebrew/bin/doxygen"),
    ]
    exe = find_tool("doxygen", candidates)
    if not exe:
        raise SystemExit("ERROR: doxygen が見つかりません。")
    return exe


def find_clang_format() -> str | None:
    """clang-format 実行ファイルのパスを返します。"""
    candidates = [
        Path(
            r"C:\Program Files\Microsoft Visual Studio\18\Community"
            r"\VC\Tools\Llvm\x64\bin\clang-format.exe"
        ),
        Path(
            r"C:\Program Files\Microsoft Visual Studio\2022\Community"
            r"\VC\Tools\Llvm\x64\bin\clang-format.exe"
        ),
        Path("/usr/bin/clang-format"),
        Path("/opt/homebrew/bin/clang-format"),
    ]
    return find_tool("clang-format", candidates)


def find_clang_tidy() -> str | None:
    """Clang-Tidy 実行ファイルのパスを返します。"""
    candidates = [
        Path(
            r"C:\Program Files\Microsoft Visual Studio\18\Community"
            r"\VC\Tools\Llvm\x64\bin\clang-tidy.exe"
        ),
        Path("/usr/bin/clang-tidy"),
        Path("/opt/homebrew/opt/llvm/bin/clang-tidy"),
    ]
    return find_tool("clang-tidy", candidates)


def check_clang_tidy(build_dir: Path) -> None:
    """Compile database に含まれる src/ ファイルに対して clang-tidy 静的解析を実行します。"""
    ct = find_clang_tidy()
    if not ct:
        raise SystemExit("ERROR: clang-tidy が見つかりません。")
    cc_path = build_dir / "compile_commands.json"
    if not cc_path.is_file():
        raise SystemExit(f"ERROR: compile_commands.json がありません: {build_dir}")
    src_root = (ROOT / "src").resolve()
    entries = json.loads(cc_path.read_text(encoding="utf-8"))
    cpp_files_set: set[Path] = set()
    for entry in entries:
        file_str = entry.get("file")
        if not isinstance(file_str, str):
            continue
        resolved = Path(file_str).resolve()
        if resolved.is_file() and resolved.is_relative_to(src_root) and resolved.suffix == ".cpp":
            cpp_files_set.add(resolved)
    cpp_files = [str(p) for p in sorted(cpp_files_set)]
    if not cpp_files:
        return
    run_step("clang-tidy", [ct, "-p", str(build_dir), "--quiet", *cpp_files])


def run_step(name: str, cmd: list[str], cwd: Path = ROOT) -> None:
    """サブプロセスを実行し、失敗時に終了します。"""
    print(f"==> [{name}] {' '.join(cmd)}")
    proc = subprocess.run(cmd, cwd=cwd, check=False)
    if proc.returncode != 0:
        raise SystemExit(f"ERROR: [{name}] failed with exit code {proc.returncode}")


def check_clang_format() -> None:
    """公開ヘッダ・ソース・サンプル・テストの clang-format 準拠を検査します。"""
    cf = find_clang_format()
    if not cf:
        raise SystemExit("ERROR: clang-format が見つかりません。")
    files: list[str] = []
    for base in [ROOT / "include", ROOT / "src", ROOT / "examples", ROOT / "tests" / "cpp"]:
        if not base.exists():
            continue
        for ext in ("*.hpp", "*.h", "*.cpp", "*.cc"):
            files.extend(str(p) for p in sorted(base.rglob(ext)))
    if not files:
        return
    run_step("clang-format", [cf, "--dry-run", "--Werror", *files])


def run_doxygen() -> None:
    """Doxygen XML を警告エラー扱いで生成します。"""
    doxygen = find_doxygen()
    run_step("doxygen", [doxygen, str(ROOT / "Doxyfile")])


def extract_public_symbols() -> set[str]:
    """Doxygen XML から公開 vivarium:: 記号および VIVARIUM_* マクロ名を抽出します。"""
    if not DOXYGEN_XML_INDEX.is_file():
        raise SystemExit(f"ERROR: Doxygen XML が見つかりません: {DOXYGEN_XML_INDEX}")
    tree = ET.parse(DOXYGEN_XML_INDEX)
    root = tree.getroot()
    symbols: set[str] = set()
    xml_dir = DOXYGEN_XML_INDEX.parent

    # 名前空間直下のクラス・構造体・関数・enum・concept およびヘッダのマクロを収集する。
    for compound in root.findall("compound"):
        kind = compound.attrib.get("kind", "")
        name_el = compound.find("name")
        name = name_el.text.strip() if name_el is not None and name_el.text else ""
        refid = compound.attrib.get("refid", "")
        if kind in {"class", "struct"} and name.startswith("vivarium::"):
            short = name.removeprefix("vivarium::")
            if short.startswith("detail::") or short.startswith("internal::"):
                continue
            if short.startswith("SchemaTraits<") or short.startswith("DTypeOf<"):
                continue
            symbols.add(short.split("::")[0])
        elif kind == "namespace" and name == "vivarium":
            ns_xml = ET.parse(xml_dir / f"{refid}.xml").getroot()
            for member in ns_xml.findall(".//sectiondef/memberdef"):
                mkind = member.attrib.get("kind", "")
                mname_el = member.find("name")
                if mname_el is None or not mname_el.text:
                    continue
                mname = mname_el.text.strip()
                if mkind in {"enum", "function", "concept"} and not mname.startswith("_"):
                    symbols.add(mname)
        elif kind == "file" and name.endswith(".hpp"):
            file_xml = ET.parse(xml_dir / f"{refid}.xml").getroot()
            for member in file_xml.findall(".//sectiondef[@kind='define']/memberdef"):
                mname_el = member.find("name")
                if mname_el is not None and mname_el.text and mname_el.text.startswith("VIVARIUM_"):
                    symbols.add(mname_el.text.strip())
    if not symbols:
        raise SystemExit("ERROR: Doxygen XML から公開シンボルが 1 件も抽出できませんでした。")
    return symbols


def check_reference_coverage() -> None:
    """公開シンボルすべてが docs/reference/cpp-*.md に記載されていることを確認します。"""
    symbols = extract_public_symbols()
    ref_dir = DOCS_DIR / "reference"
    corpus = "\n".join(
        p.read_text(encoding="utf-8") for p in sorted(ref_dir.glob(REFERENCE_CPP_GLOB))
    )
    missing = sorted(sym for sym in symbols if re.search(rf"\b{re.escape(sym)}\b", corpus) is None)
    print(f"==> [api-coverage] checked {len(symbols)} public symbols from Doxygen XML")
    if missing:
        raise SystemExit(
            "ERROR: docs/reference/cpp-*.md に記載されていない公開シンボルがあります:\n  - "
            + "\n  - ".join(missing)
        )


def check_cpp_compile_snippets(build_dir: Path) -> None:
    """README.md と docs/**/*.md の ```cpp compile ブロックをすべて実コンパイルします。"""
    targets = [ROOT / "README.md", *sorted(DOCS_DIR.rglob("*.md"))]
    snippets: list[tuple[Path, int, str]] = []
    for md in targets:
        if "_build" in md.parts or "_doxygen" in md.parts:
            continue
        text = md.read_text(encoding="utf-8")
        for match in COMPILE_FENCE_RE.finditer(text):
            line = text[: match.start()].count("\n") + 1
            snippets.append((md, line, match.group(1)))

    if not snippets:
        print("==> [cpp-compile] no snippets found")
        return

    print(f"==> [cpp-compile] compiling {len(snippets)} snippet(s)")
    if not (build_dir / "CMakeCache.txt").is_file():
        raise SystemExit(f"ERROR: build dir が未構成です: {build_dir}")

    nlohmann_inc = build_dir / "_deps" / "nlohmann_json-src" / "include"
    if not nlohmann_inc.is_dir():
        nlohmann_inc = None

    with tempfile.TemporaryDirectory(prefix="viv_cpp_docs_") as tmp:
        tmp_path = Path(tmp)
        cmake_lines = [
            "cmake_minimum_required(VERSION 3.25)",
            "project(vivarium_doc_snippets LANGUAGES CXX)",
            "set(CMAKE_CXX_STANDARD 23)",
            "set(CMAKE_CXX_STANDARD_REQUIRED ON)",
            "set(CMAKE_CXX_EXTENSIONS OFF)",
        ]
        if nlohmann_inc:
            cmake_lines.append(f'include_directories("{nlohmann_inc.as_posix()}")')
        else:
            cmake_lines.append("find_package(nlohmann_json 3.11.0 REQUIRED)")
        cmake_lines.append(f'include_directories("{(ROOT / "include").as_posix()}")')

        for idx, (md, line, code) in enumerate(snippets):
            src = tmp_path / f"snippet_{idx}.cpp"
            # main() を持たない断片はオブジェクトコンパイルのみ通すため、ヘッダ確認しつつ書き出す。
            src.write_text(f"// source: {md.relative_to(ROOT)}:{line}\n{code}\n", encoding="utf-8")
            obj_name = f"doc_snippet_{idx}"
            cmake_lines.append(f'add_library({obj_name} OBJECT "{src.as_posix()}")')
            if nlohmann_inc is None:
                cmake_lines.append(
                    f"target_link_libraries({obj_name} PRIVATE nlohmann_json::nlohmann_json)"
                )
            if os.name == "nt":
                cmake_lines.append(
                    f"target_compile_definitions({obj_name} PRIVATE "
                    "NOMINMAX WIN32_LEAN_AND_MEAN _WIN32_WINNT=0x0A00)"
                )
                cmake_lines.append(
                    f"target_compile_options({obj_name} PRIVATE /W4 /WX /utf-8 /permissive-)"
                )
            else:
                cmake_lines.append(
                    f"target_compile_options({obj_name} PRIVATE -Wall -Wextra -Wpedantic -Werror)"
                )

        (tmp_path / "CMakeLists.txt").write_text("\n".join(cmake_lines) + "\n", encoding="utf-8")
        snip_build = tmp_path / "build"
        generator = "Ninja" if shutil.which("ninja") else None
        cfg_cmd = [
            "cmake",
            "-S",
            str(tmp_path),
            "-B",
            str(snip_build),
            "-DCMAKE_BUILD_TYPE=Release",
        ]
        if generator:
            cfg_cmd.extend(["-G", generator])
        run_step("cpp-compile configure", cfg_cmd)
        run_step("cpp-compile build", ["cmake", "--build", str(snip_build)])


def run_sphinx() -> None:
    """Sphinx HTML ドキュメントを警告エラー扱いでビルドします。"""
    sphinx_out = DOCS_DIR / "_build" / "html"
    if sphinx_out.exists():
        shutil.rmtree(sphinx_out)
    sphinx_cmd = [
        sys.executable,
        "-m",
        "sphinx",
        "-W",
        "--keep-going",
        "-b",
        "html",
        str(DOCS_DIR),
        str(sphinx_out),
    ]
    run_step("sphinx-build", sphinx_cmd)


def main() -> None:
    """CLI エントリポイント。"""
    parser = argparse.ArgumentParser(description="vivarium-cpp quality checks")
    parser.add_argument("--build-dir", type=Path, default=ROOT / "build")
    parser.add_argument("--check-format", action="store_true")
    parser.add_argument("--check-clang-tidy", action="store_true")
    parser.add_argument("--skip-snippets", action="store_true")
    parser.add_argument("--skip-sphinx", action="store_true")
    args = parser.parse_args()

    if args.check_format:
        check_clang_format()
    if args.check_clang_tidy:
        check_clang_tidy(args.build_dir.resolve())
    run_doxygen()
    check_reference_coverage()
    if not args.skip_snippets:
        check_cpp_compile_snippets(args.build_dir.resolve())
    if not args.skip_sphinx:
        run_sphinx()
    print("ALL QUALITY CHECKS PASSED")


if __name__ == "__main__":
    main()
