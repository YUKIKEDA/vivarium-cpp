"""Sphinx ドキュメントビルド設定（Doxygen + Breathe + MyST + Furo）。"""

from __future__ import annotations

project = "vivarium-cpp"
copyright = "2027, vivarium-cpp contributors"
author = "vivarium-cpp contributors"
release = "0.1.0"

extensions = [
    "breathe",
    "myst_parser",
]

myst_enable_extensions = [
    "colon_fence",
    "deflist",
    "fieldlist",
    "tasklist",
]
myst_heading_anchors = 3

# Doxygen XML 出力先（Doxyfile の OUTPUT_DIRECTORY / XML_OUTPUT と一致させる）。
breathe_projects = {"vivarium": "_doxygen/xml"}
breathe_default_project = "vivarium"
breathe_default_members = ("members", "undoc-members")
cpp_id_attributes = ["VIVARIUM_API", "VIVARIUM_EXCEPTION_API"]

templates_path = []
exclude_patterns = ["_build", "_doxygen", "Thumbs.db", ".DS_Store"]

language = "ja"

html_theme = "furo"
html_title = "vivarium-cpp 0.1.0"
html_static_path = []
html_theme_options = {
    "source_repository": "https://github.com/YUKIKEDA/vivarium-cpp/",
    "source_branch": "main",
    "source_directory": "docs/",
}

nitpicky = False
suppress_warnings = []
