/**
 * @file wire_codec.cpp
 * @brief LSP フレーミングおよびキー順序非依存の JSON-RPC 2.0 厳密フレーム検証実装です。
 */
#include "internal/wire_codec.hpp"

#include <algorithm>
#include <cctype>
#include <charconv>
#include <cmath>
#include <limits>
#include <vector>

namespace vivarium::internal {

namespace {

std::string to_lower_ascii(std::string_view s) {
    std::string out(s);
    for (char& ch : out) {
        ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    }
    return out;
}

std::string_view trim_ascii(std::string_view s) {
    while (!s.empty() && (s.front() == ' ' || s.front() == '\t' || s.front() == '\r')) {
        s.remove_prefix(1);
    }
    while (!s.empty() && (s.back() == ' ' || s.back() == '\t' || s.back() == '\r')) {
        s.remove_suffix(1);
    }
    return s;
}

std::size_t skip_json_string(std::string_view s, std::size_t start_quote) {
    std::size_t i = start_quote + 1;
    while (i < s.size()) {
        if (s[i] == '\\') {
            i += 2;
            continue;
        }
        if (s[i] == '"') {
            return i + 1;
        }
        ++i;
    }
    return std::string_view::npos;
}

} // namespace

std::string encode_lsp_frame(std::string_view body) {
    std::string frame;
    frame.reserve(body.size() + 40);
    frame += "Content-Length: ";
    frame += std::to_string(body.size());
    frame += "\r\n\r\n";
    frame += body;
    return frame;
}

bool read_lsp_frame(const std::function<std::size_t(char*, std::size_t)>& read_some,
                    std::string& buffer, std::size_t max_frame_bytes, std::string& out_body,
                    std::string& out_error) {
    out_body.clear();
    out_error.clear();

    while (true) {
        const std::size_t sep = buffer.find("\r\n\r\n");
        if (sep != std::string::npos) {
            if (sep > kMaxHeaderBytes) {
                out_error = "LSP ヘッダーが上限を超えました。";
                return false;
            }
            const std::size_t body_start = sep + 4;
            const std::string_view header_sv(buffer.data(), sep);

            std::optional<std::size_t> content_length;
            std::size_t pos = 0;
            while (pos < header_sv.size()) {
                const std::size_t line_end = header_sv.find("\r\n", pos);
                const std::string_view line = header_sv.substr(
                    pos,
                    line_end == std::string_view::npos ? header_sv.size() - pos : line_end - pos);
                pos = line_end == std::string_view::npos ? header_sv.size() : line_end + 2;

                const std::size_t colon = line.find(':');
                if (colon == std::string_view::npos) {
                    continue;
                }
                const std::string key = to_lower_ascii(trim_ascii(line.substr(0, colon)));
                if (key == "content-length") {
                    if (content_length.has_value()) {
                        out_error = "重複する Content-Length ヘッダーが含まれています。";
                        return false;
                    }
                    const std::string_view val = trim_ascii(line.substr(colon + 1));
                    std::size_t parsed = 0;
                    const auto [ptr, ec] =
                        std::from_chars(val.data(), val.data() + val.size(), parsed);
                    if (ec != std::errc{} || ptr != val.data() + val.size()) {
                        out_error = "不正な Content-Length ヘッダーです。";
                        return false;
                    }
                    content_length = parsed;
                }
            }

            if (!content_length.has_value() || *content_length > max_frame_bytes) {
                out_error = "Content-Length が欠落しているか上限を超えています。";
                return false;
            }
            const std::size_t target = *content_length;
            out_body.resize(target);
            const std::size_t avail = buffer.size() - body_start;
            const std::size_t copied = std::min(avail, target);
            if (copied > 0) {
                std::memcpy(out_body.data(), buffer.data() + body_start, copied);
            }
            buffer.erase(0, body_start + copied);
            // 残りの本文は中間バッファを介さず out_body へ直接読み込む。
            std::size_t filled = copied;
            while (filled < target) {
                const std::size_t want = std::min(target - filled, std::size_t{1024} * 1024);
                const std::size_t n = read_some(out_body.data() + filled, want);
                if (n == 0) {
                    out_error = "フレーム本文受信中に接続が切断されました。";
                    return false;
                }
                filled += n;
            }
            return true;
        }

        if (buffer.size() > kMaxHeaderBytes) {
            out_error = "LSP ヘッダーが上限を超えました。";
            return false;
        }
        char tmp[65536];
        const std::size_t n = read_some(tmp, sizeof(tmp));
        if (n == 0) {
            if (!buffer.empty()) {
                out_error = "フレームヘッダー受信中に接続が切断されました。";
            }
            return false;
        }
        buffer.append(tmp, n);
    }
}

nlohmann::json try_extract_raw_json_id(std::string_view raw) {
    // ネストされた "id" を誤救出しないようルート直下（depth == 1）のみを検査する。
    std::size_t i = 0;
    int depth = 0;
    while (i < raw.size()) {
        const char ch = raw[i];
        if (ch == ' ' || ch == '\t' || ch == '\r' || ch == '\n') {
            ++i;
            continue;
        }
        if (ch == '{' || ch == '[') {
            ++depth;
            ++i;
            continue;
        }
        if (ch == '}' || ch == ']') {
            --depth;
            ++i;
            continue;
        }
        if (ch == '"') {
            const std::size_t str_end = skip_json_string(raw, i);
            if (str_end == std::string_view::npos) {
                return nullptr;
            }
            const std::string_view key = raw.substr(i + 1, str_end - i - 2);
            i = str_end;
            if (depth != 1 || key != "id") {
                continue;
            }
            while (i < raw.size() &&
                   (raw[i] == ' ' || raw[i] == '\t' || raw[i] == '\r' || raw[i] == '\n')) {
                ++i;
            }
            if (i >= raw.size() || raw[i] != ':') {
                continue;
            }
            ++i;
            while (i < raw.size() &&
                   (raw[i] == ' ' || raw[i] == '\t' || raw[i] == '\r' || raw[i] == '\n')) {
                ++i;
            }
            if (i >= raw.size()) {
                return nullptr;
            }
            std::size_t val_end = i;
            if (raw[i] == '"') {
                val_end = skip_json_string(raw, i);
                if (val_end == std::string_view::npos) {
                    return nullptr;
                }
            } else {
                while (val_end < raw.size() && raw[val_end] != ',' && raw[val_end] != '}' &&
                       raw[val_end] != ']' && raw[val_end] != ' ' && raw[val_end] != '\t' &&
                       raw[val_end] != '\r' && raw[val_end] != '\n') {
                    ++val_end;
                }
            }
            const auto token = raw.substr(i, val_end - i);
            auto parsed = nlohmann::json::parse(token.begin(), token.end(), nullptr, false);
            if (parsed.is_discarded()) {
                return nullptr;
            }
            if (parsed.is_string() || parsed.is_number_integer() || parsed.is_number_unsigned() ||
                parsed.is_null()) {
                return parsed;
            }
            return nullptr;
        }
        ++i;
    }
    return nullptr;
}

bool try_parse_session_frame(std::string_view frame, ParsedSessionFrame& out_parsed,
                             ErrorCode& out_error_code, nlohmann::json& out_error_id,
                             std::string& out_error_msg) {
    out_parsed = {};
    out_error_code = ErrorCode::InvalidRequest;
    out_error_id = nullptr;
    out_error_msg.clear();

    nlohmann::json doc = nlohmann::json::parse(frame.begin(), frame.end(), nullptr, false);
    if (doc.is_discarded()) {
        out_error_code = ErrorCode::ParseError;
        out_error_id = try_extract_raw_json_id(frame);
        out_error_msg = "JSON 解析エラーが発生しました。";
        return false;
    }
    if (!doc.is_object()) {
        out_error_code = ErrorCode::InvalidRequest;
        out_error_id = try_extract_raw_json_id(frame);
        out_error_msg = "JSON-RPC オブジェクトが必要です。";
        return false;
    }

    // キー順序に依存せず id を先に回収し、全フィールドの検証エラーへ正しい id を返す。
    bool invalid_id = false;
    const auto id_it = doc.find("id");
    if (id_it != doc.end()) {
        if (id_it->is_null()) {
            // JSON-RPC 2.0 では明示的な "id": null は通知ではなくリクエスト扱いとする。
            out_parsed.wire_id = nlohmann::json(nullptr);
            out_parsed.wire_id_key = "null";
        } else if (id_it->is_string() || id_it->is_number_integer() ||
                   id_it->is_number_unsigned()) {
            out_parsed.wire_id = *id_it;
            out_parsed.wire_id_key = id_it->dump();
        } else {
            invalid_id = true;
        }
    }
    if (invalid_id) {
        out_error_id = nullptr;
        out_error_msg = "id は整数、文字列、または null である必要があります。";
        return false;
    }

    const nlohmann::json rescued_id = out_parsed.wire_id.value_or(nlohmann::json(nullptr));

    const auto ver_it = doc.find("jsonrpc");
    if (ver_it == doc.end() || !ver_it->is_string() || ver_it->get<std::string>() != "2.0") {
        out_error_id = rescued_id;
        out_error_msg = "jsonrpc バージョンは '2.0' である必要があります。";
        return false;
    }

    const auto method_it = doc.find("method");
    if (method_it == doc.end() || !method_it->is_string()) {
        out_error_id = rescued_id;
        out_error_msg = "method は空でない文字列である必要があります。";
        return false;
    }
    out_parsed.method = method_it->get<std::string>();
    if (trim_ascii(out_parsed.method).empty()) {
        out_error_id = rescued_id;
        out_error_msg = "method は空でない文字列である必要があります。";
        return false;
    }

    const auto params_it = doc.find("params");
    if (params_it != doc.end()) {
        out_parsed.params = *params_it;
    } else {
        out_parsed.params = nlohmann::json::object();
    }

    const auto tx_it = doc.find("txId");
    if (tx_it != doc.end() && !tx_it->is_null()) {
        if (!tx_it->is_number_unsigned()) {
            out_error_id = rescued_id;
            out_error_msg = "txId は符号なし整数である必要があります。";
            return false;
        }
        out_parsed.tx_id = tx_it->get<std::uint64_t>();
    }

    return true;
}

std::string build_ok_response(const nlohmann::json& wire_id, const nlohmann::json& result) {
    nlohmann::json msg = {
        {"jsonrpc", "2.0"},
        {"id", wire_id},
        {"result", result},
    };
    return encode_lsp_frame(msg.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace));
}

std::string build_error_response(const nlohmann::json& wire_id, ErrorCode code,
                                 std::string_view message, const nlohmann::json& data) {
    nlohmann::json err = {
        {"code", static_cast<std::int32_t>(code)},
        {"message", std::string(message)},
    };
    if (!data.is_null()) {
        err["data"] = data;
    }
    nlohmann::json msg = {
        {"jsonrpc", "2.0"},
        {"id", wire_id},
        {"error", std::move(err)},
    };
    return encode_lsp_frame(msg.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace));
}

std::string build_event_notification(std::string_view topic, const nlohmann::json& payload) {
    nlohmann::json msg = {
        {"jsonrpc", "2.0"},
        {"method", "rpc.event"},
        {"params", {{"topic", std::string(topic)}, {"payload", payload}}},
    };
    return encode_lsp_frame(msg.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace));
}

std::string build_progress_notification(const nlohmann::json& wire_id, double progress,
                                        const std::string& message) {
    const double clamped = std::isfinite(progress) ? std::clamp(progress, 0.0, 1.0) : 0.0;
    nlohmann::json params = {
        {"id", wire_id},
        {"progress", clamped},
    };
    if (!message.empty()) {
        params["message"] = message;
    }
    nlohmann::json msg = {
        {"jsonrpc", "2.0"},
        {"method", "$/progress"},
        {"params", std::move(params)},
    };
    return encode_lsp_frame(msg.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace));
}

} // namespace vivarium::internal
