# コンパイル時スキーマと C++23 concepts

`vivarium-cpp` は外部コード生成器（ビルド時プラグインや別ツール）を必要としません。C++23 のテンプレートと concepts を使って、型安全性と Python SDK 生成を 1 つの `vivarium::Contract` に集約しています。

## ホワイトリスト型制約（Serializable<T>）

`vivarium::Serializable<T>` は、`SchemaTraits<std::remove_cvref_t<T>>::supported` が `true` である型のみを許可するオプトイン方式の concept です。

これにより、ワイヤ仕様が曖昧になりやすい型をコンパイル時に確実に拒否します。

- `char`（文字か 8-bit 整数か曖昧）
- `void*`（生ポインタはプロセス境界を越えられない）
- `std::set<T>`（JSON に集合型がない）
- `VIVARIUM_REGISTER_*` で未登録の構造体や列挙型

## Bytes を std::vector<uint8_t> から分離した理由

C++ で `std::vector<std::uint8_t>` をそのまま扱うと、整数リスト `[0, 255]` とバイナリ列 `bytes`（Base64 文字列）の意図を型から区別できません。

`vivarium::Bytes` を独立したラッパ型にすることで、スキーマ IR と Python 側型注釈（`bytes`）および厳密 Base64 デコード（空白・パディング違反拒否）を一貫して保証できます。

## 単一情報源からの実行時 SDK 生成

`Contract::query()` / `command()` / `event()` を登録した時点で、内部の `SchemaIr` と型安全な JSON 変換クロージャの両方が確定します。`Contract::export_python_sdk()` はその `SchemaIr` から、埋め込み済みのゼロ依存 Python ランタイム（`_errors.py` / `_shm.py` / `_runtime.py`）と型付き `__init__.py` を出力します。

Python 側で予約語や組み込み型名（`int`、`dict`、`object`、`builtins`）がメソッド名やフィールド名と衝突しても、実際に型注釈で使った場合だけ `import builtins` を出力して `builtins.` で修飾するため、`ruff F401` や `ty` の型エラーを起こしません。
