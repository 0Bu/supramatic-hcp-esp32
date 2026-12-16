// SPDX-License-Identifier: MIT
#pragma once

#include "garage_state.hpp"
#include "diagnostic_report.hpp"
#include "json_syntax.hpp"
#include "syslog_policy.hpp"

#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>

// Pure, hardware-free core of the MCP endpoint (POST /mcp).
// Streamable HTTP transport, stateless profile, JSON-RPC 2.0.
namespace supramatic::mcp {

// JSON-RPC 2.0 error codes used by the endpoint.
inline constexpr int kJsonRpcParseError     = -32700;
inline constexpr int kJsonRpcInvalidRequest = -32600;
inline constexpr int kJsonRpcMethodNotFound = -32601;
inline constexpr int kJsonRpcInvalidParams  = -32602;
inline constexpr int kJsonRpcInternalError  = -32603;

// MCP protocol revisions supported by this server.
inline constexpr const char* kMcpSupportedVersions[] = {"2025-06-18", "2025-03-26"};

inline const char* mcp_negotiate_version(const char* requested) noexcept {
    if (requested) {
        for (const char* v : kMcpSupportedVersions) {
            if (std::strcmp(requested, v) == 0) return v;
        }
    }
    return kMcpSupportedVersions[0];
}

enum class McpMethod {
    Initialize,
    ToolsList,
    ToolsCall,
    Ping,
    Notification,
    Unknown,
};

inline McpMethod mcp_method_from(const char* m) noexcept {
    if (!m) return McpMethod::Unknown;
    if (std::strcmp(m, "initialize") == 0) return McpMethod::Initialize;
    if (std::strcmp(m, "tools/list") == 0) return McpMethod::ToolsList;
    if (std::strcmp(m, "tools/call") == 0) return McpMethod::ToolsCall;
    if (std::strcmp(m, "ping") == 0) return McpMethod::Ping;
    if (std::strncmp(m, "notifications/", 14) == 0) return McpMethod::Notification;
    return McpMethod::Unknown;
}

enum class ToolKind {
    GetDiagnostics,
    GetDoorState,
    GetSyslogStatus,
    GetOtaStatus,
};

struct ToolInfo {
    ToolKind    kind;
    const char* name;
    const char* description;
};

inline constexpr ToolInfo kTools[] = {
    {ToolKind::GetDiagnostics, "get_diagnostics",
     "Full system, HCP bus, crash dump, and memory diagnostic report."},
    {ToolKind::GetDoorState, "get_door_state",
     "Current door state, position, light, obstruction, and HCP bus freshness."},
    {ToolKind::GetSyslogStatus, "get_syslog_status",
     "Syslog forwarding configuration, UDP state, advisory reachability probe, and packet "
     "counters."},
    {ToolKind::GetOtaStatus, "get_ota_status",
     "Current OTA running slot, update state, and flash details."},
};

inline const ToolInfo* tool_from_name(const char* name) noexcept {
    if (!name) return nullptr;
    for (const auto& t : kTools) {
        if (std::strcmp(t.name, name) == 0) return &t;
    }
    return nullptr;
}

inline constexpr size_t kMaxStringIdBytes = 64;

enum class RpcIdKind { Missing, Number, String };
enum class RpcIdStatus { Missing, Valid, Invalid };

struct RpcId {
    int64_t   number{};
    char      string[kMaxStringIdBytes + 1]{};
    RpcIdKind kind{RpcIdKind::Missing};
};

static_assert(sizeof(RpcId) <= 80, "RPC id snapshot must remain fixed and small");

inline constexpr size_t kRpcIdJsonBytes = 6 * kMaxStringIdBytes + 3;

inline int emit_json_string(char* out, size_t cap, const char* value) noexcept {
    if (!out || cap < 3) return -1;
    static constexpr char hex[] = "0123456789abcdef";
    size_t                used  = 0;
    out[used++]                 = '"';
    for (const auto* p = reinterpret_cast<const unsigned char*>(value); *p; ++p) {
        const auto   byte  = *p;
        const size_t width = byte < 0x20 ? 6 : (byte == '"' || byte == '\\') ? 2 : 1;
        if (width + 2 > cap - used) return -1;
        if (width == 6) {
            out[used++] = '\\';
            out[used++] = 'u';
            out[used++] = '0';
            out[used++] = '0';
            out[used++] = hex[byte >> 4];
            out[used++] = hex[byte & 15];
        } else {
            if (width == 2) out[used++] = '\\';
            out[used++] = static_cast<char>(byte);
        }
    }
    out[used++] = '"';
    out[used]   = '\0';
    return static_cast<int>(used);
}

inline int emit_id(char* out, size_t cap, const RpcId& id) noexcept {
    if (!out || cap == 0) return -1;
    if (id.kind == RpcIdKind::String) return emit_json_string(out, cap, id.string);
    const int count = id.kind == RpcIdKind::Number
                          ? std::snprintf(out, cap, "%lld", static_cast<long long>(id.number))
                          : std::snprintf(out, cap, "null");
    return count >= 0 && static_cast<size_t>(count) < cap ? count : -1;
}

enum class RequestStatus {
    Valid,
    Notification,
    ParseError,
    TooDeep,
    UnsupportedNul,
    TooManyValues,
    BatchNotSupported,
    InvalidObject,
    InvalidRequest,
    DuplicateKey,
    OversizedField,
    TooManyKeys,
    MalformedKey,
    InvalidId,
    InvalidVersion,
    MissingMethod,
    MethodNotFound,
    InvalidParams,
};

struct McpRequest {
    RpcId           id{};
    RpcIdStatus     id_status{RpcIdStatus::Missing};
    RequestStatus   status{RequestStatus::InvalidObject};
    McpMethod       method{McpMethod::Unknown};
    const ToolInfo* tool{nullptr};
    char            protocol_version[32]{};
    const char*     error_message{nullptr};
    int             error_code{kJsonRpcInvalidRequest};
};

namespace detail {

inline void skip_ws(const char*& cur, const char* end) noexcept {
    while (cur < end && (*cur == ' ' || *cur == '\t' || *cur == '\r' || *cur == '\n')) ++cur;
}

inline bool decode_string(const char*& cur, const char* end, char* out, size_t cap,
                          size_t& len) noexcept {
    if (cur == end || *cur != '"') return false;
    ++cur;
    len = 0;
    while (cur < end) {
        char c = *cur++;
        if (c == '"') {
            if (len < cap) out[len] = '\0';
            return true;
        }
        if (static_cast<unsigned char>(c) < 0x20) return false;
        if (c == '\\') {
            if (cur == end) return false;
            char esc = *cur++;
            switch (esc) {
            case '"':
            case '\\':
            case '/':
                c = esc;
                break;
            case 'b':
                c = '\b';
                break;
            case 'f':
                c = '\f';
                break;
            case 'n':
                c = '\n';
                break;
            case 'r':
                c = '\r';
                break;
            case 't':
                c = '\t';
                break;
            case 'u': {
                auto parse_hex4 = [&](uint16_t& out_val) -> bool {
                    if (end - cur < 4) return false;
                    uint16_t v = 0;
                    for (int i = 0; i < 4; ++i) {
                        const char h = *cur++;
                        uint8_t    d = 0;
                        if (h >= '0' && h <= '9')
                            d = static_cast<uint8_t>(h - '0');
                        else if (h >= 'a' && h <= 'f')
                            d = static_cast<uint8_t>(h - 'a' + 10);
                        else if (h >= 'A' && h <= 'F')
                            d = static_cast<uint8_t>(h - 'A' + 10);
                        else
                            return false;
                        v = static_cast<uint16_t>((v << 4) | d);
                    }
                    out_val = v;
                    return true;
                };
                uint16_t val = 0;
                if (!parse_hex4(val) || val == 0) return false;
                if (val >= 0xdc00 && val <= 0xdfff) return false;
                if (val >= 0xd800 && val <= 0xdbff) {
                    if (end - cur < 2 || cur[0] != '\\' || cur[1] != 'u') return false;
                    cur += 2;
                    uint16_t low = 0;
                    if (!parse_hex4(low) || low < 0xdc00 || low > 0xdfff) return false;
                    const uint32_t cp = 0x10000U + ((static_cast<uint32_t>(val - 0xd800U) << 10) |
                                                    static_cast<uint32_t>(low - 0xdc00U));
                    if (len + 4 >= cap) return false;
                    out[len++] = static_cast<char>(0xf0 | (cp >> 18));
                    out[len++] = static_cast<char>(0x80 | ((cp >> 12) & 0x3f));
                    out[len++] = static_cast<char>(0x80 | ((cp >> 6) & 0x3f));
                    out[len++] = static_cast<char>(0x80 | (cp & 0x3f));
                    continue;
                }
                if (val < 0x80) {
                    c = static_cast<char>(val);
                } else if (val < 0x800) {
                    if (len + 2 >= cap) return false;
                    out[len++] = static_cast<char>(0xc0 | (val >> 6));
                    out[len++] = static_cast<char>(0x80 | (val & 0x3f));
                    continue;
                } else {
                    if (len + 3 >= cap) return false;
                    out[len++] = static_cast<char>(0xe0 | (val >> 12));
                    out[len++] = static_cast<char>(0x80 | ((val >> 6) & 0x3f));
                    out[len++] = static_cast<char>(0x80 | (val & 0x3f));
                    continue;
                }
                break;
            }
            default:
                return false;
            }
        }
        if (len + 1 >= cap) return false;
        out[len++] = c;
    }
    return false;
}

inline bool skip_string(const char*& cur, const char* end) noexcept {
    if (cur >= end || *cur != '"') return false;
    ++cur;
    while (cur < end) {
        const char c = *cur++;
        if (c == '"') return true;
        if (static_cast<unsigned char>(c) < 0x20) return false;
        if (c == '\\') {
            if (cur >= end) return false;
            const char esc = *cur++;
            if (esc == 'u') {
                if (end - cur < 4) return false;
                cur += 4;
            }
        }
    }
    return false;
}

inline bool skip_value(const char*& cur, const char* end) noexcept {
    skip_ws(cur, end);
    if (cur >= end) return false;
    if (*cur == '"') return skip_string(cur, end);
    if (*cur == '{') {
        ++cur;
        int depth = 1;
        while (cur < end && depth > 0) {
            if (*cur == '"') {
                if (!skip_string(cur, end)) return false;
            } else {
                if (*cur == '{')
                    ++depth;
                else if (*cur == '}')
                    --depth;
                ++cur;
            }
        }
        return depth == 0;
    }
    if (*cur == '[') {
        ++cur;
        int depth = 1;
        while (cur < end && depth > 0) {
            if (*cur == '"') {
                if (!skip_string(cur, end)) return false;
            } else {
                if (*cur == '[')
                    ++depth;
                else if (*cur == ']')
                    --depth;
                ++cur;
            }
        }
        return depth == 0;
    }
    while (cur < end && *cur != ',' && *cur != '}' && *cur != ']' && *cur != ' ' && *cur != '\t' &&
           *cur != '\r' && *cur != '\n') {
        ++cur;
    }
    return true;
}

} // namespace detail

inline McpRequest parse_request(const char* data, size_t len) noexcept {
    McpRequest req{};

    const auto syntax = json::json_syntax_status(data, len, json::kJsonMaxRequestValues);
    if (syntax == json::JsonSyntaxStatus::Malformed) {
        req.status        = RequestStatus::ParseError;
        req.error_code    = kJsonRpcParseError;
        req.error_message = "parse error";
        return req;
    }
    if (syntax == json::JsonSyntaxStatus::TooDeep) {
        req.status        = RequestStatus::TooDeep;
        req.error_code    = kJsonRpcInvalidRequest;
        req.error_message = "JSON nesting too deep";
        return req;
    }
    if (syntax == json::JsonSyntaxStatus::UnsupportedNul) {
        req.status        = RequestStatus::UnsupportedNul;
        req.error_code    = kJsonRpcInvalidRequest;
        req.error_message = "JSON NUL escape not supported";
        return req;
    }
    if (syntax == json::JsonSyntaxStatus::TooManyValues) {
        req.status        = RequestStatus::TooManyValues;
        req.error_code    = kJsonRpcInvalidRequest;
        req.error_message = "too many JSON values";
        return req;
    }

    const char* cur = data;
    const char* end = data ? data + len : nullptr;
    detail::skip_ws(cur, end);
    if (!cur || cur >= end) {
        req.status        = RequestStatus::InvalidObject;
        req.error_code    = kJsonRpcInvalidRequest;
        req.error_message = "invalid request";
        return req;
    }
    if (*cur == '[') {
        req.status        = RequestStatus::BatchNotSupported;
        req.error_code    = kJsonRpcInvalidRequest;
        req.error_message = "batching not supported";
        return req;
    }
    if (*cur != '{') {
        req.status        = RequestStatus::InvalidObject;
        req.error_code    = kJsonRpcInvalidRequest;
        req.error_message = "invalid request";
        return req;
    }
    ++cur;

    const auto raw_numeric_id = json::json_top_level_numeric_id(data, len);

    char   seen_keys[16][32]{};
    size_t seen_count       = 0;
    bool   duplicate_key    = false;
    bool   oversized_field  = false;
    bool   too_many_keys    = false;
    bool   malformed_key    = false;
    bool   malformed_params = false;
    size_t id_key_count     = 0;
    bool   has_jsonrpc      = false;
    bool   valid_jsonrpc    = false;
    bool   has_method       = false;
    char   method_buf[64]{};
    char   tool_buf[64]{};

    detail::skip_ws(cur, end);
    while (cur < end && *cur != '}') {
        if (*cur != '"') {
            malformed_key = true;
            break;
        }
        char        key[32]{};
        size_t      klen   = 0;
        const char* kstart = cur;
        bool        key_ok = detail::decode_string(cur, end, key, sizeof(key), klen);
        if (!key_ok) {
            const char* skip_cur = kstart;
            if (detail::skip_string(skip_cur, end)) {
                oversized_field = true;
                cur             = skip_cur;
            } else {
                malformed_key = true;
                break;
            }
        } else {
            for (size_t i = 0; i < seen_count; ++i) {
                if (std::strcmp(seen_keys[i], key) == 0) {
                    duplicate_key = true;
                    break;
                }
            }
            if (seen_count < sizeof(seen_keys) / sizeof(seen_keys[0])) {
                std::memcpy(seen_keys[seen_count++], key, sizeof(key));
            } else {
                too_many_keys = true;
            }
        }

        detail::skip_ws(cur, end);
        if (cur >= end || *cur != ':') break;
        ++cur;
        detail::skip_ws(cur, end);

        if (!key_ok) {
            detail::skip_value(cur, end);
        } else if (std::strcmp(key, "id") == 0) {
            ++id_key_count;
            if (cur < end && *cur == '"') {
                const char* vstart = cur;
                size_t      id_len = 0;
                if (detail::decode_string(cur, end, req.id.string, sizeof(req.id.string), id_len) &&
                    id_len <= kMaxStringIdBytes) {
                    req.id.kind   = RpcIdKind::String;
                    req.id_status = RpcIdStatus::Valid;
                } else {
                    req.id_status = RpcIdStatus::Invalid;
                    cur           = vstart;
                    detail::skip_string(cur, end);
                }
            } else if (cur < end && (*cur == '-' || (*cur >= '0' && *cur <= '9'))) {
                if (raw_numeric_id.status == json::JsonRawNumberStatus::ValidInteger) {
                    req.id.kind   = RpcIdKind::Number;
                    req.id.number = raw_numeric_id.value;
                    req.id_status = RpcIdStatus::Valid;
                } else {
                    req.id_status = RpcIdStatus::Invalid;
                }
                detail::skip_value(cur, end);
            } else {
                req.id_status = RpcIdStatus::Invalid;
                detail::skip_value(cur, end);
            }
        } else if (std::strcmp(key, "jsonrpc") == 0) {
            has_jsonrpc = true;
            if (cur < end && *cur == '"') {
                const char* vstart = cur;
                char        ver[16]{};
                size_t      vlen = 0;
                if (detail::decode_string(cur, end, ver, sizeof(ver), vlen) &&
                    std::strcmp(ver, "2.0") == 0) {
                    valid_jsonrpc = true;
                } else {
                    cur = vstart;
                    detail::skip_string(cur, end);
                }
            } else {
                detail::skip_value(cur, end);
            }
        } else if (std::strcmp(key, "method") == 0) {
            if (cur < end && *cur == '"') {
                const char* vstart = cur;
                size_t      mlen   = 0;
                if (detail::decode_string(cur, end, method_buf, sizeof(method_buf), mlen)) {
                    has_method = true;
                    req.method = mcp_method_from(method_buf);
                } else {
                    cur = vstart;
                    detail::skip_string(cur, end);
                    has_method = true;
                    req.method = McpMethod::Unknown;
                }
            } else {
                detail::skip_value(cur, end);
            }
        } else if (std::strcmp(key, "params") == 0) {
            if (cur < end && *cur == '{') {
                ++cur;
                char   pkey_seen[8][32]{};
                size_t pkey_count = 0;
                detail::skip_ws(cur, end);
                while (cur < end && *cur != '}') {
                    if (*cur != '"') {
                        malformed_key = true;
                        break;
                    }
                    char        pkey[32]{};
                    size_t      pklen   = 0;
                    const char* pkstart = cur;
                    bool pkey_ok = detail::decode_string(cur, end, pkey, sizeof(pkey), pklen);
                    if (!pkey_ok) {
                        const char* skip_cur = pkstart;
                        if (detail::skip_string(skip_cur, end)) {
                            oversized_field = true;
                            cur             = skip_cur;
                        } else {
                            malformed_key = true;
                            break;
                        }
                    } else {
                        for (size_t p = 0; p < pkey_count; ++p) {
                            if (std::strcmp(pkey_seen[p], pkey) == 0) duplicate_key = true;
                        }
                        if (pkey_count < sizeof(pkey_seen) / sizeof(pkey_seen[0])) {
                            std::memcpy(pkey_seen[pkey_count++], pkey, sizeof(pkey));
                        } else {
                            too_many_keys = true;
                        }
                    }
                    detail::skip_ws(cur, end);
                    if (cur >= end || *cur != ':') break;
                    ++cur;
                    detail::skip_ws(cur, end);
                    if (!pkey_ok) {
                        detail::skip_value(cur, end);
                    } else if (std::strcmp(pkey, "protocolVersion") == 0) {
                        if (cur < end && *cur == '"') {
                            const char* vstart = cur;
                            size_t      pvlen  = 0;
                            if (!detail::decode_string(cur, end, req.protocol_version,
                                                       sizeof(req.protocol_version), pvlen)) {
                                cur = vstart;
                                detail::skip_string(cur, end);
                                req.protocol_version[0] = '\0';
                                oversized_field         = true;
                            }
                        } else {
                            detail::skip_value(cur, end);
                            malformed_params = true;
                        }
                    } else if (std::strcmp(pkey, "name") == 0) {
                        if (cur < end && *cur == '"') {
                            const char* vstart = cur;
                            size_t      tlen   = 0;
                            if (!detail::decode_string(cur, end, tool_buf, sizeof(tool_buf),
                                                       tlen)) {
                                cur = vstart;
                                detail::skip_string(cur, end);
                                tool_buf[0]     = '\0';
                                oversized_field = true;
                            }
                        } else {
                            detail::skip_value(cur, end);
                            tool_buf[0]      = '\0';
                            malformed_params = true;
                        }
                    } else {
                        detail::skip_value(cur, end);
                    }
                    detail::skip_ws(cur, end);
                    if (cur < end && *cur == ',') ++cur;
                    detail::skip_ws(cur, end);
                }
                if (cur < end && *cur == '}') ++cur;
            } else {
                detail::skip_value(cur, end);
            }
        } else {
            detail::skip_value(cur, end);
        }

        detail::skip_ws(cur, end);
        if (cur < end && *cur == ',') ++cur;
        detail::skip_ws(cur, end);
    }

    if (id_key_count > 1) {
        req.id        = {};
        req.id_status = RpcIdStatus::Invalid;
        duplicate_key = true;
    }

    auto sanitize_id = [&]() {
        if (id_key_count != 1 || req.id_status != RpcIdStatus::Valid) {
            req.id        = {};
            req.id_status = id_key_count == 0 ? RpcIdStatus::Missing : RpcIdStatus::Invalid;
        }
    };

    if (duplicate_key) {
        sanitize_id();
        req.status        = RequestStatus::DuplicateKey;
        req.error_code    = kJsonRpcInvalidRequest;
        req.error_message = "duplicate JSON key";
        return req;
    }

    if (malformed_key) {
        sanitize_id();
        req.status        = RequestStatus::MalformedKey;
        req.error_code    = kJsonRpcInvalidRequest;
        req.error_message = "malformed JSON key";
        return req;
    }

    if (too_many_keys) {
        sanitize_id();
        req.status        = RequestStatus::TooManyKeys;
        req.error_code    = kJsonRpcInvalidRequest;
        req.error_message = "too many JSON keys";
        return req;
    }

    if (oversized_field) {
        sanitize_id();
        req.status        = RequestStatus::OversizedField;
        req.error_code    = kJsonRpcInvalidRequest;
        req.error_message = "oversized JSON field";
        return req;
    }

    if (req.id_status == RpcIdStatus::Invalid) {
        req.id            = {};
        req.status        = RequestStatus::InvalidId;
        req.error_code    = kJsonRpcInvalidRequest;
        req.error_message = "invalid or oversized id";
        return req;
    }

    if (!has_jsonrpc || !valid_jsonrpc) {
        req.status        = RequestStatus::InvalidVersion;
        req.error_code    = kJsonRpcInvalidRequest;
        req.error_message = "jsonrpc must be \"2.0\"";
        return req;
    }

    if (req.id_status == RpcIdStatus::Missing) {
        if (has_method) {
            req.status = RequestStatus::Notification;
            return req;
        }
        req.status        = RequestStatus::MissingMethod;
        req.error_code    = kJsonRpcInvalidRequest;
        req.error_message = "missing method";
        return req;
    }

    if (req.method == McpMethod::Notification) {
        req.status        = RequestStatus::InvalidRequest;
        req.error_code    = kJsonRpcInvalidRequest;
        req.error_message = "notification must not have an id";
        return req;
    }

    if (!has_method) {
        req.status        = RequestStatus::MissingMethod;
        req.error_code    = kJsonRpcInvalidRequest;
        req.error_message = "missing method";
        return req;
    }

    if (req.method == McpMethod::Unknown) {
        req.status        = RequestStatus::MethodNotFound;
        req.error_code    = kJsonRpcMethodNotFound;
        req.error_message = "method not found";
        return req;
    }

    if (req.method == McpMethod::ToolsCall) {
        req.tool = tool_from_name(tool_buf);
        if (malformed_params || !req.tool) {
            req.status        = RequestStatus::InvalidParams;
            req.error_code    = kJsonRpcInvalidParams;
            req.error_message = "unknown tool";
            return req;
        }
    }

    if (malformed_params) {
        req.status        = RequestStatus::InvalidParams;
        req.error_code    = kJsonRpcInvalidParams;
        req.error_message = "invalid params";
        return req;
    }

    req.status = RequestStatus::Valid;
    return req;
}

// ─── Envelopes & Response Builders ─────────────────────────────────────────────

inline int build_error_envelope(char* out, size_t cap, const RpcId& id, int code,
                                const char* message) noexcept {
    char id_str[kRpcIdJsonBytes]{};
    if (emit_id(id_str, sizeof(id_str), id) < 0) return -1;
    return std::snprintf(
        out, cap, "{\"jsonrpc\":\"2.0\",\"id\":%s,\"error\":{\"code\":%d,\"message\":\"%s\"}}",
        id_str, code, message ? message : "");
}

inline int build_initialize_result(char* out, size_t cap, const RpcId& id,
                                   const char* protocol_version, const char* app_version) noexcept {
    char id_str[kRpcIdJsonBytes]{};
    if (emit_id(id_str, sizeof(id_str), id) < 0) return -1;
    return std::snprintf(
        out, cap,
        "{\"jsonrpc\":\"2.0\",\"id\":%s,\"result\":{"
        "\"protocolVersion\":\"%s\","
        "\"capabilities\":{\"tools\":{}},"
        "\"serverInfo\":{\"name\":\"supramatic-hcp-esp32\",\"version\":\"%s\"},"
        "\"instructions\":\"Hörmann Supramatic HCP bridge: read-only diagnostics and status.\"}}",
        id_str, protocol_version ? protocol_version : "2025-06-18",
        app_version ? app_version : "0.0.0");
}

inline int build_ping_result(char* out, size_t cap, const RpcId& id) noexcept {
    char id_str[kRpcIdJsonBytes]{};
    if (emit_id(id_str, sizeof(id_str), id) < 0) return -1;
    return std::snprintf(out, cap, "{\"jsonrpc\":\"2.0\",\"id\":%s,\"result\":{}}", id_str);
}

inline int build_tools_list_result(char* out, size_t cap, const RpcId& id) noexcept {
    char id_str[kRpcIdJsonBytes]{};
    if (emit_id(id_str, sizeof(id_str), id) < 0) return -1;
    return std::snprintf(
        out, cap,
        "{\"jsonrpc\":\"2.0\",\"id\":%s,\"result\":{\"tools\":["
        "{\"name\":\"get_diagnostics\","
        "\"description\":\"Full system, HCP bus, crash dump, and memory diagnostic report.\","
        "\"inputSchema\":{\"type\":\"object\",\"properties\":{}}},"
        "{\"name\":\"get_door_state\","
        "\"description\":\"Current door state, position, light, obstruction, and HCP bus "
        "freshness.\","
        "\"inputSchema\":{\"type\":\"object\",\"properties\":{}}},"
        "{\"name\":\"get_syslog_status\","
        "\"description\":\"Syslog forwarding configuration, UDP state, and packet counters.\","
        "\"inputSchema\":{\"type\":\"object\",\"properties\":{}}},"
        "{\"name\":\"get_ota_status\","
        "\"description\":\"Current OTA running slot, update state, and flash details.\","
        "\"inputSchema\":{\"type\":\"object\",\"properties\":{}}}"
        "]}}",
        id_str);
}

inline int build_door_state_text(char* out, size_t cap, const GarageObservation& obs,
                                 uint64_t now_us) noexcept {
    const auto& s        = obs.garage;
    const bool  fresh    = bus_contact_fresh(obs, now_us);
    const bool  state    = fresh && state_fresh(s, now_us, bus_max_age_us);
    const bool  position = fresh && position_fresh(s, now_us, bus_max_age_us);
    const bool  light =
        fresh && observation_fresh(s.light_valid, s.last_light_us, now_us, bus_max_age_us);
    const bool error =
        fresh && observation_fresh(s.actuator_error_valid, s.last_error_us, now_us, bus_max_age_us);
    const bool obstruction = fresh && observation_fresh(s.obstruction_valid, s.last_obstruction_us,
                                                        now_us, bus_max_age_us);
    char       age[32] = "null", raw[16] = "null", pos[16] = "null";
    if (s.bus_seen && now_us >= s.last_bus_us)
        std::snprintf(age, sizeof(age), "%llu",
                      static_cast<unsigned long long>((now_us - s.last_bus_us) / 1000));
    if (state) std::snprintf(raw, sizeof(raw), "%u", static_cast<unsigned>(s.raw_state));
    if (position) std::snprintf(pos, sizeof(pos), "%u", static_cast<unsigned>(s.position_200));
    return std::snprintf(
        out, cap,
        "{\"door_state\":\"%s\",\"raw_state\":%s,\"position_200\":%s,\"light_valid\":%s,"
        "\"light_on\":%s,\"actuator_error\":%s,\"obstruction_detected\":%s,"
        "\"connected\":%s,\"contact_age_ms\":%s}",
        state ? diagnostics::door_name(s.state) : "unknown", raw, pos, light ? "true" : "false",
        light ? (s.light_on ? "true" : "false") : "null",
        error ? (s.actuator_error ? "true" : "false") : "null",
        obstruction ? (s.obstruction_detected ? "true" : "false") : "null",
        fresh ? "true" : "false", age);
}

inline int build_syslog_status_text(char* out, size_t cap, const syslog::Config& config,
                                    const char* state, uint32_t sent, uint32_t dropped, int error,
                                    bool storage_error, bool reachable = false,
                                    syslog::ProbeReason probe_reason = syslog::ProbeReason::None,
                                    int                 probe_error  = 0) noexcept {
    return std::snprintf(out, cap,
                         "{\"server\":\"%s\",\"port\":%u,\"state\":\"%s\",\"reachable\":%s,"
                         "\"probe_reason\":\"%s\",\"probe_error\":%d,"
                         "\"sent\":%u,\"dropped\":%u,\"error\":%d,\"storage_error\":%s}",
                         config.server, static_cast<unsigned>(config.port),
                         state ? state : "disabled", reachable ? "true" : "false",
                         syslog::syslog_probe_reason_name(probe_reason), probe_error,
                         static_cast<unsigned>(sent), static_cast<unsigned>(dropped), error,
                         storage_error ? "true" : "false");
}

inline int build_tool_result_envelope(char* out, size_t cap, const RpcId& id, const char* text,
                                      bool is_error) noexcept {
    char id_str[kRpcIdJsonBytes]{};
    if (emit_id(id_str, sizeof(id_str), id) < 0) return -1;
    const int prefix = std::snprintf(
        out, cap,
        "{\"jsonrpc\":\"2.0\",\"id\":%s,\"result\":{\"content\":[{\"type\":\"text\",\"text\":",
        id_str);
    if (prefix < 0 || static_cast<size_t>(prefix) >= cap) return -1;
    const int quoted = emit_json_string(out + prefix, cap - prefix, text ? text : "");
    if (quoted < 0) return -1;
    const size_t used = static_cast<size_t>(prefix + quoted);
    const int    suffix =
        std::snprintf(out + used, cap - used, "}],\"isError\":%s}}", is_error ? "true" : "false");
    return suffix >= 0 && static_cast<size_t>(suffix) < cap - used ? static_cast<int>(used) + suffix
                                                                   : -1;
}

} // namespace supramatic::mcp
