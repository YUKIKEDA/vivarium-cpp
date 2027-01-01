/**
 * @file python_sdk_emitter.cpp
 * @brief @ref vivarium::SchemaIr から外部 PyPI 依存ゼロの Python 3.11+
 * SDK（`__init__.py`）を生成します。
 *
 * VivariumSharp での設計教訓を最初から反映し、同期 `Client` と非同期 `AsyncClient` を
 * 単一関数で共通生成するとともに、`builtins` / `field` / `base64` / `cast` / `_viv_*` の
 * 識別子シャドウ回避と 100 桁行長上限を構造的に保証します。
 */
#include "internal/python_sdk_emitter.hpp"

#include <algorithm>
#include <cctype>
#include <map>
#include <set>
#include <sstream>
#include <unordered_set>
#include <vector>

namespace vivarium::internal {

namespace {

const std::unordered_set<std::string> kPythonKeywords = {
    "False",   "None",     "True",     "and",    "as",   "assert", "async",  "await",
    "break",   "class",    "continue", "def",    "del",  "elif",   "else",   "except",
    "finally", "for",      "from",     "global", "if",   "import", "in",     "is",
    "lambda",  "nonlocal", "not",      "or",     "pass", "raise",  "return", "try",
    "while",   "with",     "yield",    "match",  "case", "type",
};

const std::unordered_set<std::string> kClassReserved = {
    "self", "cls", "_viv_raw", "to_wire", "from_wire", "__slots__",
};

const std::unordered_set<std::string> kParamReserved = {
    "timeout", "on_progress", "_viv_params", "_viv_res", "bool",   "int",        "float",  "str",
    "bytes",   "list",        "dict",        "tuple",    "object", "isinstance", "base64", "cast",
};

const std::unordered_set<std::string> kShadowableBuiltins = {
    "bool", "int", "float", "str", "bytes", "list", "dict", "tuple", "object",
};

std::string esc_py_ident(std::string_view raw) {
    std::string s = raw.empty() ? std::string("value") : std::string(raw);
    if (std::isdigit(static_cast<unsigned char>(s[0]))) {
        s.insert(s.begin(), '_');
    }
    if (s.starts_with("_viv_")) {
        s.insert(s.begin(), 'v');
    }
    if (kPythonKeywords.contains(s) || kClassReserved.contains(s)) {
        s.push_back('_');
    }
    return s;
}

std::string esc_py_param(std::string_view raw) {
    std::string s = esc_py_ident(raw);
    if (kParamReserved.contains(s)) {
        s.push_back('_');
    }
    return s;
}

std::string esc_py_str(std::string_view val) {
    std::string out;
    out.reserve(val.size() + 4);
    out.push_back('"');
    for (unsigned char c : val) {
        switch (c) {
        case '\\':
            out += "\\\\";
            break;
        case '"':
            out += "\\\"";
            break;
        case '\r':
            out += "\\r";
            break;
        case '\n':
            out += "\\n";
            break;
        case '\t':
            out += "\\t";
            break;
        case '\0':
            out += "\\x00";
            break;
        default:
            if (c < 0x20u) {
                static constexpr char kHex[] = "0123456789abcdef";
                out += "\\x";
                out.push_back(kHex[(c >> 4u) & 0x0fu]);
                out.push_back(kHex[c & 0x0fu]);
            } else {
                out.push_back(static_cast<char>(c));
            }
            break;
        }
    }
    out.push_back('"');
    return out;
}

std::string format_docstring(std::string_view summary, std::string_view fallback) {
    std::string norm;
    const std::string_view src = summary.empty() ? fallback : summary;
    bool in_ws = false;
    for (char c : src) {
        if (c == '\r' || c == '\n' || c == '\t' || c == ' ') {
            if (!norm.empty()) {
                in_ws = true;
            }
            continue;
        }
        if (in_ws) {
            norm.push_back(' ');
            in_ws = false;
        }
        norm.push_back(c);
    }
    if (norm.empty()) {
        norm = std::string(fallback);
    }
    std::string escaped;
    escaped.reserve(norm.size() + 8);
    for (std::size_t i = 0; i < norm.size(); ++i) {
        if (norm[i] == '\\') {
            escaped += "\\\\";
        } else if (i + 2 < norm.size() && norm[i] == '"' && norm[i + 1] == '"' &&
                   norm[i + 2] == '"') {
            escaped += "\\\"\\\"\\\"";
            i += 2;
        } else {
            escaped.push_back(norm[i]);
        }
    }
    if (!escaped.empty() && escaped.back() == '"') {
        escaped.pop_back();
        escaped += "\\\"";
    }
    return escaped;
}

std::string to_upper_snake(std::string_view raw) {
    std::string s = to_snake_case(raw);
    for (char& ch : s) {
        ch = static_cast<char>(std::toupper(static_cast<unsigned char>(ch)));
    }
    return s;
}

bool type_ref_uses(const TypeRef& ref, TypeKind target) {
    if (ref.kind == target) {
        return true;
    }
    for (const auto& e : ref.element) {
        if (type_ref_uses(e, target))
            return true;
    }
    for (const auto& v : ref.value) {
        if (type_ref_uses(v, target))
            return true;
    }
    return false;
}

void collect_direct_struct_ids(const TypeRef& ref, std::unordered_set<std::string>& out) {
    if (ref.kind == TypeKind::Struct) {
        out.insert(ref.named_id);
    }
    for (const auto& e : ref.element) {
        collect_direct_struct_ids(e, out);
    }
    for (const auto& v : ref.value) {
        collect_direct_struct_ids(v, out);
    }
}

bool ir_uses(const SchemaIr& ir, TypeKind target) {
    for (const auto& m : ir.methods) {
        if (m.return_type.has_value() && type_ref_uses(*m.return_type, target))
            return true;
        for (const auto& p : m.params) {
            if (type_ref_uses(p.type, target))
                return true;
        }
    }
    for (const auto& s : ir.structs) {
        for (const auto& f : s.fields) {
            if (type_ref_uses(f.type, target))
                return true;
        }
    }
    for (const auto& ev : ir.events) {
        if (type_ref_uses(ev.payload_type, target))
            return true;
    }
    return false;
}

bool ir_shadows_class_ident(const SchemaIr& ir, std::string_view ident) {
    for (const auto& m : ir.methods) {
        if (esc_py_ident(to_snake_case(m.name)) == ident)
            return true;
        if (!m.ns.empty() && esc_py_ident(to_snake_case(m.ns)) == ident)
            return true;
    }
    for (const auto& s : ir.structs) {
        for (const auto& f : s.fields) {
            if (esc_py_ident(to_snake_case(f.name)) == ident)
                return true;
        }
    }
    return false;
}

bool is_mutable_default(const TypeRef& type, const nlohmann::json& j) {
    if (j.is_null()) {
        return false;
    }
    switch (type.kind) {
    case TypeKind::List:
    case TypeKind::Map:
    case TypeKind::Struct:
    case TypeKind::Union:
    case TypeKind::BlobRef:
    case TypeKind::TensorRef:
        return true;
    default:
        return false;
    }
}

std::string raw_json_to_py(const nlohmann::json& j) {
    if (j.is_null())
        return "None";
    if (j.is_boolean())
        return j.get<bool>() ? "True" : "False";
    if (j.is_string())
        return esc_py_str(j.get<std::string>());
    if (j.is_number_integer() || j.is_number_unsigned() || j.is_number_float())
        return j.dump();
    if (j.is_array()) {
        std::string s = "[";
        for (std::size_t i = 0; i < j.size(); ++i) {
            if (i > 0)
                s += ", ";
            s += raw_json_to_py(j[i]);
        }
        s += "]";
        return s;
    }
    if (j.is_object()) {
        std::string s = "{";
        bool first = true;
        for (const auto& [k, v] : j.items()) {
            if (!first)
                s += ", ";
            first = false;
            s += esc_py_str(k) + ": " + raw_json_to_py(v);
        }
        s += "}";
        return s;
    }
    return "None";
}

struct EmitterCtx {
    const SchemaIr* ir = nullptr;
    std::string builtins_prefix = "builtins";
    std::string field_fn = "field";
    bool used_builtins = false;
    bool used_enum_base = false;
    bool needs_base64 = false;
    bool needs_field = false;
    bool needs_unset_sentinel = false;
    std::map<std::string, std::string> enc_names;
    std::map<std::string, std::string> dec_names;
    std::vector<std::string> helper_defs;

    std::string json_to_py_literal(const nlohmann::json& j, const TypeRef& type) {
        if (j.is_null()) {
            return "None";
        }
        if (type.kind == TypeKind::Enum && j.is_string()) {
            const std::string wire = j.get<std::string>();
            if (ir != nullptr) {
                for (const auto& en : ir->enums) {
                    if (en.id != type.named_id)
                        continue;
                    for (const auto& m : en.members) {
                        if (m.wire_name == wire) {
                            return to_pascal_case(en.id) + "." + to_upper_snake(m.name);
                        }
                    }
                }
            }
            throw VivariumException("Enum 既定値のワイヤ値に対応するメンバーが見つかりません: " +
                                    type.named_id + " = " + wire);
        }
        if (type.kind == TypeKind::Bytes && j.is_string()) {
            needs_base64 = true;
            return "base64.b64decode(" + esc_py_str(j.get<std::string>()) + ", validate=True)";
        }
        if (type.kind == TypeKind::BlobRef && j.is_object()) {
            return "BlobRef.from_wire(" + raw_json_to_py(j) + ")";
        }
        if (type.kind == TypeKind::TensorRef && j.is_object()) {
            return "TensorRef.from_wire(" + raw_json_to_py(j) + ")";
        }
        if (type.kind == TypeKind::List && j.is_array() && !type.element.empty()) {
            std::string s = "[";
            for (std::size_t i = 0; i < j.size(); ++i) {
                if (i > 0)
                    s += ", ";
                s += json_to_py_literal(j[i], type.element.front());
            }
            s += "]";
            return s;
        }
        if (type.kind == TypeKind::Map && j.is_object() && !type.value.empty()) {
            std::string s = "{";
            bool first = true;
            for (const auto& [k, v] : j.items()) {
                if (!first)
                    s += ", ";
                first = false;
                s += esc_py_str(k) + ": " + json_to_py_literal(v, type.value.front());
            }
            s += "}";
            return s;
        }
        if (type.kind == TypeKind::Struct && j.is_object() && ir != nullptr) {
            for (const auto& st : ir->structs) {
                if (st.id != type.named_id)
                    continue;
                std::string s = to_pascal_case(st.id) + "(";
                bool first = true;
                for (const auto& f : st.fields) {
                    const auto it = j.find(f.wire_name);
                    if (it == j.end())
                        continue;
                    if (!first)
                        s += ", ";
                    first = false;
                    s +=
                        esc_py_ident(to_snake_case(f.name)) + "=" + json_to_py_literal(*it, f.type);
                }
                s += ")";
                return s;
            }
        }
        if (type.kind == TypeKind::Union && j.is_object() && ir != nullptr) {
            for (const auto& un : ir->unions) {
                if (un.id != type.named_id)
                    continue;
                const auto dit = j.find(un.discriminator);
                if (dit == j.end() || !dit->is_string())
                    break;
                const std::string tag = dit->get<std::string>();
                for (const auto& v : un.variants) {
                    if (v.tag != tag)
                        continue;
                    for (const auto& st : ir->structs) {
                        if (st.id != v.struct_id)
                            continue;
                        std::string s = v.py_class_name + "(";
                        bool first = true;
                        for (const auto& f : st.fields) {
                            const auto it = j.find(f.wire_name);
                            if (it == j.end())
                                continue;
                            if (!first)
                                s += ", ";
                            first = false;
                            s += esc_py_ident(to_snake_case(f.name)) + "=" +
                                 json_to_py_literal(*it, f.type);
                        }
                        s += ")";
                        return s;
                    }
                }
            }
        }
        return raw_json_to_py(j);
    }

    std::string qualify_builtin(const std::string& name,
                                const std::unordered_set<std::string>* shadowed) {
        if (shadowed != nullptr && shadowed->contains(name)) {
            used_builtins = true;
            return builtins_prefix + "." + name;
        }
        return name;
    }

    std::string type_hint(const TypeRef& t,
                          const std::unordered_set<std::string>* shadowed = nullptr) {
        std::string core = type_non_null(t, shadowed);
        return t.nullable ? (core + " | None") : core;
    }

    std::string type_non_null(const TypeRef& t,
                              const std::unordered_set<std::string>* shadowed = nullptr) {
        switch (t.kind) {
        case TypeKind::Bool:
            return qualify_builtin("bool", shadowed);
        case TypeKind::Int8:
        case TypeKind::UInt8:
        case TypeKind::Int16:
        case TypeKind::UInt16:
        case TypeKind::Int32:
        case TypeKind::UInt32:
        case TypeKind::Int64:
        case TypeKind::UInt64:
            return qualify_builtin("int", shadowed);
        case TypeKind::Float:
        case TypeKind::Double:
            return qualify_builtin("float", shadowed);
        case TypeKind::String:
            return qualify_builtin("str", shadowed);
        case TypeKind::Bytes:
            return qualify_builtin("bytes", shadowed);
        case TypeKind::BlobRef:
            return "BlobRef";
        case TypeKind::TensorRef:
            return "TensorRef";
        case TypeKind::Enum:
        case TypeKind::Struct:
        case TypeKind::Union:
            return to_pascal_case(t.named_id);
        case TypeKind::List:
            used_builtins = true;
            return builtins_prefix + ".list[" + type_hint(t.element.front(), shadowed) + "]";
        case TypeKind::Map:
            used_builtins = true;
            return builtins_prefix + ".dict[" + qualify_builtin("str", shadowed) + ", " +
                   type_hint(t.value.front(), shadowed) + "]";
        }
        return "Any";
    }

    std::string type_key(const TypeRef& t) const {
        std::string k =
            std::to_string(static_cast<int>(t.kind)) + (t.nullable ? "?" : "!") + t.named_id;
        if (!t.element.empty())
            k += "[" + type_key(t.element.front()) + "]";
        if (!t.value.empty())
            k += "{" + type_key(t.value.front()) + "}";
        return k;
    }

    std::string get_or_add_encoder(const TypeRef& t) {
        const std::string key = type_key(t);
        if (auto it = enc_names.find(key); it != enc_names.end())
            return it->second;
        const std::string name = "_viv_enc_" + std::to_string(enc_names.size());
        enc_names.emplace(key, name);
        std::ostringstream oss;
        oss << "def " << name << "(_viv_val: Any) -> Any:\n"
            << "    \"\"\"コレクションをワイヤ形式へ変換する。\"\"\"\n";
        if (t.kind == TypeKind::List) {
            const std::string expr = to_wire_expr(t.element.front(), "_it", 1);
            const std::string single = "    return [" + expr + " for _it in _viv_val]";
            if (single.size() <= 100) {
                oss << single;
            } else {
                oss << "    return [\n        " << expr << "\n        for _it in _viv_val\n    ]";
            }
        } else {
            const std::string expr = to_wire_expr(t.value.front(), "_v", 1);
            const std::string single =
                "    return {_k: " + expr + " for _k, _v in _viv_val.items()}";
            if (single.size() <= 100) {
                oss << single;
            } else {
                oss << "    return {\n        _k: " << expr
                    << "\n        for _k, _v in _viv_val.items()\n    }";
            }
        }
        helper_defs.push_back(oss.str());
        return name;
    }

    std::string get_or_add_decoder(const TypeRef& t) {
        const std::string key = type_key(t);
        if (auto it = dec_names.find(key); it != dec_names.end())
            return it->second;
        const std::string name = "_viv_dec_" + std::to_string(dec_names.size());
        dec_names.emplace(key, name);
        std::ostringstream oss;
        oss << "def " << name << "(_viv_val: Any) -> Any:\n"
            << "    \"\"\"ワイヤ形式からコレクションを復元する。\"\"\"\n";
        if (t.kind == TypeKind::List) {
            const TypeRef& el = t.element.front();
            const std::string expr =
                el.nullable ? ("None if _it is None else " + from_wire_non_null(el, "_it", 1))
                            : from_wire_non_null(el, "_it", 1);
            const std::string single = "    return [" + expr + " for _it in _viv_val]";
            if (single.size() <= 100) {
                oss << single;
            } else {
                oss << "    return [\n        " << expr << "\n        for _it in _viv_val\n    ]";
            }
        } else {
            const TypeRef& val = t.value.front();
            const std::string expr =
                val.nullable ? ("None if _v is None else " + from_wire_non_null(val, "_v", 1))
                             : from_wire_non_null(val, "_v", 1);
            const std::string single =
                "    return {str(_k): " + expr + " for _k, _v in _viv_val.items()}";
            if (single.size() <= 100) {
                oss << single;
            } else {
                oss << "    return {\n        str(_k): " << expr
                    << "\n        for _k, _v in _viv_val.items()\n    }";
            }
        }
        helper_defs.push_back(oss.str());
        return name;
    }

    std::string to_wire_expr(const TypeRef& t, const std::string& v, int depth = 0) {
        return t.nullable
                   ? ("(None if " + v + " is None else " + to_wire_non_null(t, v, depth) + ")")
                   : to_wire_non_null(t, v, depth);
    }

    std::string to_wire_non_null(const TypeRef& t, const std::string& v, int depth = 0) {
        switch (t.kind) {
        case TypeKind::Bytes:
            return "base64.b64encode(" + v + ").decode(\"ascii\")";
        case TypeKind::Enum:
            used_enum_base = true;
            return v + ".value if isinstance(" + v + ", Enum) else " + v;
        case TypeKind::BlobRef:
        case TypeKind::TensorRef:
        case TypeKind::Struct:
        case TypeKind::Union:
            return v + ".to_wire()";
        case TypeKind::List: {
            if (depth > 0 || t.element.front().kind == TypeKind::List ||
                t.element.front().kind == TypeKind::Map) {
                return get_or_add_encoder(t) + "(" + v + ")";
            }
            const std::string idx = "_it" + std::to_string(depth);
            const std::string expr = "[" + to_wire_expr(t.element.front(), idx, depth + 1) +
                                     " for " + idx + " in " + v + "]";
            return expr.size() > 64 ? (get_or_add_encoder(t) + "(" + v + ")") : expr;
        }
        case TypeKind::Map: {
            if (depth > 0 || t.value.front().kind == TypeKind::List ||
                t.value.front().kind == TypeKind::Map) {
                return get_or_add_encoder(t) + "(" + v + ")";
            }
            const std::string k = "_k" + std::to_string(depth);
            const std::string val = "_v" + std::to_string(depth);
            const std::string expr = "{" + k + ": " +
                                     to_wire_expr(t.value.front(), val, depth + 1) + " for " + k +
                                     ", " + val + " in " + v + ".items()}";
            return expr.size() > 64 ? (get_or_add_encoder(t) + "(" + v + ")") : expr;
        }
        default:
            return v;
        }
    }

    std::string from_wire_non_null(const TypeRef& t, const std::string& v, int depth = 0) {
        switch (t.kind) {
        case TypeKind::Bytes:
            return "base64.b64decode(" + v + ", validate=True)";
        case TypeKind::Bool:
            return "bool(" + v + ")";
        case TypeKind::Int8:
        case TypeKind::UInt8:
        case TypeKind::Int16:
        case TypeKind::UInt16:
        case TypeKind::Int32:
        case TypeKind::UInt32:
        case TypeKind::Int64:
        case TypeKind::UInt64:
            return "int(" + v + ")";
        case TypeKind::Float:
        case TypeKind::Double:
            return "float(" + v + ")";
        case TypeKind::String:
            return "str(" + v + ")";
        case TypeKind::BlobRef:
            return "BlobRef.from_wire(" + v + ")";
        case TypeKind::TensorRef:
            return "TensorRef.from_wire(" + v + ")";
        case TypeKind::Enum:
            return to_pascal_case(t.named_id) + "(" + v + ")";
        case TypeKind::Struct:
            return to_pascal_case(t.named_id) + ".from_wire(" + v + ")";
        case TypeKind::Union:
            return "_from_wire_" + t.named_id + "(" + v + ")";
        case TypeKind::List: {
            if (depth > 0 || t.element.front().kind == TypeKind::List ||
                t.element.front().kind == TypeKind::Map) {
                return get_or_add_decoder(t) + "(" + v + ")";
            }
            const std::string idx = "_it" + std::to_string(depth);
            const TypeRef& el = t.element.front();
            const std::string elem = el.nullable ? ("(None if " + idx + " is None else " +
                                                    from_wire_non_null(el, idx, depth + 1) + ")")
                                                 : from_wire_non_null(el, idx, depth + 1);
            const std::string expr = "[" + elem + " for " + idx + " in " + v + "]";
            return expr.size() > 64 ? (get_or_add_decoder(t) + "(" + v + ")") : expr;
        }
        case TypeKind::Map: {
            if (depth > 0 || t.value.front().kind == TypeKind::List ||
                t.value.front().kind == TypeKind::Map) {
                return get_or_add_decoder(t) + "(" + v + ")";
            }
            const std::string k = "_k" + std::to_string(depth);
            const std::string val = "_v" + std::to_string(depth);
            const TypeRef& vt = t.value.front();
            const std::string mv = vt.nullable ? ("(None if " + val + " is None else " +
                                                  from_wire_non_null(vt, val, depth + 1) + ")")
                                               : from_wire_non_null(vt, val, depth + 1);
            const std::string expr =
                "{str(" + k + "): " + mv + " for " + k + ", " + val + " in " + v + ".items()}";
            return expr.size() > 64 ? (get_or_add_decoder(t) + "(" + v + ")") : expr;
        }
        }
        return v;
    }
};

void append_wrapped_assign(std::ostringstream& out, const std::string& indent,
                           const std::string& lhs, const std::string& expr) {
    const std::string single = indent + lhs + " = " + expr;
    if (single.size() <= 100) {
        out << single << "\n";
        return;
    }
    out << indent << lhs << " = (\n" << indent << "    " << expr << "\n" << indent << ")\n";
}

void append_wrapped_return(std::ostringstream& out, const std::string& indent,
                           const std::string& expr) {
    const std::string single = indent + "return " + expr;
    if (single.size() <= 100) {
        out << single << "\n";
        return;
    }
    out << indent << "return (\n" << indent << "    " << expr << "\n" << indent << ")\n";
}

void emit_dataclass(std::ostringstream& out, const std::string& class_name, const StructSchema& st,
                    const std::optional<std::pair<std::string, std::string>>& disc,
                    EmitterCtx& ctx) {
    std::unordered_set<std::string> shadowed;
    for (const auto& f : st.fields) {
        const std::string py = esc_py_ident(to_snake_case(f.name));
        if (kShadowableBuiltins.contains(py))
            shadowed.insert(py);
    }
    const std::string dict_t = ctx.qualify_builtin("dict", &shadowed);
    const std::string str_t = ctx.qualify_builtin("str", &shadowed);

    out << "\n\n@dataclass(slots=True)\nclass " << class_name << ":\n";
    out << "    \"\"\"" << format_docstring(st.summary, class_name + " データモデル。")
        << "\"\"\"\n\n";

    std::vector<const FieldSchema*> required;
    std::vector<const FieldSchema*> optional;
    for (const auto& f : st.fields) {
        if (!f.has_default && !f.type.nullable)
            required.push_back(&f);
        else
            optional.push_back(&f);
    }
    if (required.empty() && optional.empty()) {
        out << "    pass\n";
    } else {
        for (const auto* f : required) {
            out << "    " << esc_py_ident(to_snake_case(f->name)) << ": "
                << ctx.type_hint(f->type, &shadowed) << "\n";
        }
        for (const auto* f : optional) {
            const std::string py = esc_py_ident(to_snake_case(f->name));
            const std::string hint = ctx.type_hint(f->type, &shadowed);
            if (f->has_default && is_mutable_default(f->type, f->default_json)) {
                ctx.needs_field = true;
                const std::string def = ctx.json_to_py_literal(f->default_json, f->type);
                const std::string line = "    " + py + ": " + hint + " = " + ctx.field_fn +
                                         "(default_factory=lambda: " + def + ")";
                if (line.size() <= 100) {
                    out << line << "\n";
                } else {
                    out << "    " << py << ": " << hint << " = " << ctx.field_fn << "(\n"
                        << "        default_factory=lambda: " << def << "\n"
                        << "    )\n";
                }
            } else {
                const std::string def =
                    f->has_default ? ctx.json_to_py_literal(f->default_json, f->type) : "None";
                append_wrapped_assign(out, "    ", py + ": " + hint, def);
            }
        }
    }

    out << "\n    def to_wire(self) -> " << dict_t << "[" << str_t << ", Any]:\n"
        << "        \"\"\"JSON-RPC 送信用の辞書へ変換します。\"\"\"\n";
    if (!disc.has_value() && st.fields.empty()) {
        out << "        return {}\n";
    } else {
        out << "        return {\n";
        if (disc.has_value()) {
            out << "            " << esc_py_str(disc->first) << ": " << esc_py_str(disc->second)
                << ",\n";
        }
        for (const auto& f : st.fields) {
            const std::string py = esc_py_ident(to_snake_case(f.name));
            const std::string k = esc_py_str(f.wire_name);
            const std::string expr = ctx.to_wire_expr(f.type, "self." + py);
            const std::string line = "            " + k + ": " + expr + ",";
            if (line.size() <= 100)
                out << line << "\n";
            else
                out << "            " << k << ": (\n                " << expr
                    << "\n            ),\n";
        }
        out << "        }\n";
    }

    out << "\n    @classmethod\n";
    const std::string fw_sig = "    def from_wire(cls, _viv_raw: " + dict_t + "[" + str_t +
                               ", Any]) -> " + class_name + ":";
    if (fw_sig.size() <= 100) {
        out << fw_sig << "\n";
    } else {
        out << "    def from_wire(\n        cls,\n        _viv_raw: " << dict_t << "[" << str_t
            << ", Any],\n    ) -> " << class_name << ":\n";
    }
    out << "        \"\"\"JSON-RPC 辞書からインスタンスを復元します。\"\"\"\n";

    std::vector<std::pair<std::string, std::string>> ctor_args;
    for (const auto& f : st.fields) {
        const std::string py = esc_py_ident(to_snake_case(f.name));
        const std::string k = esc_py_str(f.wire_name);
        if (f.type.nullable) {
            const std::string tmp = "_viv_r_" + py;
            const std::string loc = "_viv_v_" + py;
            const std::string def =
                f.has_default ? ctx.json_to_py_literal(f.default_json, f.type) : "None";
            if (f.has_default && def != "None") {
                out << "        if " << k << " in _viv_raw:\n";
                append_wrapped_assign(out, "            ", tmp, "_viv_raw[" + k + "]");
                append_wrapped_assign(out, "            ", loc,
                                      "None if " + tmp + " is None else " +
                                          ctx.from_wire_non_null(f.type, tmp));
                out << "        else:\n";
                append_wrapped_assign(out, "            ", loc, def);
            } else {
                append_wrapped_assign(out, "        ", tmp, "_viv_raw.get(" + k + ")");
                append_wrapped_assign(out, "        ", loc,
                                      "None if " + tmp + " is None else " +
                                          ctx.from_wire_non_null(f.type, tmp));
            }
            ctor_args.emplace_back(py, loc);
        } else if (f.has_default) {
            const std::string loc = "_viv_v_" + py;
            const std::string def = ctx.json_to_py_literal(f.default_json, f.type);
            const std::string decoded = ctx.from_wire_non_null(f.type, "_viv_raw[" + k + "]");
            const std::string tern =
                "        " + loc + " = " + decoded + " if " + k + " in _viv_raw else " + def;
            if (tern.size() <= 100) {
                out << tern << "\n";
            } else {
                out << "        if " << k << " in _viv_raw:\n";
                append_wrapped_assign(out, "            ", loc, decoded);
                out << "        else:\n";
                append_wrapped_assign(out, "            ", loc, def);
            }
            ctor_args.emplace_back(py, loc);
        } else {
            ctor_args.emplace_back(py, ctx.from_wire_non_null(f.type, "_viv_raw[" + k + "]"));
        }
    }

    if (ctor_args.empty()) {
        out << "        return cls()\n";
    } else {
        out << "        return cls(\n";
        for (const auto& [name, expr] : ctor_args) {
            const std::string line = "            " + name + "=" + expr + ",";
            if (line.size() <= 100)
                out << line << "\n";
            else
                out << "            " << name << "=(\n                " << expr
                    << "\n            ),\n";
        }
        out << "        )\n";
    }
}

void emit_method(std::ostringstream& out, const MethodSchema& m, bool is_async, EmitterCtx& ctx,
                 const std::unordered_set<std::string>* shadowed) {
    const std::string py_method = esc_py_ident(to_snake_case(m.name));
    std::vector<const ParamSchema*> required;
    std::vector<const ParamSchema*> optional;
    for (const auto& p : m.params) {
        if (!p.has_default && !p.type.nullable)
            required.push_back(&p);
        else
            optional.push_back(&p);
    }

    std::vector<std::string> parts = {"self"};
    for (const auto* p : required) {
        parts.push_back(esc_py_param(to_snake_case(p->name)) + ": " +
                        ctx.type_hint(p->type, shadowed));
    }
    for (const auto* p : optional) {
        const std::string py_p = esc_py_param(to_snake_case(p->name));
        if (p->has_default && is_mutable_default(p->type, p->default_json)) {
            if (p->type.nullable) {
                ctx.needs_unset_sentinel = true;
                parts.push_back(py_p + ": " + ctx.type_hint(p->type, shadowed) + " = _VIV_UNSET");
            } else {
                parts.push_back(py_p + ": " + ctx.type_hint(p->type, shadowed) + " | None = None");
            }
        } else {
            const std::string def =
                p->has_default ? ctx.json_to_py_literal(p->default_json, p->type) : "None";
            parts.push_back(py_p + ": " + ctx.type_hint(p->type, shadowed) + " = " + def);
        }
    }
    parts.push_back("*");
    parts.push_back("timeout: " + ctx.qualify_builtin("float", shadowed) + " | None = None");
    parts.push_back("on_progress: ProgressCallback | None = None");

    const std::string ret_hint =
        m.return_type.has_value() ? ctx.type_hint(*m.return_type, shadowed) : "None";
    const std::string prefix = is_async ? "async def " : "def ";
    std::string sig_joined;
    for (std::size_t i = 0; i < parts.size(); ++i) {
        if (i > 0)
            sig_joined += ", ";
        sig_joined += parts[i];
    }
    const std::string single_sig =
        "    " + prefix + py_method + "(" + sig_joined + ") -> " + ret_hint + ":";
    if (single_sig.size() <= 100) {
        out << single_sig << "\n";
    } else {
        out << "    " << prefix << py_method << "(\n";
        for (const auto& part : parts)
            out << "        " << part << ",\n";
        out << "    ) -> " << ret_hint << ":\n";
    }

    out << "        \"\"\""
        << format_docstring(m.summary, "RPC メソッド " + m.wire_name + " を呼び出す。")
        << "\"\"\"\n";
    out << "        _viv_params: " << ctx.qualify_builtin("dict", shadowed) << "["
        << ctx.qualify_builtin("str", shadowed) << ", Any] = {}\n";
    for (const auto& p : m.params) {
        const std::string py_p = esc_py_param(to_snake_case(p.name));
        const std::string key = esc_py_str(p.wire_name);
        const std::string expr = ctx.to_wire_non_null(p.type, py_p);
        const bool is_mut_def = p.has_default && is_mutable_default(p.type, p.default_json);
        if (is_mut_def && p.type.nullable) {
            out << "        if " << py_p << " is not _VIV_UNSET:\n";
            append_wrapped_assign(out, "            ", "_viv_params[" + key + "]",
                                  "None if " + py_p + " is None else " + expr);
        } else if (is_mut_def) {
            out << "        if " << py_p << " is not None:\n";
            append_wrapped_assign(out, "            ", "_viv_params[" + key + "]", expr);
        } else {
            const std::string def =
                p.has_default ? ctx.json_to_py_literal(p.default_json, p.type) : "None";
            if (p.type.nullable && p.has_default && def != "None") {
                const std::string rhs = "None if " + py_p + " is None else " + expr;
                append_wrapped_assign(out, "        ", "_viv_params[" + key + "]", rhs);
            } else if (p.type.nullable) {
                out << "        if " << py_p << " is not None:\n";
                append_wrapped_assign(out, "            ", "_viv_params[" + key + "]", expr);
            } else {
                append_wrapped_assign(out, "        ", "_viv_params[" + key + "]", expr);
            }
        }
    }

    const std::string invoke = m.is_query ? "invoke_query" : "invoke_command";
    const std::string err_arg =
        m.throws_type_id.empty() ? "None" : (to_pascal_case(m.throws_type_id) + "Error._decode");
    if (is_async) {
        out << "        _viv_res = await self._conn." << invoke << "_async(\n";
    } else {
        out << "        _viv_res = self._conn." << invoke << "(\n";
    }
    out << "            " << esc_py_str(m.wire_name) << ",\n"
        << "            _viv_params,\n"
        << "            timeout=timeout,\n"
        << "            on_progress=on_progress,\n"
        << "            error_decoder=" << err_arg << ",\n"
        << "        )\n";

    if (!m.return_type.has_value()) {
        out << "        return None\n";
    } else if (m.return_type->nullable) {
        out << "        if _viv_res is None:\n            return None\n";
        append_wrapped_return(out, "        ", ctx.from_wire_non_null(*m.return_type, "_viv_res"));
    } else if (!m.is_query) {
        out << "        if _viv_res is None:\n"
            << "            if self._conn.in_batch_transaction:\n"
            << "                return cast(Any, None)\n"
            << "            raise VivariumValidationError(-32002, \"ホストから予期しない null "
               "応答を受信しました。\")\n";
        append_wrapped_return(out, "        ", ctx.from_wire_non_null(*m.return_type, "_viv_res"));
    } else {
        out << "        if _viv_res is None:\n"
            << "            raise VivariumValidationError(-32002, \"ホストから予期しない null "
               "応答を受信しました。\")\n";
        append_wrapped_return(out, "        ", ctx.from_wire_non_null(*m.return_type, "_viv_res"));
    }
}

void emit_client_class(std::ostringstream& out, const SchemaIr& /*ir*/,
                       const std::map<std::string, std::vector<const MethodSchema*>>& ns_groups,
                       const std::unordered_set<std::string>& client_shadowed, EmitterCtx& ctx,
                       bool is_async) {
    const std::string c_dict = ctx.qualify_builtin("dict", &client_shadowed);
    const std::string c_list = ctx.qualify_builtin("list", &client_shadowed);
    const std::string c_tuple = ctx.qualify_builtin("tuple", &client_shadowed);
    const std::string c_str = ctx.qualify_builtin("str", &client_shadowed);
    const std::string c_int = ctx.qualify_builtin("int", &client_shadowed);
    const std::string c_float = ctx.qualify_builtin("float", &client_shadowed);
    const std::string c_bool = ctx.qualify_builtin("bool", &client_shadowed);
    const std::string c_obj = ctx.qualify_builtin("object", &client_shadowed);
    const std::string async_kw = is_async ? "async " : "";
    const std::string await_kw = is_async ? "await " : "";
    const std::string suffix = is_async ? "_async" : "";
    const std::string cls_name = is_async ? "AsyncClient" : "Client";
    const std::string tx_cls = is_async ? "AsyncTransactionContext" : "TransactionContext";
    const std::string ns_prefix = is_async ? "Async" : "";

    out << "\n\nclass " << cls_name << ":\n"
        << "    \"\"\""
        << (is_async ? "非同期（asyncio）対応の vivarium-cpp クライアント。"
                     : "同期（スレッドセーフ）vivarium-cpp クライアント。")
        << "\"\"\"\n\n"
        << "    def __init__(self, conn: RpcConnection) -> None:\n"
        << "        self._conn = conn\n";
    for (const auto& [ns, _] : ns_groups) {
        if (ns.empty())
            continue;
        out << "        self." << esc_py_ident(to_snake_case(ns)) << " = " << ns_prefix
            << to_pascal_case(ns) << "Namespace(conn)\n";
    }
    if (auto it = ns_groups.find(""); it != ns_groups.end()) {
        for (const auto* m : it->second) {
            out << "\n";
            emit_method(out, *m, is_async, ctx, &client_shadowed);
        }
    }

    out << "\n    " << async_kw << "def ping(self) -> " << c_dict << "[" << c_str << ", Any]:\n"
        << "        \"\"\"ホストの生存確認情報を取得します。\"\"\"\n"
        << "        return " << await_kw << "self._conn.call_raw" << suffix
        << "(\"rpc.ping\", {})\n";

    out << "\n    def transaction(\n        self,\n        label: " << c_str
        << " = \"Transaction\",\n        *,\n        interactive: " << c_bool
        << " = False,\n    ) -> " << tx_cls << ":\n"
        << "        \"\"\"バッチまたは対話型トランザクションスコープを開始します。\"\"\"\n"
        << "        return " << tx_cls << "(self._conn, label, interactive=interactive)\n";

    const std::string ab_sig = "    " + async_kw + "def alloc_blob(self, byte_length: " + c_int +
                               ", *, read_only: " + c_bool + " = False) -> SharedBlob:";
    if (ab_sig.size() <= 100) {
        out << "\n" << ab_sig << "\n";
    } else {
        out << "\n    " << async_kw
            << "def alloc_blob(\n        self,\n        byte_length: " << c_int
            << ",\n        *,\n        read_only: " << c_bool
            << " = False,\n    ) -> SharedBlob:\n";
    }
    out << "        \"\"\"セッション所有の共有メモリバイトバッファを確保します。\"\"\"\n"
        << "        return " << await_kw << "self._conn.alloc_blob" << suffix
        << "(byte_length, read_only=read_only)\n";

    out << "\n    " << async_kw << "def alloc_tensor(\n        self,\n        shape: " << c_list
        << "[" << c_int << "] | " << c_tuple << "[" << c_int << ", ...],\n        dtype: " << c_str
        << " = \"f32\",\n        *,\n        read_only: " << c_bool
        << " = False,\n    ) -> SharedTensor:\n"
        << "        \"\"\"セッション所有の DLPack 共有メモリテンソルを確保します。\"\"\"\n";
    const std::string at_ret = "        return " + await_kw + "self._conn.alloc_tensor" + suffix +
                               "(shape, dtype, read_only=read_only)";
    if (at_ret.size() <= 100) {
        out << at_ret << "\n";
    } else {
        out << "        return " << await_kw << "self._conn.alloc_tensor" << suffix
            << "(\n            shape, dtype, read_only=read_only\n        )\n";
    }

    const std::string ob_sig = "    def open_blob(self, ref: BlobRef, *, release: " + c_bool +
                               " | None = None) -> SharedBlob:";
    out << "\n"
        << (ob_sig.size() <= 100 ? ob_sig
                                 : "    def open_blob(\n        self,\n        ref: BlobRef,\n     "
                                   "   *,\n        release: " +
                                       c_bool + " | None = None,\n    ) -> SharedBlob:")
        << "\n"
        << "        \"\"\"ホストから受け取った BlobRef をゼロコピーで開きます。\"\"\"\n"
        << "        return self._conn.open_blob(ref, release=release)\n";

    const std::string ot_sig = "    def open_tensor(self, ref: TensorRef, *, release: " + c_bool +
                               " | None = None) -> SharedTensor:";
    out << "\n"
        << (ot_sig.size() <= 100 ? ot_sig
                                 : "    def open_tensor(\n        self,\n        ref: TensorRef,\n "
                                   "       *,\n        release: " +
                                       c_bool + " | None = None,\n    ) -> SharedTensor:")
        << "\n"
        << "        \"\"\"ホストから受け取った TensorRef をゼロコピーで開きます。\"\"\"\n"
        << "        return self._conn.open_tensor(ref, release=release)\n";

    out << "\n    def add_event_listener(self, cb: EventCallback) -> Callable[[], None]:\n"
        << "        \"\"\"イベント受信リスナーを登録します。戻り値を呼ぶと解除されます。\"\"\"\n"
        << "        return self._conn.add_event_listener(cb)\n";

    out << "\n    def remove_event_listener(self, cb: EventCallback) -> " << c_bool << ":\n"
        << "        \"\"\"登録済みイベント受信リスナーを解除します。\"\"\"\n"
        << "        return self._conn.remove_event_listener(cb)\n";

    const std::string pe_sig = "    " + async_kw + "def poll_event(self, timeout: " + c_float +
                               " | None = 0.0) -> " + c_tuple + "[" + c_str + ", Any] | None:";
    if (pe_sig.size() <= 100) {
        out << "\n" << pe_sig << "\n";
    } else {
        out << "\n    " << async_kw
            << "def poll_event(\n        self,\n        timeout: " << c_float
            << " | None = 0.0,\n    ) -> " << c_tuple << "[" << c_str << ", Any] | None:\n";
    }
    out << "        \"\"\"受信済みイベントを 1 件取り出します。\"\"\"\n"
        << "        return " << await_kw << "self._conn.poll_event" << suffix << "(timeout)\n";

    out << "\n    def close(self) -> None:\n"
        << "        \"\"\"接続を閉じます。\"\"\"\n"
        << "        self._conn.close()\n";

    if (is_async) {
        out << "\n    async def __aenter__(self) -> Self:\n        return self\n"
            << "\n    async def __aexit__(self, *_exc: " << c_obj << ") -> None:\n"
            << "        self.close()\n";
    } else {
        out << "\n    def __enter__(self) -> Self:\n        return self\n"
            << "\n    def __exit__(self, *_exc: " << c_obj << ") -> None:\n"
            << "        self.close()\n";
    }
}

int sort_bucket(const std::string& name) {
    const bool all_const = std::all_of(name.begin(), name.end(), [](unsigned char c) {
        return (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_';
    });
    if (all_const)
        return 0;
    return (!name.empty() && std::isupper(static_cast<unsigned char>(name[0]))) ? 1 : 2;
}

} // namespace

std::string emit_python_init_py(const SchemaIr& ir) {
    EmitterCtx ctx;
    ctx.ir = &ir;
    ctx.needs_base64 = ir_uses(ir, TypeKind::Bytes);
    const bool needs_enum = !ir.enums.empty() || ir_uses(ir, TypeKind::Enum);
    const bool needs_dataclass = !ir.structs.empty() || !ir.unions.empty();
    const bool needs_type_alias = !ir.unions.empty();
    bool needs_cast = false;
    for (const auto& m : ir.methods) {
        if (!m.is_query && m.return_type.has_value() && !m.return_type->nullable) {
            needs_cast = true;
        }
    }
    const bool builtins_shadowed = ir_shadows_class_ident(ir, "builtins");
    ctx.builtins_prefix = builtins_shadowed ? "_viv_builtins" : "builtins";
    const bool field_shadowed = ir_shadows_class_ident(ir, "field");
    ctx.field_fn = field_shadowed ? "_viv_field" : "field";

    std::vector<std::string> exports = {
        "APP_FOLDER",
        "ENV_PREFIX",
        "PACKAGE_NAME",
        "AsyncClient",
        "BlobRef",
        "Client",
        "Events",
        "SharedBlob",
        "SharedTensor",
        "TensorRef",
        "VivariumAuthError",
        "VivariumCancelledError",
        "VivariumConnectionError",
        "VivariumDomainError",
        "VivariumError",
        "VivariumHostError",
        "VivariumInvalidParamsError",
        "VivariumMethodNotFoundError",
        "VivariumRpcError",
        "VivariumSharedMemoryError",
        "VivariumTransactionError",
        "VivariumValidationError",
        "connect",
        "connect_async",
        "discover_sessions",
    };

    std::ostringstream enums_out;
    for (const auto& en : ir.enums) {
        const std::string py = to_pascal_case(en.id);
        exports.push_back(py);
        enums_out << "\n\nclass " << py << "(StrEnum):\n"
                  << "    \"\"\"" << format_docstring(en.summary, py + " 列挙型。") << "\"\"\"\n\n";
        for (const auto& m : en.members) {
            enums_out << "    " << to_upper_snake(m.name) << " = " << esc_py_str(m.wire_name)
                      << "\n";
        }
    }

    std::ostringstream body_out;
    std::map<std::string, const StructSchema*> struct_map;
    for (const auto& s : ir.structs)
        struct_map[s.id] = &s;
    std::unordered_set<std::string> union_ids;
    std::unordered_set<std::string> union_variant_ids;
    for (const auto& u : ir.unions) {
        union_ids.insert(u.id);
        for (const auto& v : u.variants)
            union_variant_ids.insert(v.struct_id);
    }
    std::unordered_set<std::string> direct_struct_ids;
    for (const auto& s : ir.structs) {
        for (const auto& f : s.fields)
            collect_direct_struct_ids(f.type, direct_struct_ids);
    }
    for (const auto& m : ir.methods) {
        for (const auto& p : m.params)
            collect_direct_struct_ids(p.type, direct_struct_ids);
        if (m.return_type.has_value())
            collect_direct_struct_ids(*m.return_type, direct_struct_ids);
        if (!m.throws_type_id.empty() && !union_ids.contains(m.throws_type_id))
            direct_struct_ids.insert(m.throws_type_id);
    }
    for (const auto& ev : ir.events) {
        collect_direct_struct_ids(ev.payload_type, direct_struct_ids);
    }

    for (const auto& s : ir.structs) {
        if (union_variant_ids.contains(s.id) && !direct_struct_ids.contains(s.id))
            continue;
        const std::string cls = to_pascal_case(s.id);
        exports.push_back(cls);
        emit_dataclass(body_out, cls, s, std::nullopt, ctx);
    }

    for (const auto& u : ir.unions) {
        const std::string u_name = to_pascal_case(u.id);
        exports.push_back(u_name);
        std::vector<std::string> variant_names;
        for (const auto& v : u.variants) {
            exports.push_back(v.py_class_name);
            variant_names.push_back(v.py_class_name);
            if (auto it = struct_map.find(v.struct_id); it != struct_map.end()) {
                emit_dataclass(body_out, v.py_class_name, *it->second,
                               std::make_pair(u.discriminator, v.tag), ctx);
            }
        }
        std::string joined;
        for (std::size_t i = 0; i < variant_names.size(); ++i) {
            if (i > 0)
                joined += " | ";
            joined += variant_names[i];
        }
        body_out << "\n\n";
        const std::string single_alias = u_name + ": TypeAlias = " + joined;
        if (single_alias.size() <= 100 || variant_names.size() <= 1) {
            body_out << single_alias << "\n";
        } else {
            body_out << u_name << ": TypeAlias = (\n";
            for (std::size_t i = 0; i < variant_names.size(); ++i) {
                body_out << (i == 0 ? "    " : "    | ") << variant_names[i] << "\n";
            }
            body_out << ")\n";
        }
        body_out << "\n\ndef _from_wire_" << u.id << "(raw: dict[str, Any]) -> " << u_name << ":\n"
                 << "    \"\"\"ワイヤ辞書から判別共用体 " << u_name << " を復元する。\"\"\"\n"
                 << "    tag = raw.get(" << esc_py_str(u.discriminator) << ")\n";
        for (const auto& v : u.variants) {
            body_out << "    if tag == " << esc_py_str(v.tag) << ":\n"
                     << "        return " << v.py_class_name << ".from_wire(raw)\n";
        }
        body_out << "    raise ValueError(f\"未知の判別子です: {tag!r}\")\n";
    }

    // 型付きドメイン例外
    std::set<std::string> thrown_ids;
    for (const auto& m : ir.methods) {
        if (!m.throws_type_id.empty())
            thrown_ids.insert(m.throws_type_id);
    }
    for (const auto& tid : thrown_ids) {
        const std::string detail_py = to_pascal_case(tid);
        const std::string err_cls = detail_py + "Error";
        exports.push_back(err_cls);
        const std::string dec_expr = union_ids.contains(tid) ? ("_from_wire_" + tid + "(data)")
                                                             : (detail_py + ".from_wire(data)");
        body_out << "\n\nclass " << err_cls << "(VivariumDomainError):\n"
                 << "    \"\"\"" << detail_py << " 型のドメインエラー。\"\"\"\n\n"
                 << "    detail: " << detail_py << "\n\n"
                 << "    @classmethod\n"
                 << "    def _decode(cls, message: str, data: Any) -> " << err_cls << ":\n"
                 << "        \"\"\"ワイヤエラー詳細から例外インスタンスを復元する。\"\"\"\n"
                 << "        return cls(message, " << dec_expr << ", data)\n";
    }

    // Events
    body_out << "\n\nclass Events:\n    \"\"\"ホストから配信されるイベントトピック定数。\"\"\"\n\n";
    if (ir.events.empty()) {
        body_out << "    pass\n";
    } else {
        for (const auto& ev : ir.events) {
            body_out << "    " << to_upper_snake(ev.topic) << " = " << esc_py_str(ev.topic) << "\n";
        }
    }
    for (const auto& ev : ir.events) {
        const std::string ev_name = to_pascal_case(ev.topic);
        body_out << "\n\ndef _decode_event_" << ev_name << "(_viv_raw: Any) -> "
                 << ctx.type_hint(ev.payload_type) << ":\n"
                 << "    \"\"\"イベント " << ev.topic << " のペイロードを復元する。\"\"\"\n";
        if (ev.payload_type.nullable) {
            body_out << "    if _viv_raw is None:\n        return None\n";
        }
        append_wrapped_return(body_out, "    ",
                              ctx.from_wire_non_null(ev.payload_type, "_viv_raw"));
    }
    if (ir.events.empty()) {
        body_out << "\n\n_EVENT_DECODERS: dict[str, Callable[[Any], Any]] = {}\n";
    } else {
        body_out << "\n\n_EVENT_DECODERS: dict[str, Callable[[Any], Any]] = {\n";
        for (const auto& ev : ir.events) {
            body_out << "    Events." << to_upper_snake(ev.topic) << ": _decode_event_"
                     << to_pascal_case(ev.topic) << ",\n";
        }
        body_out << "}\n";
    }

    // 名前空間ごとの同期 / 非同期クラス
    std::map<std::string, std::vector<const MethodSchema*>> ns_groups;
    for (const auto& m : ir.methods)
        ns_groups[m.ns].push_back(&m);

    for (const auto& [ns, methods] : ns_groups) {
        if (ns.empty())
            continue;
        std::unordered_set<std::string> ns_shadowed;
        for (const auto* m : methods) {
            const std::string py_m = esc_py_ident(to_snake_case(m->name));
            if (kShadowableBuiltins.contains(py_m))
                ns_shadowed.insert(py_m);
        }
        for (bool is_async : {false, true}) {
            const std::string cls = (is_async ? "Async" : "") + to_pascal_case(ns) + "Namespace";
            body_out << "\n\nclass " << cls << ":\n"
                     << "    \"\"\"" << cls << " 名前空間の RPC メソッド群。\"\"\"\n\n"
                     << "    def __init__(self, conn: RpcConnection) -> None:\n"
                     << "        self._conn = conn\n";
            for (const auto* m : methods) {
                body_out << "\n";
                emit_method(body_out, *m, is_async, ctx, &ns_shadowed);
            }
        }
    }

    // Client / AsyncClient を単一実装で共通生成する。
    std::unordered_set<std::string> client_shadowed;
    for (const auto& [ns, _] : ns_groups) {
        if (ns.empty())
            continue;
        const std::string attr = esc_py_ident(to_snake_case(ns));
        if (kShadowableBuiltins.contains(attr))
            client_shadowed.insert(attr);
    }
    if (auto it = ns_groups.find(""); it != ns_groups.end()) {
        for (const auto* m : it->second) {
            const std::string top = esc_py_ident(to_snake_case(m->name));
            if (kShadowableBuiltins.contains(top))
                client_shadowed.insert(top);
        }
    }
    emit_client_class(body_out, ir, ns_groups, client_shadowed, ctx, /*is_async=*/false);
    emit_client_class(body_out, ir, ns_groups, client_shadowed, ctx, /*is_async=*/true);

    body_out << "\n\ndef discover_sessions(\n"
             << "    *,\n"
             << "    pid: int | None = None,\n"
             << "    window_title: str | None = None,\n"
             << "    session_base_dir: str | os.PathLike[str] | None = None,\n"
             << ") -> list[dict[str, Any]]:\n"
             << "    \"\"\"稼働中のホストセッション一覧を検索します。\"\"\"\n"
             << "    return _discover_sessions(\n"
             << "        APP_FOLDER,\n        PACKAGE_NAME,\n        pid=pid,\n"
             << "        window_title=window_title,\n        session_base_dir=session_base_dir,\n"
             << "    )\n"
             << "\n\ndef connect(\n"
             << "    endpoint: str | None = None,\n"
             << "    token: str | None = None,\n"
             << "    *,\n"
             << "    pid: int | None = None,\n"
             << "    window_title: str | None = None,\n"
             << "    session_base_dir: str | os.PathLike[str] | None = None,\n"
             << ") -> Client:\n"
             << "    \"\"\"同期クライアントでホストへ接続します。\"\"\"\n"
             << "    ep, tok = resolve_connection(\n"
             << "        ENV_PREFIX,\n        APP_FOLDER,\n        PACKAGE_NAME,\n"
             << "        endpoint=endpoint,\n        token=token,\n        pid=pid,\n"
             << "        window_title=window_title,\n        session_base_dir=session_base_dir,\n"
             << "    )\n"
             << "    return Client(RpcConnection(ep, tok, PACKAGE_NAME, "
                "event_decoders=_EVENT_DECODERS))\n"
             << "\n\nasync def connect_async(\n"
             << "    endpoint: str | None = None,\n"
             << "    token: str | None = None,\n"
             << "    *,\n"
             << "    pid: int | None = None,\n"
             << "    window_title: str | None = None,\n"
             << "    session_base_dir: str | os.PathLike[str] | None = None,\n"
             << ") -> AsyncClient:\n"
             << "    \"\"\"非同期（asyncio）クライアントでホストへ接続します。\"\"\"\n"
             << "    ep, tok = resolve_connection(\n"
             << "        ENV_PREFIX,\n        APP_FOLDER,\n        PACKAGE_NAME,\n"
             << "        endpoint=endpoint,\n        token=token,\n        pid=pid,\n"
             << "        window_title=window_title,\n        session_base_dir=session_base_dir,\n"
             << "    )\n"
             << "    conn = await asyncio.to_thread(\n"
             << "        RpcConnection,\n        ep,\n        tok,\n        PACKAGE_NAME,\n"
             << "        event_decoders=_EVENT_DECODERS,\n"
             << "    )\n"
             << "    return AsyncClient(conn)\n";

    std::sort(exports.begin(), exports.end());
    exports.erase(std::unique(exports.begin(), exports.end()), exports.end());
    std::stable_sort(exports.begin(), exports.end(),
                     [](const std::string& a, const std::string& b) {
                         const int ba = sort_bucket(a);
                         const int bb = sort_bucket(b);
                         return ba != bb ? ba < bb : a < b;
                     });
    body_out << "\n\n__all__ = [\n";
    for (const auto& name : exports) {
        body_out << "    " << esc_py_str(name) << ",\n";
    }
    body_out << "]\n";

    // 最終組み立て（型注釈で実際に使ったときだけ import builtins を出力して ruff F401 を防ぐ）。
    std::ostringstream head;
    head << "\"\"\"vivarium-cpp 自動生成 Python ゲスト SDK（直接編集しないでください）。\"\"\"\n\n"
         << "from __future__ import annotations\n\n"
         << "import asyncio\n";
    if (ctx.needs_base64)
        head << "import base64\n";
    if (ctx.used_builtins) {
        head << (builtins_shadowed ? "import builtins as _viv_builtins\n" : "import builtins\n");
    }
    head << "import os\nfrom collections.abc import Callable\n";
    if (needs_dataclass && ctx.needs_field)
        head << (field_shadowed
                     ? "from dataclasses import dataclass\nfrom dataclasses import field as "
                       "_viv_field\n"
                     : "from dataclasses import dataclass, field\n");
    else if (needs_dataclass)
        head << "from dataclasses import dataclass\n";
    if (needs_enum)
        head << (ctx.used_enum_base ? "from enum import Enum, StrEnum\n"
                                    : "from enum import StrEnum\n");
    std::vector<std::string> typing_imports = {"Any", "Self"};
    if (needs_type_alias)
        typing_imports.push_back("TypeAlias");
    if (needs_cast)
        typing_imports.push_back("cast");
    std::sort(typing_imports.begin(), typing_imports.end());
    head << "from typing import ";
    for (std::size_t i = 0; i < typing_imports.size(); ++i) {
        if (i > 0)
            head << ", ";
        head << typing_imports[i];
    }
    head << "\n\n"
         << "from ._errors import (\n"
         << "    VivariumAuthError,\n    VivariumCancelledError,\n    VivariumConnectionError,\n"
         << "    VivariumDomainError,\n    VivariumError,\n    VivariumHostError,\n"
         << "    VivariumInvalidParamsError,\n    VivariumMethodNotFoundError,\n    "
            "VivariumRpcError,\n"
         << "    VivariumSharedMemoryError,\n    VivariumTransactionError,\n    "
            "VivariumValidationError,\n"
         << ")\n"
         << "from ._runtime import (\n"
         << "    AsyncTransactionContext,\n    EventCallback,\n    ProgressCallback,\n"
         << "    RpcConnection,\n    TransactionContext,\n    resolve_connection,\n"
         << ")\n"
         << "from ._runtime import discover_sessions as _discover_sessions\n"
         << "from ._shm import BlobRef, SharedBlob, SharedTensor, TensorRef\n\n"
         << "PACKAGE_NAME = " << esc_py_str(ir.package_name) << "\n"
         << "ENV_PREFIX = " << esc_py_str(ir.env_prefix) << "\n"
         << "APP_FOLDER = " << esc_py_str(ir.app_folder) << "\n";
    if (ctx.needs_unset_sentinel)
        head << "_VIV_UNSET: Any = object()\n";

    std::ostringstream helpers_out;
    for (const auto& def : ctx.helper_defs) {
        helpers_out << "\n\n" << def << "\n";
    }

    return head.str() + enums_out.str() + helpers_out.str() + body_out.str();
}

} // namespace vivarium::internal
