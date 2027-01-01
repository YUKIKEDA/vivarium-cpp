/**
 * @file schema.hpp
 * @brief C++23 concepts による厳密型ホワイトリスト、スキーマ IR、JSON
 * 変換および登録マクロを定義します。
 */
#pragma once

#include "vivarium/errors.hpp"
#include "vivarium/export.hpp"

#include <cmath>
#include <concepts>
#include <cstdint>
#include <limits>
#include <map>
#include <nlohmann/json.hpp>
#include <optional>
#include <string>
#include <string_view>
#include <type_traits>
#include <unordered_map>
#include <utility>
#include <variant>
#include <vector>

namespace vivarium {

/**
 * @brief Base64 転送（Python `bytes` 対応）を明示するバイナリバイト列ラッパです。
 *
 * `std::vector<std::uint8_t>`（整数リスト）との曖昧さをなくし、JSON-RPC 上で
 * 常に厳密 Base64 文字列として送受信します。
 */
struct Bytes {
    /// @brief 生バイトデータ。
    std::vector<std::uint8_t> data;

    /// @brief 空のバイト列を構築します。
    Bytes() = default;

    /**
     * @brief 既存バイト列をムーブして構築します。
     * @param raw 格納するバイト列。
     */
    explicit Bytes(std::vector<std::uint8_t> raw) : data(std::move(raw)) {}

    /**
     * @brief 初期化子リストからバイト列を構築します。
     * @param init バイト値リスト。
     */
    Bytes(std::initializer_list<std::uint8_t> init) : data(init) {}

    /**
     * @brief バイト列の等価比較を行います。
     * @param other 比較対象。
     * @return 内容が一致する場合 `true`。
     */
    bool operator==(const Bytes& other) const = default;
};

/**
 * @brief Base64 エンコードを行います。
 * @param bytes 入力バイト列。
 * @return 標準 Base64 文字列（パディング付き）。
 */
[[nodiscard]] VIVARIUM_API std::string base64_encode(const std::vector<std::uint8_t>& bytes);

/**
 * @brief 厳密な Base64 デコードを行います（不正文字・パディング違反・空白混入を拒否）。
 * @param encoded Base64 文字列。
 * @return デコード済みバイト列。
 * @throws RpcException 不正な Base64 入力時（@ref ErrorCode::InvalidParams ）。
 */
[[nodiscard]] VIVARIUM_API std::vector<std::uint8_t> base64_decode_strict(std::string_view encoded);

/**
 * @brief ワイヤスキーマ IR 上の型種別一覧です。
 */
enum class TypeKind {
    Bool,
    Int8,
    UInt8,
    Int16,
    UInt16,
    Int32,
    UInt32,
    Int64,
    UInt64,
    Float,
    Double,
    String,
    Bytes,
    BlobRef,
    TensorRef,
    List,
    Map,
    Enum,
    Struct,
    Union,
};

/**
 * @brief 再帰的な型参照記述子です。
 */
struct TypeRef {
    /// @brief 型種別。
    TypeKind kind = TypeKind::Bool;
    /// @brief `optional` / `None` 許容かどうか。
    bool nullable = false;
    /// @brief 名前付き型（Enum / Struct / Union）の内部識別子。
    std::string named_id;
    /// @brief `List` の要素型。
    std::vector<TypeRef> element;
    /// @brief `Map` の値型。
    std::vector<TypeRef> value;
};

/**
 * @brief 列挙型メンバー定義です。
 */
struct EnumMemberSchema {
    /// @brief C++ / Python 側で基準となる識別子。
    std::string name;
    /// @brief JSON ワイヤ文字列値。
    std::string wire_name;
    /// @brief メンバー説明。
    std::string summary;
};

/**
 * @brief 列挙型スキーマ定義です。
 */
struct EnumSchema {
    /// @brief 型識別子（PascalCase）。
    std::string id;
    /// @brief 型の説明。
    std::string summary;
    /// @brief メンバー一覧。
    std::vector<EnumMemberSchema> members;
};

/**
 * @brief 構造体フィールドスキーマ定義です。
 */
struct FieldSchema {
    /// @brief C++ フィールド名。
    std::string name;
    /// @brief JSON ワイヤキー名。
    std::string wire_name;
    /// @brief フィールド型。
    TypeRef type;
    /// @brief 省略可能既定値を持つかどうか。
    bool has_default = false;
    /// @brief JSON 表現の既定値。
    nlohmann::json default_json;
    /// @brief フィールド説明。
    std::string summary;
};

/**
 * @brief 構造体スキーマ定義です。
 */
struct StructSchema {
    /// @brief 型識別子（PascalCase）。
    std::string id;
    /// @brief 型の説明。
    std::string summary;
    /// @brief フィールド一覧。
    std::vector<FieldSchema> fields;
    /// @brief 空構造体として明示登録されたかどうか。
    bool is_empty = false;
};

/**
 * @brief 判別共用体バリアント定義です。
 */
struct UnionVariantSchema {
    /// @brief 判別子タグ値。
    std::string tag;
    /// @brief バリアント構造体の ID。
    std::string struct_id;
    /// @brief Python 側クラス名。
    std::string py_class_name;
};

/**
 * @brief 判別共用体スキーマ定義です。
 */
struct UnionSchema {
    /// @brief 型識別子（PascalCase）。
    std::string id;
    /// @brief 判別子 JSON キー名。
    std::string discriminator = "kind";
    /// @brief 型の説明。
    std::string summary;
    /// @brief バリアント一覧。
    std::vector<UnionVariantSchema> variants;
};

/**
 * @brief イベントスキーマ定義です。
 */
struct EventSchema {
    /// @brief イベントトピック（例: `scene.entity_created`）。
    std::string topic;
    /// @brief ペイロード型。
    TypeRef payload_type;
    /// @brief イベント説明。
    std::string summary;
};

/**
 * @brief RPC メソッド引数スキーマ定義です。
 */
struct ParamSchema {
    /// @brief 引数名。
    std::string name;
    /// @brief JSON ワイヤキー名。
    std::string wire_name;
    /// @brief 引数型。
    TypeRef type;
    /// @brief 省略可能既定値を持つかどうか。
    bool has_default = false;
    /// @brief JSON 表現の既定値。
    nlohmann::json default_json;
    /// @brief 引数説明。
    std::string summary;
};

/**
 * @brief RPC メソッドスキーマ定義です。
 */
struct MethodSchema {
    /// @brief 完全ワイヤ名（例: `math.add`）。
    std::string wire_name;
    /// @brief 名前空間部分（トップレベル時は空）。
    std::string ns;
    /// @brief メソッド名部分。
    std::string name;
    /// @brief 読み取り専用クエリかどうか。
    bool is_query = false;
    /// @brief 引数一覧。
    std::vector<ParamSchema> params;
    /// @brief 戻り値型（`void` 時は `std::nullopt`）。
    std::optional<TypeRef> return_type;
    /// @brief 型付きドメインエラー型 ID（未指定時は空）。
    std::string throws_type_id;
    /// @brief メソッド説明。
    std::string summary;
};

/**
 * @brief 契約全体のスキーマ IR（単一情報源）です。
 */
struct SchemaIr {
    /// @brief 生成 Python パッケージ名（`snake_case`）。
    std::string package_name;
    /// @brief 環境変数接頭辞（`UPPER_SNAKE_CASE`）。
    std::string env_prefix;
    /// @brief ディスカバリ用アプリフォルダ名。
    std::string app_folder;
    /// @brief 登録済み列挙型一覧。
    std::vector<EnumSchema> enums;
    /// @brief 登録済み構造体一覧。
    std::vector<StructSchema> structs;
    /// @brief 登録済み判別共用体一覧。
    std::vector<UnionSchema> unions;
    /// @brief 登録済みイベント一覧。
    std::vector<EventSchema> events;
    /// @brief 登録済み RPC メソッド一覧。
    std::vector<MethodSchema> methods;

    /**
     * @brief 列挙型定義を重複検査付きで登録します。
     * @param schema 登録対象の列挙型スキーマ。
     * @throws VivariumException 識別子またはワイヤ名が重複している場合。
     */
    VIVARIUM_API void register_enum(EnumSchema schema);

    /**
     * @brief 構造体定義を重複・空チェック付きで登録します。
     * @param schema 登録対象の構造体スキーマ。
     * @throws VivariumException 重複または不正な空構造体が検出された場合。
     */
    VIVARIUM_API void register_struct(StructSchema schema);

    /**
     * @brief 判別共用体定義を判別子衝突・重複検査付きで登録します。
     * @param schema 登録対象の判別共用体スキーマ。
     * @throws VivariumException タグ重複や判別子フィールド衝突がある場合。
     */
    VIVARIUM_API void register_union(UnionSchema schema);

    /**
     * @brief 既定値 JSON が型制約（有限浮動小数点など）を満たすか検証します。
     * @param type 対象型参照。
     * @param value 検証対象 JSON。
     * @param owner エラー報告用のオーナー名。
     * @throws VivariumException 制約違反時。
     */
    VIVARIUM_API void validate_default_value(const TypeRef& type, const nlohmann::json& value,
                                             std::string_view owner) const;

    /**
     * @brief 契約登録後にトップレベル識別子や名前空間の衝突を最終検証します。
     * @throws VivariumException 名前衝突や予約名違反が検出された場合。
     */
    VIVARIUM_API void validate_all() const;

    /**
     * @brief スキーマ全体を決定論的 JSON として出力します。
     * @return スキーマ JSON オブジェクト。
     */
    [[nodiscard]] VIVARIUM_API nlohmann::json to_json() const;

  private:
    /// @brief 型 ID の衝突を防ぐ既登録セット。
    std::vector<std::string> registered_type_ids_;
};

/**
 * @brief 文字列を `snake_case` へ変換します。
 * @param input 入力文字列。
 * @return `snake_case` 文字列。
 */
[[nodiscard]] VIVARIUM_API std::string to_snake_case(std::string_view input);

/**
 * @brief 文字列を `camelCase` へ変換します。
 * @param input 入力文字列。
 * @return `camelCase` 文字列。
 */
[[nodiscard]] VIVARIUM_API std::string to_camel_case(std::string_view input);

/**
 * @brief 文字列を `PascalCase` へ変換します。
 * @param input 入力文字列。
 * @return `PascalCase` 文字列。
 */
[[nodiscard]] VIVARIUM_API std::string to_pascal_case(std::string_view input);

/**
 * @brief 型 `T` のスキーマ登録・JSON 往復ロジックを提供する拡張ポイントです。
 *
 * 未特殊化の型は `Serializable` 制約を満たさずコンパイルエラーとなります。
 * @tparam T 対象型。
 */
template <typename T, typename Enable = void> struct SchemaTraits {
    /// @brief 既定では未対応型であることを示すフラグ。
    static constexpr bool supported = false;
};

/**
 * @brief 厳密ホワイトリストに適合するシリアライズ可能型を表す C++23 概念です。
 * @tparam T 判定対象型。
 */
template <typename T>
concept Serializable = SchemaTraits<std::remove_cvref_t<T>>::supported;

/**
 * @brief `std::optional<T>` を除いた基底型に対して非 `null` の JSON 変換を検証します。
 * @tparam T `Serializable` を満たす型。
 * @param value 変換対象値。
 * @return シリアライズされた JSON 値。
 */
template <Serializable T> [[nodiscard]] nlohmann::json to_json_value(const T& value) {
    return SchemaTraits<std::remove_cvref_t<T>>::to_json(value);
}

/**
 * @brief JSON 値から厳密型検証付きで C++ 値を復元します。
 * @tparam T `Serializable` を満たす型。
 * @param j 入力 JSON 値。
 * @param path エラー報告用の JSON パス文字列。
 * @return 復元された値。
 * @throws RpcException 型不一致や境界違反時（@ref ErrorCode::InvalidParams ）。
 */
template <Serializable T>
[[nodiscard]] T from_json_value(const nlohmann::json& j, std::string_view path) {
    return SchemaTraits<std::remove_cvref_t<T>>::from_json(j, path);
}

/**
 * @brief 型 `T` の @ref TypeRef を @ref SchemaIr へ登録しつつ返します。
 * @tparam T `Serializable` を満たす型。
 * @param ir 登録先スキーマ IR。
 * @return 構築された型参照。
 */
template <Serializable T> [[nodiscard]] TypeRef describe_type(SchemaIr& ir) {
    return SchemaTraits<std::remove_cvref_t<T>>::describe(ir);
}

// --- 組み込みプリミティブ型の SchemaTraits 特殊化 ---

/** @brief `bool` の @ref SchemaTraits 特殊化。 */
template <> struct SchemaTraits<bool> {
    static constexpr bool supported = true;
    static TypeRef describe(SchemaIr&) { return {TypeKind::Bool, false, {}, {}, {}}; }
    static nlohmann::json to_json(bool v) { return v; }
    static bool from_json(const nlohmann::json& j, std::string_view path) {
        if (!j.is_boolean()) {
            throw RpcException(ErrorCode::InvalidParams,
                               std::string(path) + ": bool 型が必要です。");
        }
        return j.get<bool>();
    }
};

/** @brief `std::string` の @ref SchemaTraits 特殊化。 */
template <> struct SchemaTraits<std::string> {
    static constexpr bool supported = true;
    static TypeRef describe(SchemaIr&) { return {TypeKind::String, false, {}, {}, {}}; }
    static nlohmann::json to_json(const std::string& v) { return v; }
    static std::string from_json(const nlohmann::json& j, std::string_view path) {
        if (!j.is_string()) {
            throw RpcException(ErrorCode::InvalidParams,
                               std::string(path) + ": string 型が必要です。");
        }
        return j.get<std::string>();
    }
};

/** @brief @ref Bytes の @ref SchemaTraits 特殊化（厳密 Base64）。 */
template <> struct SchemaTraits<Bytes> {
    static constexpr bool supported = true;
    static TypeRef describe(SchemaIr&) { return {TypeKind::Bytes, false, {}, {}, {}}; }
    static nlohmann::json to_json(const Bytes& v) { return base64_encode(v.data); }
    static Bytes from_json(const nlohmann::json& j, std::string_view path) {
        if (!j.is_string()) {
            throw RpcException(ErrorCode::InvalidParams,
                               std::string(path) + ": Base64 文字列が必要です。");
        }
        return Bytes{base64_decode_strict(j.get<std::string>())};
    }
};

/** @brief 整数型共通の @ref SchemaTraits 実装ヘルパーです。 */
template <typename IntT, TypeKind Kind> struct IntegerSchemaTraits {
    static constexpr bool supported = true;
    static TypeRef describe(SchemaIr&) { return {Kind, false, {}, {}, {}}; }
    static nlohmann::json to_json(IntT v) { return v; }
    static IntT from_json(const nlohmann::json& j, std::string_view path) {
        if constexpr (std::is_unsigned_v<IntT>) {
            if (!j.is_number_unsigned()) {
                throw RpcException(ErrorCode::InvalidParams,
                                   std::string(path) + ": 符号なし整数が必要です。");
            }
            const auto v = j.get<std::uint64_t>();
            if (v > static_cast<std::uint64_t>(std::numeric_limits<IntT>::max())) {
                throw RpcException(ErrorCode::InvalidParams,
                                   std::string(path) + ": 整数範囲外です。");
            }
            return static_cast<IntT>(v);
        } else {
            if (!j.is_number_integer()) {
                throw RpcException(ErrorCode::InvalidParams,
                                   std::string(path) + ": 整数が必要です。");
            }
            if (j.is_number_unsigned()) {
                const auto u = j.get<std::uint64_t>();
                if (u > static_cast<std::uint64_t>(std::numeric_limits<IntT>::max())) {
                    throw RpcException(ErrorCode::InvalidParams,
                                       std::string(path) + ": 整数範囲外です。");
                }
                return static_cast<IntT>(u);
            }
            const auto v = j.get<std::int64_t>();
            if (v < static_cast<std::int64_t>(std::numeric_limits<IntT>::min()) ||
                v > static_cast<std::int64_t>(std::numeric_limits<IntT>::max())) {
                throw RpcException(ErrorCode::InvalidParams,
                                   std::string(path) + ": 整数範囲外です。");
            }
            return static_cast<IntT>(v);
        }
    }
};

/** @brief `int8_t` 特殊化。 */
template <> struct SchemaTraits<std::int8_t> : IntegerSchemaTraits<std::int8_t, TypeKind::Int8> {};
/** @brief `uint8_t` 特殊化。 */
template <>
struct SchemaTraits<std::uint8_t> : IntegerSchemaTraits<std::uint8_t, TypeKind::UInt8> {};
/** @brief `int16_t` 特殊化。 */
template <>
struct SchemaTraits<std::int16_t> : IntegerSchemaTraits<std::int16_t, TypeKind::Int16> {};
/** @brief `uint16_t` 特殊化。 */
template <>
struct SchemaTraits<std::uint16_t> : IntegerSchemaTraits<std::uint16_t, TypeKind::UInt16> {};
/** @brief `int32_t` 特殊化。 */
template <>
struct SchemaTraits<std::int32_t> : IntegerSchemaTraits<std::int32_t, TypeKind::Int32> {};
/** @brief `uint32_t` 特殊化。 */
template <>
struct SchemaTraits<std::uint32_t> : IntegerSchemaTraits<std::uint32_t, TypeKind::UInt32> {};
/** @brief `int64_t` 特殊化。 */
template <>
struct SchemaTraits<std::int64_t> : IntegerSchemaTraits<std::int64_t, TypeKind::Int64> {};
/** @brief `uint64_t` 特殊化。 */
template <>
struct SchemaTraits<std::uint64_t> : IntegerSchemaTraits<std::uint64_t, TypeKind::UInt64> {};

/** @brief 浮動小数点型共通の @ref SchemaTraits 実装（非有限 `NaN`/`Inf` を拒否）。 */
template <typename FloatT, TypeKind Kind> struct FloatSchemaTraits {
    static constexpr bool supported = true;
    static TypeRef describe(SchemaIr&) { return {Kind, false, {}, {}, {}}; }
    static nlohmann::json to_json(FloatT v) {
        if (!std::isfinite(v)) {
            throw RpcException(ErrorCode::ValidationError,
                               "非有限の浮動小数点数 (NaN / Infinity) は送信できません。");
        }
        return static_cast<double>(v);
    }
    static FloatT from_json(const nlohmann::json& j, std::string_view path) {
        if (!j.is_number()) {
            throw RpcException(ErrorCode::InvalidParams, std::string(path) + ": 数値が必要です。");
        }
        const double d = j.get<double>();
        if (!std::isfinite(d)) {
            throw RpcException(ErrorCode::InvalidParams,
                               std::string(path) + ": 非有限の数値は受理できません。");
        }
        const auto out = static_cast<FloatT>(d);
        if (!std::isfinite(out)) {
            throw RpcException(ErrorCode::InvalidParams,
                               std::string(path) + ": 浮動小数点型の範囲を超過しました。");
        }
        return out;
    }
};

/** @brief `float` 特殊化。 */
template <> struct SchemaTraits<float> : FloatSchemaTraits<float, TypeKind::Float> {};
/** @brief `double` 特殊化。 */
template <> struct SchemaTraits<double> : FloatSchemaTraits<double, TypeKind::Double> {};

/** @brief `std::optional<T>` の @ref SchemaTraits 特殊化。 */
template <Serializable T> struct SchemaTraits<std::optional<T>> {
    static constexpr bool supported = true;
    static TypeRef describe(SchemaIr& ir) {
        TypeRef ref = SchemaTraits<std::remove_cvref_t<T>>::describe(ir);
        ref.nullable = true;
        return ref;
    }
    static nlohmann::json to_json(const std::optional<T>& v) {
        return v.has_value() ? to_json_value(*v) : nlohmann::json(nullptr);
    }
    static std::optional<T> from_json(const nlohmann::json& j, std::string_view path) {
        if (j.is_null()) {
            return std::nullopt;
        }
        return from_json_value<T>(j, path);
    }
};

/** @brief `std::vector<T>` の @ref SchemaTraits 特殊化。 */
template <Serializable T> struct SchemaTraits<std::vector<T>> {
    static constexpr bool supported = true;
    static TypeRef describe(SchemaIr& ir) {
        TypeRef ref;
        ref.kind = TypeKind::List;
        ref.element.push_back(SchemaTraits<std::remove_cvref_t<T>>::describe(ir));
        return ref;
    }
    static nlohmann::json to_json(const std::vector<T>& v) {
        nlohmann::json arr = nlohmann::json::array();
        for (const T& item : v) {
            arr.push_back(to_json_value(item));
        }
        return arr;
    }
    static std::vector<T> from_json(const nlohmann::json& j, std::string_view path) {
        if (!j.is_array()) {
            throw RpcException(ErrorCode::InvalidParams,
                               std::string(path) + ": JSON 配列が必要です。");
        }
        std::vector<T> out;
        out.reserve(j.size());
        std::size_t idx = 0;
        for (const auto& el : j) {
            out.push_back(
                from_json_value<T>(el, std::string(path) + "[" + std::to_string(idx++) + "]"));
        }
        return out;
    }
};

/** @brief 文字列キー辞書共通の @ref SchemaTraits ヘルパーです。 */
template <typename MapT, typename ValT> struct StringMapSchemaTraits {
    static constexpr bool supported = true;
    static TypeRef describe(SchemaIr& ir) {
        TypeRef ref;
        ref.kind = TypeKind::Map;
        ref.value.push_back(SchemaTraits<std::remove_cvref_t<ValT>>::describe(ir));
        return ref;
    }
    static nlohmann::json to_json(const MapT& m) {
        nlohmann::json obj = nlohmann::json::object();
        for (const auto& [k, v] : m) {
            obj[k] = to_json_value(v);
        }
        return obj;
    }
    static MapT from_json(const nlohmann::json& j, std::string_view path) {
        if (!j.is_object()) {
            throw RpcException(ErrorCode::InvalidParams,
                               std::string(path) + ": JSON オブジェクトが必要です。");
        }
        MapT out;
        for (const auto& [k, v] : j.items()) {
            out.emplace(k, from_json_value<ValT>(v, std::string(path) + "." + k));
        }
        return out;
    }
};

/** @brief `std::map<std::string, T>` 特殊化。 */
template <Serializable T>
struct SchemaTraits<std::map<std::string, T>> : StringMapSchemaTraits<std::map<std::string, T>, T> {
};

/** @brief `std::unordered_map<std::string, T>` 特殊化。 */
template <Serializable T>
struct SchemaTraits<std::unordered_map<std::string, T>>
    : StringMapSchemaTraits<std::unordered_map<std::string, T>, T> {};

namespace detail {
/// @cond INTERNAL
template <typename U> constexpr bool is_field_optional_v = false;
template <typename U> constexpr bool is_field_optional_v<std::optional<U>> = true;
/// @endcond
} // namespace detail

/**
 * @brief 構造体フィールド記述ヘルパーです。
 * @tparam StructT 所有構造体。
 * @tparam MemberT メンバー型（ `Serializable` 必須）。
 */
template <typename StructT, Serializable MemberT> struct FieldDescriptor {
    /// @brief C++ フィールド名。
    std::string_view name;
    /// @brief JSON ワイヤ名。
    std::string_view wire_name;
    /// @brief メンバーポインタ。
    MemberT StructT::* ptr;
    /// @brief 説明文。
    std::string_view summary;
    /// @brief 省略時既定値を持つかどうか。
    bool has_default = false;
    /// @brief 省略時既定値。
    std::optional<MemberT> default_value;

    /**
     * @brief フィールドをスキーマ IR へ登録します。
     * @param ir 登録先 IR。
     * @param out 出力先フィールド一覧。
     */
    void append_schema(SchemaIr& ir, std::vector<FieldSchema>& out) const {
        FieldSchema fs;
        fs.name = std::string(name);
        fs.wire_name = std::string(wire_name);
        fs.type = describe_type<MemberT>(ir);
        fs.summary = std::string(summary);
        if (has_default && default_value.has_value()) {
            fs.has_default = true;
            fs.default_json = to_json_value(*default_value);
        }
        out.push_back(std::move(fs));
    }

    /**
     * @brief 構造体インスタンスの当該フィールドを JSON オブジェクトへ書き込みます。
     * @param obj 入力構造体。
     * @param out 出力先 JSON オブジェクト。
     */
    void write_json(const StructT& obj, nlohmann::json& out) const {
        out[std::string(wire_name)] = to_json_value(obj.*ptr);
    }

    /**
     * @brief JSON オブジェクトから当該フィールドを読み出して構造体へ設定します。
     * @param j 入力 JSON オブジェクト。
     * @param obj 出力先構造体。
     * @param path エラー報告パス。
     */
    void read_json(const nlohmann::json& j, StructT& obj, std::string_view path) const {
        const std::string key(wire_name);
        const auto it = j.find(key);
        if (it == j.end()) {
            if (has_default && default_value.has_value()) {
                obj.*ptr = *default_value;
                return;
            }
            if constexpr (std::is_default_constructible_v<MemberT>) {
                // optional<T> はキー省略時に nullopt として扱う。
                if (j.is_object() && nlohmann::json(nullptr).is_null()) {
                    if (detail::is_field_optional_v<MemberT>) {
                        obj.*ptr = MemberT{};
                        return;
                    }
                }
            }
            throw RpcException(ErrorCode::InvalidParams, std::string(path) + ": 必須フィールド '" +
                                                             key + "' が欠落しています。");
        }
        obj.*ptr = from_json_value<MemberT>(*it, std::string(path) + "." + key);
    }
};

/**
 * @brief 必須フィールド記述子を生成します。
 * @tparam StructT 所有構造体。
 * @tparam MemberT メンバー型。
 * @param name C++ フィールド名。
 * @param wire_name JSON ワイヤキー名。
 * @param ptr メンバーポインタ。
 * @param summary 説明文。
 * @return @ref FieldDescriptor インスタンス。
 */
template <typename StructT, Serializable MemberT>
FieldDescriptor<StructT, MemberT> make_field(std::string_view name, std::string_view wire_name,
                                             MemberT StructT::* ptr,
                                             std::string_view summary = "") {
    return {name, wire_name, ptr, summary, false, std::nullopt};
}

/**
 * @brief 既定値付き省略可能フィールド記述子を生成します。
 * @tparam StructT 所有構造体。
 * @tparam MemberT メンバー型。
 * @param name C++ フィールド名。
 * @param wire_name JSON ワイヤキー名。
 * @param ptr メンバーポインタ。
 * @param default_val 既定値。
 * @param summary 説明文。
 * @return @ref FieldDescriptor インスタンス。
 */
template <typename StructT, Serializable MemberT>
FieldDescriptor<StructT, MemberT>
make_field_default(std::string_view name, std::string_view wire_name, MemberT StructT::* ptr,
                   MemberT default_val, std::string_view summary = "") {
    return {name, wire_name, ptr, summary, true, std::move(default_val)};
}

} // namespace vivarium

/**
 * @brief 構造体フィールドを登録する補助マクロ（必須フィールド）。
 * @param Type 構造体型。
 * @param Member メンバー名。
 * @param WireName JSON ワイヤキー名。
 * @param Summary 説明文。
 */
#define VIVARIUM_FIELD(Type, Member, WireName, Summary)                                            \
    ::vivarium::make_field(#Member, WireName, &Type::Member, Summary)

/**
 * @brief 構造体フィールドを登録する補助マクロ（既定値付き）。
 * @param Type 構造体型。
 * @param Member メンバー名。
 * @param WireName JSON ワイヤキー名。
 * @param DefaultVal 既定値。
 * @param Summary 説明文。
 */
#define VIVARIUM_FIELD_DEFAULT(Type, Member, WireName, DefaultVal, Summary)                        \
    ::vivarium::make_field_default(#Member, WireName, &Type::Member, DefaultVal, Summary)

/**
 * @brief `enum class` を @ref vivarium::SchemaTraits に登録します。
 * @param EnumType 対象列挙型（完全修飾可）。
 * @param SchemaId Python / スキーマ IR 上の型名。
 * @param Summary 説明文。
 * @param ... `{EnumType::Member, "member_name", "wire_name", "summary"}` の並び。
 */
#define VIVARIUM_REGISTER_ENUM(EnumType, SchemaId, Summary, ...)                                   \
    template <> struct vivarium::SchemaTraits<EnumType> {                                          \
        static constexpr bool supported = true;                                                    \
        struct Entry {                                                                             \
            EnumType value;                                                                        \
            const char* name;                                                                      \
            const char* wire;                                                                      \
            const char* summary;                                                                   \
        };                                                                                         \
        static const std::vector<Entry>& entries() {                                               \
            static const std::vector<Entry> kEntries = {__VA_ARGS__};                              \
            return kEntries;                                                                       \
        }                                                                                          \
        static ::vivarium::TypeRef describe(::vivarium::SchemaIr& ir) {                            \
            ::vivarium::EnumSchema schema;                                                         \
            schema.id = SchemaId;                                                                  \
            schema.summary = Summary;                                                              \
            for (const auto& e : entries()) {                                                      \
                schema.members.push_back({e.name, e.wire, e.summary});                             \
            }                                                                                      \
            ir.register_enum(std::move(schema));                                                   \
            return {::vivarium::TypeKind::Enum, false, SchemaId, {}, {}};                          \
        }                                                                                          \
        static nlohmann::json to_json(EnumType v) {                                                \
            for (const auto& e : entries()) {                                                      \
                if (e.value == v) {                                                                \
                    return std::string(e.wire);                                                    \
                }                                                                                  \
            }                                                                                      \
            throw ::vivarium::RpcException(::vivarium::ErrorCode::ValidationError,                 \
                                           "未定義の列挙値です: " SchemaId);                       \
        }                                                                                          \
        static EnumType from_json(const nlohmann::json& j, std::string_view path) {                \
            if (!j.is_string()) {                                                                  \
                throw ::vivarium::RpcException(::vivarium::ErrorCode::InvalidParams,               \
                                               std::string(path) + ": 列挙値文字列が必要です。");  \
            }                                                                                      \
            const std::string s = j.get<std::string>();                                            \
            for (const auto& e : entries()) {                                                      \
                if (s == e.wire) {                                                                 \
                    return e.value;                                                                \
                }                                                                                  \
            }                                                                                      \
            throw ::vivarium::RpcException(::vivarium::ErrorCode::InvalidParams,                   \
                                           std::string(path) + ": 未知の列挙値 '" + s +            \
                                               "' です。");                                        \
        }                                                                                          \
    }

/**
 * @brief フィールド付き構造体を @ref vivarium::SchemaTraits に登録します。
 * @param StructType 対象構造体。
 * @param SchemaId Python / スキーマ IR 上の型名。
 * @param Summary 説明文。
 * @param ... `VIVARIUM_FIELD(...)` / `VIVARIUM_FIELD_DEFAULT(...)` の並び。
 */
#define VIVARIUM_REGISTER_STRUCT(StructType, SchemaId, Summary, ...)                               \
    template <> struct vivarium::SchemaTraits<StructType> {                                        \
        static constexpr bool supported = true;                                                    \
        static const auto& fields() {                                                              \
            static const auto kFields = std::make_tuple(__VA_ARGS__);                              \
            return kFields;                                                                        \
        }                                                                                          \
        static ::vivarium::TypeRef describe(::vivarium::SchemaIr& ir) {                            \
            ::vivarium::StructSchema schema;                                                       \
            schema.id = SchemaId;                                                                  \
            schema.summary = Summary;                                                              \
            std::apply([&](const auto&... f) { (f.append_schema(ir, schema.fields), ...); },       \
                       fields());                                                                  \
            ir.register_struct(std::move(schema));                                                 \
            return {::vivarium::TypeKind::Struct, false, SchemaId, {}, {}};                        \
        }                                                                                          \
        static nlohmann::json to_json(const StructType& obj) {                                     \
            nlohmann::json out = nlohmann::json::object();                                         \
            std::apply([&](const auto&... f) { (f.write_json(obj, out), ...); }, fields());        \
            return out;                                                                            \
        }                                                                                          \
        static StructType from_json(const nlohmann::json& j, std::string_view path) {              \
            if (!j.is_object()) {                                                                  \
                throw ::vivarium::RpcException(::vivarium::ErrorCode::InvalidParams,               \
                                               std::string(path) +                                 \
                                                   ": JSON オブジェクトが必要です。");             \
            }                                                                                      \
            StructType obj{};                                                                      \
            std::apply([&](const auto&... f) { (f.read_json(j, obj, path), ...); }, fields());     \
            return obj;                                                                            \
        }                                                                                          \
    }

/**
 * @brief 空のマーカー構造体（例: 空ドメインエラーバリアント）を @ref vivarium::SchemaTraits
 * に登録します。
 * @param StructType 対象空構造体。
 * @param SchemaId Python / スキーマ IR 上の型名。
 * @param Summary 説明文。
 */
#define VIVARIUM_REGISTER_EMPTY_STRUCT(StructType, SchemaId, Summary)                              \
    template <> struct vivarium::SchemaTraits<StructType> {                                        \
        static constexpr bool supported = true;                                                    \
        static ::vivarium::TypeRef describe(::vivarium::SchemaIr& ir) {                            \
            ::vivarium::StructSchema schema;                                                       \
            schema.id = SchemaId;                                                                  \
            schema.summary = Summary;                                                              \
            schema.is_empty = true;                                                                \
            ir.register_struct(std::move(schema));                                                 \
            return {::vivarium::TypeKind::Struct, false, SchemaId, {}, {}};                        \
        }                                                                                          \
        static nlohmann::json to_json(const StructType&) { return nlohmann::json::object(); }      \
        static StructType from_json(const nlohmann::json& j, std::string_view path) {              \
            if (!j.is_object()) {                                                                  \
                throw ::vivarium::RpcException(::vivarium::ErrorCode::InvalidParams,               \
                                               std::string(path) +                                 \
                                                   ": JSON オブジェクトが必要です。");             \
            }                                                                                      \
            return StructType{};                                                                   \
        }                                                                                          \
    }

/**
 * @brief 判別共用体バリアント定義ヘルパー（ @ref VIVARIUM_REGISTER_UNION 内部用）。
 * @param Tag 判別子タグ文字列。
 * @param VariantType バリアント構造体型。
 */
#define VIVARIUM_VARIANT(Tag, VariantType)                                                         \
    ::vivarium::UnionVariantDescriptor<VariantType> {                                              \
        Tag                                                                                        \
    }

namespace vivarium {

/**
 * @brief 判別共用体バリアントのタグと型を結ぶメタ記述子です。
 * @tparam T バリアント構造体（ `Serializable` 必須）。
 */
template <Serializable T> struct UnionVariantDescriptor {
    /// @brief 判別子タグ文字列。
    const char* tag;
    /// @brief バリアント型エイリアス。
    using type = T;
};

} // namespace vivarium

/**
 * @brief `std::variant<...>` を判別共用体として @ref vivarium::SchemaTraits に登録します。
 * @param UnionType `std::variant<...>` 型別名。
 * @param SchemaId Python / スキーマ IR 上の型名。
 * @param Discriminator 判別子 JSON キー名（例: `"kind"`）。
 * @param Summary 説明文。
 * @param ... `VIVARIUM_VARIANT("tag", VariantType)` の並び。
 */
#define VIVARIUM_REGISTER_UNION(UnionType, SchemaId, Discriminator, Summary, ...)                  \
    template <> struct vivarium::SchemaTraits<UnionType> {                                         \
        static constexpr bool supported = true;                                                    \
        static const auto& variants() {                                                            \
            static const auto kVars = std::make_tuple(__VA_ARGS__);                                \
            return kVars;                                                                          \
        }                                                                                          \
        static ::vivarium::TypeRef describe(::vivarium::SchemaIr& ir) {                            \
            ::vivarium::UnionSchema schema;                                                        \
            schema.id = SchemaId;                                                                  \
            schema.discriminator = Discriminator;                                                  \
            schema.summary = Summary;                                                              \
            std::apply(                                                                            \
                [&](const auto&... vd) {                                                           \
                    (                                                                              \
                        [&]() {                                                                    \
                            using VT = typename std::decay_t<decltype(vd)>::type;                  \
                            const ::vivarium::TypeRef ref = ::vivarium::describe_type<VT>(ir);     \
                            schema.variants.push_back(                                             \
                                {vd.tag, ref.named_id,                                             \
                                 ::vivarium::to_pascal_case(std::string(SchemaId) + "_" +          \
                                                            ref.named_id)});                       \
                        }(),                                                                       \
                        ...);                                                                      \
                },                                                                                 \
                variants());                                                                       \
            ir.register_union(std::move(schema));                                                  \
            return {::vivarium::TypeKind::Union, false, SchemaId, {}, {}};                         \
        }                                                                                          \
        static nlohmann::json to_json(const UnionType& val) {                                      \
            nlohmann::json out = nlohmann::json::object();                                         \
            bool matched = false;                                                                  \
            std::apply(                                                                            \
                [&](const auto&... vd) {                                                           \
                    (                                                                              \
                        [&]() {                                                                    \
                            using VT = typename std::decay_t<decltype(vd)>::type;                  \
                            if (!matched && std::holds_alternative<VT>(val)) {                     \
                                out = ::vivarium::to_json_value(std::get<VT>(val));                \
                                out[Discriminator] = vd.tag;                                       \
                                matched = true;                                                    \
                            }                                                                      \
                        }(),                                                                       \
                        ...);                                                                      \
                },                                                                                 \
                variants());                                                                       \
            if (!matched) {                                                                        \
                throw ::vivarium::RpcException(::vivarium::ErrorCode::ValidationError,             \
                                               "未登録の判別共用体バリアントです: " SchemaId);     \
            }                                                                                      \
            return out;                                                                            \
        }                                                                                          \
        static UnionType from_json(const nlohmann::json& j, std::string_view path) {               \
            if (!j.is_object()) {                                                                  \
                throw ::vivarium::RpcException(::vivarium::ErrorCode::InvalidParams,               \
                                               std::string(path) +                                 \
                                                   ": JSON オブジェクトが必要です。");             \
            }                                                                                      \
            const auto dit = j.find(Discriminator);                                                \
            if (dit == j.end() || !dit->is_string()) {                                             \
                throw ::vivarium::RpcException(::vivarium::ErrorCode::InvalidParams,               \
                                               std::string(path) + ": 判別子 '" Discriminator      \
                                                                   "' が欠落しています。");        \
            }                                                                                      \
            const std::string tag = dit->get<std::string>();                                       \
            std::optional<UnionType> result;                                                       \
            std::apply(                                                                            \
                [&](const auto&... vd) {                                                           \
                    (                                                                              \
                        [&]() {                                                                    \
                            using VT = typename std::decay_t<decltype(vd)>::type;                  \
                            if (!result.has_value() && tag == vd.tag) {                            \
                                result.emplace(::vivarium::from_json_value<VT>(j, path));          \
                            }                                                                      \
                        }(),                                                                       \
                        ...);                                                                      \
                },                                                                                 \
                variants());                                                                       \
            if (!result.has_value()) {                                                             \
                throw ::vivarium::RpcException(::vivarium::ErrorCode::InvalidParams,               \
                                               std::string(path) + ": 未知の判別子 '" + tag +      \
                                                   "' です。");                                    \
            }                                                                                      \
            return std::move(*result);                                                             \
        }                                                                                          \
    }
