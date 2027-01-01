/**
 * @file python_sdk_emitter.hpp
 * @brief @ref vivarium::SchemaIr から外部 PyPI 依存ゼロの Python 3.11+
 * SDK（`__init__.py`）を生成します。
 */
#pragma once

#include "vivarium/export.hpp"
#include "vivarium/schema.hpp"

#include <string>

namespace vivarium::internal {

/**
 * @brief 契約スキーマ IR から完全な Python `__init__.py` ソースを生成します。
 *
 * `Client` と `AsyncClient` を単一ヘルパーで共通生成し、`builtins.` / `field` /
 * `base64` / `cast` / `_viv_*` の識別子シャドウ回避と 100 桁行長制限を構造的に保証します。
 * @param ir 検証済み @ref vivarium::SchemaIr 。
 * @return UTF-8 / LF の Python ソース文字列。
 */
[[nodiscard]] VIVARIUM_API std::string emit_python_init_py(const SchemaIr& ir);

} // namespace vivarium::internal
