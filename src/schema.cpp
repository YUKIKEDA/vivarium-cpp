/**
 * @file schema.cpp
 * @brief Base64 厳密コーデック、命名変換、および @ref vivarium::SchemaIr 検証実装です。
 */
#include "vivarium/schema.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <cmath>
#include <unordered_set>

namespace vivarium {

namespace {

constexpr char kBase64Alphabet[] =
    "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

int base64_char_value(char ch) noexcept {
    if (ch >= 'A' && ch <= 'Z')
        return ch - 'A';
    if (ch >= 'a' && ch <= 'z')
        return ch - 'a' + 26;
    if (ch >= '0' && ch <= '9')
        return ch - '0' + 52;
    if (ch == '+')
        return 62;
    if (ch == '/')
        return 63;
    return -1;
}

bool is_ascii_ident(std::string_view s) {
    if (s.empty()) {
        return false;
    }
    const auto first = static_cast<unsigned char>(s.front());
    if (!((first >= 'a' && first <= 'z') || (first >= 'A' && first <= 'Z') || first == '_')) {
        return false;
    }
    for (unsigned char c : s) {
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
              c == '_')) {
            return false;
        }
    }
    return true;
}

bool is_dotted_ident(std::string_view s, bool allow_multi_dot) {
    if (s.empty()) {
        return false;
    }
    std::size_t pos = 0;
    int parts = 0;
    while (pos <= s.size()) {
        const std::size_t dot = s.find('.', pos);
        const std::string_view seg =
            dot == std::string_view::npos ? s.substr(pos) : s.substr(pos, dot - pos);
        if (!is_ascii_ident(seg)) {
            return false;
        }
        ++parts;
        if (dot == std::string_view::npos) {
            break;
        }
        pos = dot + 1;
    }
    return allow_multi_dot ? (parts >= 1) : (parts == 1 || parts == 2);
}

std::string escape_py_ident_for_check(std::string_view raw, bool is_param) {
    static const std::unordered_set<std::string_view> kKeywords = {
        "False",   "None",     "True",     "and",    "as",   "assert", "async",  "await",
        "break",   "class",    "continue", "def",    "del",  "elif",   "else",   "except",
        "finally", "for",      "from",     "global", "if",   "import", "in",     "is",
        "lambda",  "nonlocal", "not",      "or",     "pass", "raise",  "return", "try",
        "while",   "with",     "yield",    "match",  "case", "type",
    };
    static const std::unordered_set<std::string_view> kClassReserved = {
        "self", "cls", "_viv_raw", "to_wire", "from_wire", "__slots__",
    };
    static const std::unordered_set<std::string_view> kParamReserved = {
        "timeout", "on_progress", "_viv_params", "_viv_res", "bool", "int",
        "float",   "str",         "bytes",       "list",     "dict", "tuple",
        "object",  "isinstance",  "base64",      "cast",
    };
    std::string s = raw.empty() ? std::string("value") : std::string(raw);
    if (std::isdigit(static_cast<unsigned char>(s[0]))) {
        s.insert(s.begin(), '_');
    }
    if (s.starts_with("_viv_")) {
        s.insert(s.begin(), 'v');
    }
    if (kKeywords.contains(s) || kClassReserved.contains(s)) {
        s.push_back('_');
    }
    if (is_param && kParamReserved.contains(s)) {
        s.push_back('_');
    }
    return s;
}

bool is_valid_wire_name(std::string_view wire_name) {
    if (wire_name.empty() || wire_name.starts_with("rpc.") || wire_name.starts_with("$/")) {
        return false;
    }
    return is_dotted_ident(wire_name, /*allow_multi_dot=*/false);
}

bool is_reserved_client_member(std::string_view name) {
    static const std::unordered_set<std::string_view> kReserved = {
        "_conn",
        "ping",
        "transaction",
        "alloc_blob",
        "alloc_tensor",
        "open_blob",
        "open_tensor",
        "add_event_listener",
        "remove_event_listener",
        "poll_event",
        "close",
    };
    return kReserved.contains(name);
}

nlohmann::json type_ref_to_json(const TypeRef& ref) {
    nlohmann::json j = {
        {"kind", static_cast<int>(ref.kind)},
        {"nullable", ref.nullable},
    };
    if (!ref.named_id.empty()) {
        j["namedId"] = ref.named_id;
    }
    if (!ref.element.empty()) {
        j["element"] = type_ref_to_json(ref.element.front());
    }
    if (!ref.value.empty()) {
        j["value"] = type_ref_to_json(ref.value.front());
    }
    return j;
}

} // namespace

std::string base64_encode(const std::vector<std::uint8_t>& bytes) {
    std::string out;
    out.reserve(((bytes.size() + 2) / 3) * 4);
    for (std::size_t i = 0; i < bytes.size(); i += 3) {
        const std::uint32_t b0 = bytes[i];
        const bool has1 = i + 1 < bytes.size();
        const bool has2 = i + 2 < bytes.size();
        const std::uint32_t b1 = has1 ? bytes[i + 1] : 0u;
        const std::uint32_t b2 = has2 ? bytes[i + 2] : 0u;
        const std::uint32_t triple = (b0 << 16u) | (b1 << 8u) | b2;
        out.push_back(kBase64Alphabet[(triple >> 18u) & 0x3fu]);
        out.push_back(kBase64Alphabet[(triple >> 12u) & 0x3fu]);
        out.push_back(has1 ? kBase64Alphabet[(triple >> 6u) & 0x3fu] : '=');
        out.push_back(has2 ? kBase64Alphabet[triple & 0x3fu] : '=');
    }
    return out;
}

std::vector<std::uint8_t> base64_decode_strict(std::string_view encoded) {
    if (encoded.empty()) {
        return {};
    }
    if (encoded.size() % 4 != 0) {
        throw RpcException(ErrorCode::InvalidParams, "不正な Base64 長さです。");
    }
    std::vector<std::uint8_t> out;
    out.reserve((encoded.size() / 4) * 3);
    for (std::size_t i = 0; i < encoded.size(); i += 4) {
        const char c0 = encoded[i];
        const char c1 = encoded[i + 1];
        const char c2 = encoded[i + 2];
        const char c3 = encoded[i + 3];
        const int v0 = base64_char_value(c0);
        const int v1 = base64_char_value(c1);
        if (v0 < 0 || v1 < 0) {
            throw RpcException(ErrorCode::InvalidParams, "不正な Base64 文字が含まれています。");
        }
        const bool pad2 = (c2 == '=');
        const bool pad3 = (c3 == '=');
        if ((pad2 && !pad3) || ((pad2 || pad3) && i + 4 != encoded.size())) {
            throw RpcException(ErrorCode::InvalidParams, "不正な Base64 パディングです。");
        }
        const int v2 = pad2 ? 0 : base64_char_value(c2);
        const int v3 = pad3 ? 0 : base64_char_value(c3);
        if ((!pad2 && v2 < 0) || (!pad3 && v3 < 0)) {
            throw RpcException(ErrorCode::InvalidParams, "不正な Base64 文字が含まれています。");
        }
        // 非正規の余剰ビット（canonical Base64 違反）も厳密拒否する。
        if (pad2 && (v1 & 0x0f) != 0) {
            throw RpcException(ErrorCode::InvalidParams, "不正な Base64 パディングビットです。");
        }
        if (pad3 && !pad2 && (v2 & 0x03) != 0) {
            throw RpcException(ErrorCode::InvalidParams, "不正な Base64 パディングビットです。");
        }

        const std::uint32_t triple =
            (static_cast<std::uint32_t>(v0) << 18u) | (static_cast<std::uint32_t>(v1) << 12u) |
            (static_cast<std::uint32_t>(v2) << 6u) | static_cast<std::uint32_t>(v3);
        out.push_back(static_cast<std::uint8_t>((triple >> 16u) & 0xffu));
        if (!pad2) {
            out.push_back(static_cast<std::uint8_t>((triple >> 8u) & 0xffu));
        }
        if (!pad3) {
            out.push_back(static_cast<std::uint8_t>(triple & 0xffu));
        }
    }
    return out;
}

std::string to_snake_case(std::string_view input) {
    std::string out;
    out.reserve(input.size() + 8);
    for (std::size_t i = 0; i < input.size(); ++i) {
        const char c = input[i];
        if (c == '-' || c == '.' || c == ' ') {
            if (!out.empty() && out.back() != '_') {
                out.push_back('_');
            }
            continue;
        }
        const auto uc = static_cast<unsigned char>(c);
        if (std::isupper(uc)) {
            if (i > 0 && !out.empty() && out.back() != '_') {
                const auto prev = static_cast<unsigned char>(input[i - 1]);
                const bool next_lower =
                    i + 1 < input.size() && std::islower(static_cast<unsigned char>(input[i + 1]));
                if (std::islower(prev) || std::isdigit(prev) ||
                    (std::isupper(prev) && next_lower)) {
                    out.push_back('_');
                }
            }
            out.push_back(static_cast<char>(std::tolower(uc)));
        } else {
            out.push_back(c);
        }
    }
    return out;
}

std::string to_camel_case(std::string_view input) {
    if (input.empty()) {
        return {};
    }
    if (input.find('_') != std::string_view::npos) {
        std::string pascal = to_pascal_case(input);
        if (!pascal.empty()) {
            pascal[0] = static_cast<char>(std::tolower(static_cast<unsigned char>(pascal[0])));
        }
        return pascal;
    }
    std::string out(input);
    if (out.size() == 1) {
        out[0] = static_cast<char>(std::tolower(static_cast<unsigned char>(out[0])));
        return out;
    }
    if (std::isupper(static_cast<unsigned char>(out[0])) &&
        std::isupper(static_cast<unsigned char>(out[1]))) {
        std::size_t i = 0;
        while (i + 1 < out.size() && std::isupper(static_cast<unsigned char>(out[i])) &&
               std::isupper(static_cast<unsigned char>(out[i + 1]))) {
            out[i] = static_cast<char>(std::tolower(static_cast<unsigned char>(out[i])));
            ++i;
        }
        return out;
    }
    out[0] = static_cast<char>(std::tolower(static_cast<unsigned char>(out[0])));
    return out;
}

std::string to_pascal_case(std::string_view input) {
    std::string out;
    out.reserve(input.size());
    bool upper_next = true;
    for (char c : input) {
        if (c == '_' || c == '-' || c == '.' || c == ' ') {
            upper_next = true;
            continue;
        }
        out.push_back(upper_next ? static_cast<char>(std::toupper(static_cast<unsigned char>(c)))
                                 : c);
        upper_next = false;
    }
    return out;
}

void SchemaIr::register_enum(EnumSchema schema) {
    for (const auto& existing : enums) {
        if (existing.id == schema.id) {
            return;
        }
    }
    if (!is_ascii_ident(schema.id)) {
        throw VivariumException("不正な列挙型 ID です: '" + schema.id + "'。");
    }
    std::unordered_set<std::string> wires;
    std::unordered_set<std::string> py_names;
    for (const auto& m : schema.members) {
        if (!is_ascii_ident(m.name)) {
            throw VivariumException("列挙型 '" + schema.id + "' の不正なメンバー名です: '" +
                                    m.name + "'。");
        }
        if (!wires.insert(m.wire_name).second) {
            throw VivariumException("列挙型 '" + schema.id + "' 内でワイヤ名 '" + m.wire_name +
                                    "' が重複しています。");
        }
        std::string py_name = to_snake_case(m.name);
        for (char& ch : py_name) {
            ch = static_cast<char>(std::toupper(static_cast<unsigned char>(ch)));
        }
        if (!py_names.insert(py_name).second) {
            throw VivariumException("列挙型 '" + schema.id + "' 内で Python メンバー名 '" +
                                    py_name + "' が重複しています。");
        }
    }
    enums.push_back(std::move(schema));
}

void SchemaIr::register_struct(StructSchema schema) {
    for (const auto& existing : structs) {
        if (existing.id == schema.id) {
            return;
        }
    }
    if (!is_ascii_ident(schema.id)) {
        throw VivariumException("不正な構造体 ID です: '" + schema.id + "'。");
    }
    if (!schema.is_empty && schema.fields.empty()) {
        throw VivariumException("構造体 '" + schema.id +
                                "' にフィールドがありません。空構造体には "
                                "VIVARIUM_REGISTER_EMPTY_STRUCT を使用してください。");
    }
    std::unordered_set<std::string> seen_wires;
    std::unordered_set<std::string> seen_py;
    for (const auto& f : schema.fields) {
        if (!is_ascii_ident(f.name)) {
            throw VivariumException("構造体 '" + schema.id + "' の不正なフィールド名です: '" +
                                    f.name + "'。");
        }
        if (!seen_wires.insert(f.wire_name).second) {
            throw VivariumException("構造体 '" + schema.id + "' 内で JSON キー '" + f.wire_name +
                                    "' が重複しています。");
        }
        const std::string py_field = escape_py_ident_for_check(to_snake_case(f.name), false);
        if (!seen_py.insert(py_field).second) {
            throw VivariumException("構造体 '" + schema.id + "' 内で Python フィールド名 '" +
                                    py_field + "'（元: '" + f.name + "'）が衝突しています。");
        }
        if (f.has_default) {
            validate_default_value(f.type, f.default_json, schema.id + "." + f.name);
        }
    }
    structs.push_back(std::move(schema));
}

void SchemaIr::register_union(UnionSchema schema) {
    for (const auto& existing : unions) {
        if (existing.id == schema.id) {
            return;
        }
    }
    if (schema.variants.empty()) {
        throw VivariumException("判別共用体 '" + schema.id + "' にバリアントがありません。");
    }
    std::unordered_set<std::string> tags;
    for (const auto& v : schema.variants) {
        if (!tags.insert(v.tag).second) {
            throw VivariumException("判別共用体 '" + schema.id + "' でタグ '" + v.tag +
                                    "' が重複しています。");
        }
        for (const auto& s : structs) {
            if (s.id == v.struct_id) {
                for (const auto& f : s.fields) {
                    if (f.wire_name == schema.discriminator) {
                        throw VivariumException("バリアント '" + s.id + "' のフィールド '" +
                                                f.name + "' が判別子 '" + schema.discriminator +
                                                "' と衝突しています。");
                    }
                }
            }
        }
    }
    unions.push_back(std::move(schema));
}

void SchemaIr::validate_default_value(const TypeRef& type, const nlohmann::json& value,
                                      std::string_view owner) const {
    if (value.is_null()) {
        if (!type.nullable) {
            throw VivariumException(std::string(owner) +
                                    ": 非 optional 型に null 既定値は指定できません。");
        }
        return;
    }
    if (type.kind == TypeKind::Float || type.kind == TypeKind::Double) {
        if (!value.is_number() || !std::isfinite(value.get<double>()) ||
            (type.kind == TypeKind::Float &&
             !std::isfinite(static_cast<float>(value.get<double>())))) {
            throw VivariumException(
                std::string(owner) +
                ": 非有限の浮動小数点数 (NaN / Infinity) は既定値に使用できません。");
        }
    }
}

void SchemaIr::validate_all() const {
    std::unordered_set<std::string> top_symbols = {
        "APP_FOLDER",
        "ENV_PREFIX",
        "PACKAGE_NAME",
        "AsyncClient",
        "Client",
        "Events",
        "BlobRef",
        "TensorRef",
        "SharedBlob",
        "SharedTensor",
        "RpcConnection",
        "TransactionContext",
        "AsyncTransactionContext",
        "connect",
        "connect_async",
        "discover_sessions",
    };
    auto claim = [&](const std::string& sym, const std::string& kind) {
        if (!top_symbols.insert(sym).second) {
            throw VivariumException("契約 '" + package_name +
                                    "' 内で Python トップレベルシンボル '" + sym + "' (" + kind +
                                    ") が衝突しています。");
        }
    };
    for (const auto& e : enums)
        claim(to_pascal_case(e.id), "enum");
    for (const auto& s : structs)
        claim(to_pascal_case(s.id), "struct");
    for (const auto& u : unions) {
        claim(to_pascal_case(u.id), "union");
        for (const auto& v : u.variants)
            claim(v.py_class_name, "union_variant");
    }

    for (const auto& ev : events) {
        if (!is_dotted_ident(ev.topic, /*allow_multi_dot=*/true)) {
            throw VivariumException("不正なイベントトピック名です: '" + ev.topic + "'。");
        }
    }

    std::unordered_set<std::string> seen_wires;
    std::unordered_set<std::string> top_methods;
    std::unordered_set<std::string> ns_attrs;
    std::unordered_map<std::string, std::unordered_set<std::string>> ns_methods;
    for (const auto& m : methods) {
        if (!is_valid_wire_name(m.wire_name)) {
            throw VivariumException("不正なワイヤ名です: '" + m.wire_name + "'。");
        }
        if (!seen_wires.insert(m.wire_name).second) {
            throw VivariumException("重複するワイヤ名です: '" + m.wire_name + "'。");
        }
        std::unordered_set<std::string> seen_params;
        for (const auto& p : m.params) {
            if (!is_ascii_ident(p.name)) {
                throw VivariumException("メソッド '" + m.wire_name + "' の不正な引数名です: '" +
                                        p.name + "'。");
            }
            const std::string py_p = escape_py_ident_for_check(to_snake_case(p.name), true);
            if (!seen_params.insert(py_p).second) {
                throw VivariumException("メソッド '" + m.wire_name + "' 内で Python 引数名 '" +
                                        py_p + "' が衝突しています。");
            }
        }
        const std::string py_m = escape_py_ident_for_check(to_snake_case(m.name), false);
        if (m.ns.empty()) {
            if (is_reserved_client_member(py_m)) {
                throw VivariumException("トップレベルメソッド '" + m.wire_name +
                                        "' が Client 予約名と衝突しています。");
            }
            if (!top_methods.insert(py_m).second) {
                throw VivariumException("トップレベルメソッド '" + m.wire_name +
                                        "' の Python 名 '" + py_m + "' が衝突しています。");
            }
        } else {
            const std::string py_ns = escape_py_ident_for_check(to_snake_case(m.ns), false);
            if (is_reserved_client_member(py_ns)) {
                throw VivariumException("名前空間 '" + m.ns +
                                        "' が Client 予約名と衝突しています。");
            }
            ns_attrs.insert(py_ns);
            if (!ns_methods[py_ns].insert(py_m).second) {
                throw VivariumException("名前空間 '" + m.ns + "' 内でメソッド '" + m.wire_name +
                                        "' の Python 名 '" + py_m + "' が衝突しています。");
            }
        }
    }
    for (const auto& ns : ns_attrs) {
        if (top_methods.contains(ns)) {
            throw VivariumException("名前空間 '" + ns +
                                    "' とトップレベルメソッドが衝突しています。");
        }
        const std::string cls = to_pascal_case(ns) + "Namespace";
        claim(cls, "namespace");
        claim("Async" + cls, "async_namespace");
    }
}

nlohmann::json SchemaIr::to_json() const {
    nlohmann::json out = {
        {"packageName", package_name},
        {"envPrefix", env_prefix},
        {"appFolder", app_folder},
        {"enums", nlohmann::json::array()},
        {"structs", nlohmann::json::array()},
        {"unions", nlohmann::json::array()},
        {"events", nlohmann::json::array()},
        {"methods", nlohmann::json::array()},
    };
    for (const auto& e : enums) {
        nlohmann::json members = nlohmann::json::array();
        for (const auto& m : e.members) {
            members.push_back(
                {{"name", m.name}, {"wireName", m.wire_name}, {"summary", m.summary}});
        }
        out["enums"].push_back({{"id", e.id}, {"summary", e.summary}, {"members", members}});
    }
    for (const auto& s : structs) {
        nlohmann::json fields = nlohmann::json::array();
        for (const auto& f : s.fields) {
            fields.push_back({{"name", f.name},
                              {"wireName", f.wire_name},
                              {"type", type_ref_to_json(f.type)},
                              {"hasDefault", f.has_default},
                              {"summary", f.summary}});
        }
        out["structs"].push_back({{"id", s.id}, {"summary", s.summary}, {"fields", fields}});
    }
    for (const auto& u : unions) {
        nlohmann::json vars = nlohmann::json::array();
        for (const auto& v : u.variants) {
            vars.push_back(
                {{"tag", v.tag}, {"structId", v.struct_id}, {"pyClass", v.py_class_name}});
        }
        out["unions"].push_back(
            {{"id", u.id}, {"discriminator", u.discriminator}, {"variants", vars}});
    }
    for (const auto& ev : events) {
        out["events"].push_back({{"topic", ev.topic},
                                 {"payload", type_ref_to_json(ev.payload_type)},
                                 {"summary", ev.summary}});
    }
    for (const auto& m : methods) {
        out["methods"].push_back(
            {{"wireName", m.wire_name}, {"isQuery", m.is_query}, {"summary", m.summary}});
    }
    return out;
}

} // namespace vivarium
