// SPDX-License-Identifier: MIT
#include "mcp_server.hpp"
#include "diagnostics.hpp"
#include "hcp_bus_esp32.hpp"
#include "logic/http_body.hpp"
#include "logic/mcp.hpp"
#include "ota.hpp"
#include "syslog.hpp"
#include "esp_app_desc.h"
#include "esp_timer.h"
#include <cstdio>
#include <cstring>

namespace supramatic::mcp {

namespace {

static esp_err_t send_json_str(httpd_req_t* req, const char* json_str, int status_code = 200) {
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    httpd_resp_set_hdr(req, "X-Content-Type-Options", "nosniff");
    if (status_code == 413) {
        httpd_resp_set_status(req, "413 Payload Too Large");
    } else if (status_code == 503) {
        httpd_resp_set_status(req, "503 Service Unavailable");
    }
    return httpd_resp_sendstr(req, json_str);
}

template <size_t N> esp_err_t send_built(httpd_req_t* req, const char (&body)[N], int count) {
    if (count >= 0 && static_cast<size_t>(count) < N) return send_json_str(req, body);
    return send_json_str(req,
                         "{\"jsonrpc\":\"2.0\",\"id\":null,\"error\":{\"code\":-32603,"
                         "\"message\":\"response exceeds buffer\"}}",
                         503);
}

} // namespace

esp_err_t handle_get(httpd_req_t* req) {
    httpd_resp_set_status(req, "405 Method Not Allowed");
    httpd_resp_set_hdr(req, "Allow", "POST");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    httpd_resp_set_hdr(req, "X-Content-Type-Options", "nosniff");
    httpd_resp_set_type(req, "application/json");
    const esp_err_t sent =
        httpd_resp_sendstr(req, "{\"error\":\"use POST (stateless MCP, no SSE stream)\"}");
    return req->content_len != 0 ? ESP_FAIL : sent;
}

esp_err_t handle_post(httpd_req_t* req) {
    if (req->content_len > 2048) {
        (void)send_json_str(
            req,
            "{\"jsonrpc\":\"2.0\",\"id\":null,\"error\":{\"code\":-32600,\"message\":\"request "
            "body too large\"}}",
            413);
        return ESP_FAIL;
    }
    if (req->content_len == 0) {
        return send_json_str(req, "{\"jsonrpc\":\"2.0\",\"id\":null,\"error\":{\"code\":-32600,"
                                  "\"message\":\"missing method\"}}");
    }

    // Static: the httpd task handles one request at a time, and a fresh 2 KiB block per MCP call
    // fragmented the internal heap that HAP/CHIP and OTA admission depend on.
    static char body[2049];
    body[0]            = '\0';
    const auto started = static_cast<uint64_t>(esp_timer_get_time()) / 1000;
    const int  got     = setup::http_body_read(
        body, sizeof(body), req->content_len,
        [&](char* output, size_t bytes) {
            const int count = httpd_req_recv(req, output, bytes);
            return setup::BodyChunk{count == HTTPD_SOCK_ERR_TIMEOUT ? setup::BodyRecv::Timeout
                                         : count > 0                     ? setup::BodyRecv::Data
                                                                         : setup::BodyRecv::Error,
                                    count > 0 ? static_cast<size_t>(count) : 0};
        },
        [&] { return (static_cast<uint64_t>(esp_timer_get_time()) / 1000) - started >= 3000; });

    if (got < 0) {
        (void)send_json_str(req, "{\"jsonrpc\":\"2.0\",\"id\":null,\"error\":{\"code\":-32700,"
                                 "\"message\":\"parse error\"}}");
        return ESP_FAIL;
    }

    const auto parsed = parse_request(body, static_cast<size_t>(got));
    if (parsed.status == RequestStatus::Notification) {
        httpd_resp_set_status(req, "202 Accepted");
        httpd_resp_set_hdr(req, "Cache-Control", "no-store");
        httpd_resp_set_hdr(req, "X-Content-Type-Options", "nosniff");
        return httpd_resp_send(req, nullptr, 0);
    }

    if (parsed.status != RequestStatus::Valid) {
        char err_buf[kRpcIdJsonBytes + 128]{};
        return send_built(req, err_buf,
                          build_error_envelope(err_buf, sizeof(err_buf), parsed.id,
                                               parsed.error_code, parsed.error_message));
    }

    switch (parsed.method) {
    case McpMethod::Initialize: {
        const char* negotiated =
            mcp_negotiate_version(parsed.protocol_version[0] ? parsed.protocol_version : nullptr);
        char resp[kRpcIdJsonBytes + 512]{};
        return send_built(req, resp,
                          build_initialize_result(resp, sizeof(resp), parsed.id, negotiated,
                                                  esp_app_get_description()->version));
    }
    case McpMethod::Ping: {
        char resp[kRpcIdJsonBytes + 64]{};
        return send_built(req, resp, build_ping_result(resp, sizeof(resp), parsed.id));
    }
    case McpMethod::ToolsList: {
        char resp[kRpcIdJsonBytes + 1024]{};
        return send_built(req, resp, build_tools_list_result(resp, sizeof(resp), parsed.id));
    }
    case McpMethod::ToolsCall: {
        if (!parsed.tool) {
            char err_buf[kRpcIdJsonBytes + 128]{};
            return send_built(req, err_buf,
                              build_error_envelope(err_buf, sizeof(err_buf), parsed.id,
                                                   kJsonRpcInvalidParams, "unknown tool"));
        }
        if (parsed.tool->kind == ToolKind::GetDiagnostics) {
            return diagnostics::send_mcp_report(req, parsed.id);
        }
        if (parsed.tool->kind == ToolKind::GetDoorState) {
            const uint64_t now_us = static_cast<uint64_t>(esp_timer_get_time());
            const auto     obs    = read_hcp_observation();
            char           text[256]{};
            build_door_state_text(text, sizeof(text), obs, now_us);
            char resp[kRpcIdJsonBytes + 512]{};
            return send_built(
                req, resp, build_tool_result_envelope(resp, sizeof(resp), parsed.id, text, false));
        }
        if (parsed.tool->kind == ToolKind::GetSyslogStatus) {
            syslog::Snapshot report{};
            const bool       ok = syslog::snapshot(report);
            char             text[448]{};
            bool             built_ok = ok;
            if (ok) {
                const int count = build_syslog_status_text(
                    text, sizeof(text), report.config, report.state, report.sent, report.dropped,
                    report.error, report.storage_error, report.reachable, report.probe_reason,
                    report.probe_error);
                if (count <= 0 || static_cast<size_t>(count) >= sizeof(text)) {
                    built_ok = false;
                    std::snprintf(text, sizeof(text), "{\"error\":\"syslog status unavailable\"}");
                }
            } else {
                std::snprintf(text, sizeof(text), "{\"error\":\"syslog status busy\"}");
            }
            char resp[kRpcIdJsonBytes + 768]{};
            return send_built(
                req, resp,
                build_tool_result_envelope(resp, sizeof(resp), parsed.id, text, !built_ok));
        }
        if (parsed.tool->kind == ToolKind::GetOtaStatus) {
            static char text[2048];
            const int   count = ota::build_status_json(text, sizeof(text));
            const bool  ok    = count > 0 && static_cast<size_t>(count) < sizeof(text);
            static char resp[kRpcIdJsonBytes + 2560];
            return send_built(req, resp,
                              build_tool_result_envelope(
                                  resp, sizeof(resp), parsed.id,
                                  ok ? text : "{\"error\":\"ota status unavailable\"}", !ok));
        }
        break;
    }
    default:
        break;
    }

    char err_buf[kRpcIdJsonBytes + 128]{};
    return send_built(req, err_buf,
                      build_error_envelope(err_buf, sizeof(err_buf), parsed.id,
                                           kJsonRpcMethodNotFound, "method not found"));
}

} // namespace supramatic::mcp
