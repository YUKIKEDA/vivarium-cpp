"""vivarium_guest_runtime の各 .py ファイルを C++23 埋め込み文字列ヘッダへ変換する。"""

from __future__ import annotations

import pathlib
import sys


def _raw_delimiter(text: str) -> str:
    """本文と衝突しない C++ raw string literal 区切り文字を選ぶ。"""
    candidate = "VIVPY"
    idx = 0
    while f"){candidate}\"" in text:
        idx += 1
        candidate = f"VIVPY{idx}"
    return candidate


def main() -> int:
    """引数で渡された入力ディレクトリから埋め込みヘッダを生成する。"""
    if len(sys.argv) != 3:
        sys.stderr.write("usage: embed_python_runtime.py <runtime_pkg_dir> <output_hpp>\n")
        return 2
    src_dir = pathlib.Path(sys.argv[1])
    out_file = pathlib.Path(sys.argv[2])

    mapping = [
        ("kErrorsPy", "_errors.py"),
        ("kShmPy", "_shm.py"),
        ("kRuntimePy", "_runtime.py"),
    ]

    lines = [
        "#pragma once",
        "",
        "#include <string_view>",
        "",
        "namespace vivarium::internal::runtime_templates {",
        "",
    ]
    for symbol, filename in mapping:
        content = (src_dir / filename).read_text(encoding="utf-8").replace("\r\n", "\n")
        delim = _raw_delimiter(content)
        lines.append(f"inline constexpr std::string_view {symbol} = R\"{delim}({content}){delim}\";")
        lines.append("")
    lines.append("}  // namespace vivarium::internal::runtime_templates")
    lines.append("")

    out_file.parent.mkdir(parents=True, exist_ok=True)
    rendered = "\n".join(lines)
    if not out_file.exists() or out_file.read_text(encoding="utf-8") != rendered:
        out_file.write_text(rendered, encoding="utf-8", newline="\n")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
