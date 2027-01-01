"""vivarium_guest_runtime の各 .py ファイルを C++23 埋め込みバイト配列ヘッダへ変換する。"""

from __future__ import annotations

import pathlib
import sys


def _format_byte_array(data: bytes) -> str:
    """ISO C++ の 65,536 バイト文字列リテラル上限を回避するため hex バイト配列へ整形する。"""
    rows: list[str] = []
    chunk_size = 16
    for i in range(0, len(data), chunk_size):
        chunk = data[i : i + chunk_size]
        rows.append("    " + ", ".join(f"static_cast<char>(0x{b:02x}u)" for b in chunk) + ",")
    return "\n".join(rows)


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
        raw = content.encode("utf-8")
        lines.append(f"inline constexpr char {symbol}Data[] = {{")
        lines.append(_format_byte_array(raw))
        lines.append("};")
        lines.append(
            f"inline constexpr std::string_view {symbol}({symbol}Data, sizeof({symbol}Data));"
        )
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
