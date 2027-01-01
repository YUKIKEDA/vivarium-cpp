# C++ API リファレンス: Contract と Schema

対象ヘッダ: `vivarium/contract.hpp`、`vivarium/schema.hpp`

設計の背景は [コンパイル時スキーマと C++23 concepts](../explanation/compile-time-schema-and-concepts.md) を参照してください。

## 契約クラスとタグ

### Contract

RPC メソッド、イベント、スキーマ IR、Python SDK 生成を統合する単一情報源クラスです。

```{doxygenclass} vivarium::Contract
:members:
```

### ContractOptions

```{doxygenstruct} vivarium::ContractOptions
:members:
```

### Arg

```{doxygenstruct} vivarium::Arg
:members:
```

### Doc

```{doxygenstruct} vivarium::Doc
:members:
```

### Throws

```{doxygenstruct} vivarium::Throws
:members:
```

### MethodDescriptor

```{doxygenstruct} vivarium::MethodDescriptor
:members:
```

## バイナリ型と Base64

### Bytes

`std::vector<std::uint8_t>`（整数リスト）と区別して、JSON-RPC 上で厳密 Base64 文字列として送受信するためのラッパ型です。

```{doxygenstruct} vivarium::Bytes
:members:
```

- `base64_encode(const std::vector<std::uint8_t>& bytes)` — パディング付き標準 Base64 文字列を返します。
- `base64_decode_strict(std::string_view encoded)` — 空白・パディング違反・不正文字を拒否してデコードします。

## C++23 concept と SchemaTraits

- `Serializable` — `SchemaTraits<std::remove_cvref_t<T>>::supported` が `true` である型のみを受理する C++23 concept です。
- `SchemaTraits` — 型ごとの `describe` / `to_json` / `from_json` を提供する拡張ポイントです。
- `IntegerSchemaTraits` — 符号付き／符号なし整数型向けの共通 `SchemaTraits` 基底テンプレートです。
- `FloatSchemaTraits` — `float` / `double` 向けの共通 `SchemaTraits` 基底テンプレート（`NaN` / `Infinity` を拒否）です。
- `to_json_value(const T& value)` — `Serializable` 型を JSON 値へ変換します。
- `from_json_value<T>(const nlohmann::json& j, std::string_view path)` — 厳密検証付きで JSON から C++ 値を復元します。
- `describe_type<T>(SchemaIr& ir)` — 型 `T` の `TypeRef` をスキーマ IR へ登録します。

## 登録マクロ

| マクロ | 用途 |
| --- | --- |
| `VIVARIUM_FIELD(Type, Member, WireName, Summary)` | 必須フィールド記述子を生成します。 |
| `VIVARIUM_FIELD_DEFAULT(Type, Member, WireName, DefaultVal, Summary)` | 既定値付き省略可能フィールド記述子を生成します。 |
| `VIVARIUM_REGISTER_ENUM(EnumType, SchemaId, Summary, ...)` | `enum class` を `SchemaTraits` に登録します。 |
| `VIVARIUM_REGISTER_STRUCT(StructType, SchemaId, Summary, ...)` | 構造体を `SchemaTraits` に登録します。 |
| `VIVARIUM_REGISTER_EMPTY_STRUCT(StructType, SchemaId, Summary)` | 空マーカー構造体を `SchemaTraits` に登録します。 |
| `VIVARIUM_VARIANT(Tag, VariantType)` | 判別共用体バリアント記述子を生成します。 |
| `VIVARIUM_REGISTER_UNION(UnionType, SchemaId, Discriminator, Summary, ...)` | `std::variant<...>` を判別共用体として登録します。 |

## スキーマ IR と補助型

### SchemaIr

```{doxygenstruct} vivarium::SchemaIr
:members:
```

### TypeKind / TypeRef

```{doxygenenum} vivarium::TypeKind
```

```{doxygenstruct} vivarium::TypeRef
:members:
```

### フィールド・構造体・列挙体・共用体・イベント・メソッド記述子

- `EnumMemberSchema` / `EnumSchema` — 列挙型のメンバーと型スキーマ
- `FieldSchema` / `StructSchema` — 構造体フィールドと型スキーマ
- `UnionVariantSchema` / `UnionSchema` — 判別共用体バリアントと型スキーマ
- `EventSchema` — イベントトピックとペイロード型スキーマ
- `ParamSchema` / `MethodSchema` — RPC 引数とメソッドスキーマ
- `FieldDescriptor` / `make_field` / `make_field_default` — マクロ内部で使用するフィールドメタ記述子
- `UnionVariantDescriptor` — マクロ内部で使用するバリアントメタ記述子
- `to_snake_case` / `to_camel_case` / `to_pascal_case` — 識別子ケース変換関数
