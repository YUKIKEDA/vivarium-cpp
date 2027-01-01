/**
 * @file contract.hpp
 * @brief 単一情報源の契約ビルダー @ref vivarium::Contract
 * 、引数メタデータ、型安全ディスパッチャを定義します。
 */
#pragma once

#include "vivarium/context.hpp"
#include "vivarium/errors.hpp"
#include "vivarium/export.hpp"
#include "vivarium/schema.hpp"

#include <concepts>
#include <cstddef>
#include <functional>
#include <nlohmann/json.hpp>
#include <optional>
#include <stop_token>
#include <string>
#include <string_view>
#include <tuple>
#include <type_traits>
#include <utility>
#include <vector>

namespace vivarium {

/**
 * @brief @ref Contract のメタデータ設定です。
 */
struct ContractOptions {
    /// @brief 環境変数接頭辞（空時は `package_name` の大文字化）。
    std::string env_prefix;
    /// @brief ディスカバリ用アプリフォルダ名（空時は `package_name` の PascalCase）。
    std::string app_folder;
};

/**
 * @brief RPC メソッドの説明文を指定するオプションタグです。
 */
struct Doc {
    /// @brief 説明文文字列。
    std::string text;

    /**
     * @brief 説明文を指定して構築します。
     * @param summary メソッド要約。
     */
    explicit Doc(std::string summary) : text(std::move(summary)) {}
};

/**
 * @brief RPC メソッドが送出する型付きドメインエラー型を宣言するタグです。
 * @tparam TError `Serializable` を満たすエラー型。
 */
template <Serializable TError> struct Throws {
    /// @brief 宣言エラー型エイリアス。
    using error_type = TError;
};

/**
 * @brief RPC メソッドのワイヤー引数メタデータ（任意で省略可能既定値付き）です。
 * @tparam T 引数型（ `Serializable` 必須）。
 */
template <Serializable T = std::string> struct Arg {
    /// @brief 引数型エイリアス。
    using value_type = T;
    /// @brief 引数名 / ワイヤキー名。
    std::string name;
    /// @brief 省略時既定値。
    std::optional<T> default_value;
    /// @brief 引数説明文。
    std::string summary;

    /**
     * @brief 必須引数メタデータを構築します。
     * @param arg_name ワイヤ引数名。
     * @param doc 任意の説明文。
     */
    explicit Arg(std::string arg_name, std::string doc = {})
        : name(std::move(arg_name)), summary(std::move(doc)) {}

    /**
     * @brief 既定値付き省略可能引数メタデータを構築します。
     * @param arg_name ワイヤ引数名。
     * @param def 省略時既定値。
     * @param doc 任意の説明文。
     */
    Arg(std::string arg_name, T def, std::string doc)
        : name(std::move(arg_name)), default_value(std::move(def)), summary(std::move(doc)) {}
};

/**
 * @brief 登録済み RPC メソッドの内部ディスパッチ記述子です。
 */
struct MethodDescriptor {
    /// @brief ワイヤメソッド名。
    std::string wire_name;
    /// @brief 読み取り専用クエリかどうか。
    bool is_query = false;
    /// @brief 型消去された実行関数。
    std::function<nlohmann::json(RequestContext&, const nlohmann::json&)> invoke;
};

namespace detail {
/// @cond INTERNAL

/** @brief 自動注入される特殊パラメータ種別判定。 */
template <typename T>
constexpr bool is_context_param_v = std::is_same_v<std::remove_cvref_t<T>, RequestContext>;

/** @brief `std::stop_token` 注入判定。 */
template <typename T>
constexpr bool is_stop_token_param_v = std::is_same_v<std::remove_cvref_t<T>, std::stop_token>;

/** @brief `ProgressReporter` 注入判定。 */
template <typename T>
constexpr bool is_progress_param_v = std::is_same_v<std::remove_cvref_t<T>, ProgressReporter>;

/** @brief 任意位置の自動注入パラメータかどうか。 */
template <typename T>
constexpr bool is_special_param_v =
    is_context_param_v<T> || is_stop_token_param_v<T> || is_progress_param_v<T>;

/** @brief `std::optional<U>` 判定。 */
template <typename T> constexpr bool is_std_optional_v = false;
template <typename U> constexpr bool is_std_optional_v<std::optional<U>> = true;

/** @brief 関数シグネチャ抽出器（ラムダ・関数ポインタ・ファンクタ対応）。 */
template <typename T>
struct CallableTraits : CallableTraits<decltype(&std::remove_cvref_t<T>::operator())> {};

template <typename R, typename... Args> struct CallableTraits<R (*)(Args...)> {
    using return_type = R;
    using args_tuple = std::tuple<Args...>;
};

template <typename C, typename R, typename... Args> struct CallableTraits<R (C::*)(Args...) const> {
    using return_type = R;
    using args_tuple = std::tuple<Args...>;
};

template <typename C, typename R, typename... Args> struct CallableTraits<R (C::*)(Args...)> {
    using return_type = R;
    using args_tuple = std::tuple<Args...>;
};

template <typename T> struct IsArgSpec : std::false_type {};
template <Serializable T> struct IsArgSpec<Arg<T>> : std::true_type {};

template <typename T> struct IsThrowsSpec : std::false_type {};
template <Serializable T> struct IsThrowsSpec<Throws<T>> : std::true_type {};

/** @brief `args_tuple` から特殊パラメータを除いたワイヤ引数型タプルを生成する。 */
template <typename Tuple> struct FilterWireArgs;

template <> struct FilterWireArgs<std::tuple<>> {
    using type = std::tuple<>;
};

template <typename Head, typename... Tail> struct FilterWireArgs<std::tuple<Head, Tail...>> {
    using rest = typename FilterWireArgs<std::tuple<Tail...>>::type;
    using type = std::conditional_t<is_special_param_v<Head>, rest,
                                    decltype(std::tuple_cat(
                                        std::declval<std::tuple<std::remove_cvref_t<Head>>>(),
                                        std::declval<rest>()))>;
};

/** @brief ワイヤ引数型タプルの全要素が `Serializable` を満たすか検証する。 */
template <typename Tuple> struct AllSerializable : std::false_type {};

template <typename... Ts>
struct AllSerializable<std::tuple<Ts...>> : std::bool_constant<(Serializable<Ts> && ...)> {};

/** @brief 単一 `Arg<T>` から `ParamSchema` を構築する。 */
template <typename WireT, typename ArgSpec>
ParamSchema build_param_schema(SchemaIr& ir, const ArgSpec& spec) {
    ParamSchema ps;
    ps.name = spec.name;
    ps.wire_name = to_camel_case(spec.name);
    ps.type = describe_type<WireT>(ir);
    ps.summary = spec.summary;
    if constexpr (IsArgSpec<std::remove_cvref_t<ArgSpec>>::value) {
        if (spec.default_value.has_value()) {
            ps.has_default = true;
            ps.default_json = to_json_value(static_cast<WireT>(*spec.default_value));
            ir.validate_default_value(ps.type, ps.default_json, ps.name);
        }
    }
    return ps;
}

/** @brief JSON オブジェクトから単一ワイヤ引数をデコードする。 */
template <typename WireT, typename ArgSpec>
WireT decode_wire_arg(const nlohmann::json& params, const ArgSpec& spec,
                      std::string_view wire_name) {
    const std::string key = to_camel_case(spec.name);
    const auto it = params.find(key);
    if (it == params.end()) {
        if constexpr (IsArgSpec<std::remove_cvref_t<ArgSpec>>::value) {
            if (spec.default_value.has_value()) {
                return static_cast<WireT>(*spec.default_value);
            }
        }
        if constexpr (is_std_optional_v<WireT>) {
            return WireT{};
        }
        throw RpcException(ErrorCode::InvalidParams, "メソッド '" + std::string(wire_name) +
                                                         "': 必須パラメータ '" + key +
                                                         "' が指定されていません。");
    }
    return from_json_value<WireT>(*it, std::string(wire_name) + "." + key);
}

/** @brief 関数引数タプルを特殊パラメータ＋ワイヤ引数から組み立てて呼び出す。 */
template <typename ParamT, typename WireArgsTuple, typename ArgSpecsTuple, std::size_t... WireIdx>
std::conditional_t<is_context_param_v<ParamT>, RequestContext&, std::remove_cvref_t<ParamT>>
resolve_one_param(RequestContext& ctx, const nlohmann::json& params, const ArgSpecsTuple& arg_specs,
                  std::string_view wire_name, std::size_t& wire_cursor,
                  std::index_sequence<WireIdx...>) {
    if constexpr (is_context_param_v<ParamT>) {
        return ctx;
    } else if constexpr (is_stop_token_param_v<ParamT>) {
        return ctx.stop_token();
    } else if constexpr (is_progress_param_v<ParamT>) {
        return ctx.progress();
    } else {
        const std::size_t current = wire_cursor++;
        std::remove_cvref_t<ParamT> result{};
        bool done = false;
        (
            [&]() {
                using WT = std::tuple_element_t<WireIdx, WireArgsTuple>;
                if constexpr (std::is_same_v<std::remove_cvref_t<ParamT>, WT>) {
                    if (!done && WireIdx == current) {
                        result =
                            decode_wire_arg<WT>(params, std::get<WireIdx>(arg_specs), wire_name);
                        done = true;
                    }
                }
            }(),
            ...);
        return result;
    }
}

template <typename Fn, typename FullArgsTuple, typename WireArgsTuple, typename ArgSpecsTuple,
          std::size_t... FullIdx>
decltype(auto) invoke_with_injection_impl(Fn& fn, RequestContext& ctx, const nlohmann::json& params,
                                          const ArgSpecsTuple& arg_specs,
                                          std::string_view wire_name,
                                          std::index_sequence<FullIdx...>) {
    constexpr std::size_t kWireCount = std::tuple_size_v<WireArgsTuple>;
    std::size_t wire_cursor = 0;
    (void)wire_cursor;
    (void)wire_name;
    // 左から右へ確実に評価されるよう tuple を使用して引数を展開する。
    std::tuple<std::conditional_t<
        is_context_param_v<std::tuple_element_t<FullIdx, FullArgsTuple>>, RequestContext&,
        std::remove_cvref_t<std::tuple_element_t<FullIdx, FullArgsTuple>>>...>
        resolved{resolve_one_param<std::tuple_element_t<FullIdx, FullArgsTuple>, WireArgsTuple>(
            ctx, params, arg_specs, wire_name, wire_cursor,
            std::make_index_sequence<kWireCount>{})...};
    return std::apply(fn, resolved);
}

template <typename OptTuple> std::string extract_doc_text(const OptTuple& opts) {
    std::string result;
    std::apply(
        [&](const auto&... items) {
            (
                [&]() {
                    if constexpr (std::is_same_v<std::remove_cvref_t<decltype(items)>, Doc>) {
                        result = items.text;
                    }
                }(),
                ...);
        },
        opts);
    return result;
}

template <typename OptTuple> auto extract_arg_specs(const OptTuple& opts) {
    return std::apply(
        [](const auto&... items) {
            return std::tuple_cat([&]() {
                if constexpr (IsArgSpec<std::remove_cvref_t<decltype(items)>>::value) {
                    return std::make_tuple(items);
                } else {
                    return std::tuple<>{};
                }
            }()...);
        },
        opts);
}

template <typename... Ts> struct FirstThrows {
    using type = void;
};
template <typename Head, typename... Tail> struct FirstThrows<Head, Tail...> {
    using type = typename FirstThrows<Tail...>::type;
};
template <Serializable E, typename... Tail> struct FirstThrows<Throws<E>, Tail...> {
    using type = E;
};

/// @endcond
} // namespace detail

/**
 * @brief C++23 契約（RPC メソッド・イベント・スキーマ IR・Python SDK
 * 生成）をまとめる単一情報源クラスです。
 */
class Contract {
  public:
    /**
     * @brief パッケージ名と任意オプションを指定して契約を構築します。
     * @param package_name 生成 Python パッケージ名（`snake_case`）。
     * @param options 環境変数接頭辞・アプリフォルダ設定。
     * @throws VivariumException メタデータが不正な場合。
     */
    VIVARIUM_API explicit Contract(std::string package_name, ContractOptions options = {});

    /**
     * @brief 読み取り専用クエリ RPC メソッドを登録します。
     * @tparam Fn 関数・ラムダ型（戻り値は `void` 以外かつ `Serializable` ）。
     * @tparam Opts @ref Arg / @ref Doc / @ref Throws の並び。
     * @param wire_name ワイヤ名（例: `"math.add"`）。
     * @param fn ハンドラ実装。
     * @param opts 引数メタデータ・説明文・ドメインエラー宣言。
     * @return メソッドチェーン用の自身参照。
     */
    template <typename Fn, typename... Opts>
    Contract& query(std::string wire_name, Fn&& fn, Opts&&... opts) {
        using Traits = detail::CallableTraits<std::remove_cvref_t<Fn>>;
        static_assert(!std::is_void_v<typename Traits::return_type>,
                      "query() は値を返す必要があります（void は不可）。");
        return add_method<true>(std::move(wire_name), std::forward<Fn>(fn),
                                std::forward<Opts>(opts)...);
    }

    /**
     * @brief 書き込み系コマンド RPC メソッドを登録します。
     * @tparam Fn 関数・ラムダ型（戻り値は `void` または `Serializable` ）。
     * @tparam Opts @ref Arg / @ref Doc / @ref Throws の並び。
     * @param wire_name ワイヤ名（例: `"note.add"`）。
     * @param fn ハンドラ実装。
     * @param opts 引数メタデータ・説明文・ドメインエラー宣言。
     * @return メソッドチェーン用の自身参照。
     */
    template <typename Fn, typename... Opts>
    Contract& command(std::string wire_name, Fn&& fn, Opts&&... opts) {
        return add_method<false>(std::move(wire_name), std::forward<Fn>(fn),
                                 std::forward<Opts>(opts)...);
    }

    /**
     * @brief 型付きブロードキャストイベントを登録します。
     * @tparam TPayload イベントペイロード型（ `Serializable` 必須）。
     * @param topic トピック名（例: `"note.added"`）。
     * @param summary 説明文。
     * @return メソッドチェーン用の自身参照。
     */
    template <Serializable TPayload> Contract& event(std::string topic, std::string summary = {}) {
        EventSchema ev;
        ev.topic = std::move(topic);
        ev.payload_type = describe_type<TPayload>(schema_);
        ev.summary = std::move(summary);
        register_event_schema(std::move(ev));
        return *this;
    }

    /**
     * @brief 契約スキーマ IR を最終検証して取得します。
     * @return 検証済み @ref SchemaIr 参照。
     */
    [[nodiscard]] const SchemaIr& schema() const {
        schema_.validate_all();
        return schema_;
    }

    /**
     * @brief 登録済み RPC メソッド記述子一覧を取得します。
     * @return メソッド記述子配列参照。
     */
    [[nodiscard]] const std::vector<MethodDescriptor>& methods() const noexcept { return methods_; }

    /**
     * @brief 契約パッケージ名を取得します。
     * @return パッケージ名。
     */
    [[nodiscard]] const std::string& package_name() const noexcept { return schema_.package_name; }

    /**
     * @brief 契約全体の Python `__init__.py` ソース文字列を生成します。
     * @return 生成 Python ソース文字列（UTF-8 / LF）。
     */
    [[nodiscard]] VIVARIUM_API std::string emit_python_sdk_init() const;

    /**
     * @brief 外部 PyPI 依存ゼロの Python 3.11+ ゲスト SDK
     * パッケージ一式を指定ディレクトリへ出力します。
     * @param output_directory 出力先親ディレクトリ（`<output_directory>/<package_name>/`
     * が作成されます）。
     */
    VIVARIUM_API void export_python_sdk(const std::string& output_directory) const;

  private:
    VIVARIUM_API void register_method_schema(MethodSchema ms, MethodDescriptor md);
    VIVARIUM_API void register_event_schema(EventSchema ev);

    template <bool IsQuery, typename Fn, typename... Opts>
    Contract& add_method(std::string wire_name, Fn&& fn, Opts&&... opts) {
        using FnType = std::decay_t<Fn>;
        using Traits = detail::CallableTraits<FnType>;
        using FullArgs = typename Traits::args_tuple;
        using WireArgs = typename detail::FilterWireArgs<FullArgs>::type;
        using RetT = typename Traits::return_type;
        using ThrowsT = typename detail::FirstThrows<std::remove_cvref_t<Opts>...>::type;

        static_assert(
            detail::AllSerializable<WireArgs>::value,
            "RPC ハンドラの全ワイヤ引数は vivarium::Serializable を満たす必要があります。");
        static_assert(
            std::is_void_v<RetT> || Serializable<RetT>,
            "RPC ハンドラの戻り値は void または vivarium::Serializable を満たす必要があります。");

        auto opt_tuple = std::make_tuple(std::forward<Opts>(opts)...);
        auto arg_specs = detail::extract_arg_specs(opt_tuple);
        constexpr std::size_t kWireCount = std::tuple_size_v<WireArgs>;
        static_assert(std::tuple_size_v<decltype(arg_specs)> == kWireCount,
                      "vivarium::Arg(...) の個数がハンドラのワイヤ引数数と一致していません。");

        MethodSchema ms;
        ms.wire_name = wire_name;
        ms.is_query = IsQuery;
        ms.summary = detail::extract_doc_text(opt_tuple);
        if constexpr (!std::is_void_v<RetT>) {
            ms.return_type = describe_type<RetT>(schema_);
        }
        if constexpr (!std::is_void_v<ThrowsT>) {
            const TypeRef err_ref = describe_type<ThrowsT>(schema_);
            if (err_ref.kind != TypeKind::Struct && err_ref.kind != TypeKind::Union) {
                throw VivariumException("Throws<T> には構造体または判別共用体を指定してください: " +
                                        wire_name);
            }
            ms.throws_type_id = err_ref.named_id;
        }
        populate_param_schemas<WireArgs>(ms.params, arg_specs,
                                         std::make_index_sequence<kWireCount>{});

        FnType handler(std::forward<Fn>(fn));
        MethodDescriptor md;
        md.wire_name = wire_name;
        md.is_query = IsQuery;
        md.invoke = [handler = std::move(handler), arg_specs = std::move(arg_specs),
                     wire_name](RequestContext& ctx,
                                const nlohmann::json& params) mutable -> nlohmann::json {
            if (!params.is_object()) {
                throw RpcException(ErrorCode::InvalidParams,
                                   "RPC params には JSON オブジェクトが必要です。");
            }
            auto call_impl = [&]() -> nlohmann::json {
                if constexpr (std::is_void_v<RetT>) {
                    detail::invoke_with_injection_impl<FnType, FullArgs, WireArgs>(
                        handler, ctx, params, arg_specs, wire_name,
                        std::make_index_sequence<std::tuple_size_v<FullArgs>>{});
                    return nullptr;
                } else {
                    auto ret = detail::invoke_with_injection_impl<FnType, FullArgs, WireArgs>(
                        handler, ctx, params, arg_specs, wire_name,
                        std::make_index_sequence<std::tuple_size_v<FullArgs>>{});
                    return to_json_value(ret);
                }
            };

            if constexpr (!std::is_void_v<ThrowsT>) {
                try {
                    return call_impl();
                } catch (const DomainException<ThrowsT>& ex) {
                    throw RpcException(ErrorCode::ValidationError, ex.error_message(),
                                       to_json_value(ex.detail()));
                }
            } else {
                return call_impl();
            }
        };

        register_method_schema(std::move(ms), std::move(md));
        return *this;
    }

    template <typename WireArgsTuple, typename ArgSpecsTuple, std::size_t... Idx>
    void populate_param_schemas(std::vector<ParamSchema>& out, const ArgSpecsTuple& specs,
                                std::index_sequence<Idx...>) {
        (out.push_back(detail::build_param_schema<std::tuple_element_t<Idx, WireArgsTuple>>(
             schema_, std::get<Idx>(specs))),
         ...);
    }

    /// @brief 単一情報源スキーマ IR。
    SchemaIr schema_;
    /// @brief 実行ディスパッチ記述子一覧。
    std::vector<MethodDescriptor> methods_;
};

} // namespace vivarium
