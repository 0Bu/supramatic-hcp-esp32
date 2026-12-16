// SPDX-License-Identifier: MIT
// Compile and test the production MCP HTTP handler against bounded fakes.
#include "mcp_server.hpp"
#include "diagnostics.hpp"
#include "hcp_bus_esp32.hpp"
#include "ota.hpp"
#include "syslog.hpp"
#include "esp_app_desc.h"
#include "esp_timer.h"
#include <algorithm>
#include <cassert>
#include <cstdio>
#include <cstring>
#include <map>
#include <string>

namespace {
int64_t                            clock_us = 10'000'000;
std::string                        req_body, resp_status, resp_type, resp_body;
std::map<std::string, std::string> resp_headers;
size_t                             req_pos{};
bool                               fail_recv{}, syslog_ok{true}, syslog_reachable{};
std::string                        syslog_server = "192.0.2.10", syslog_state = "sending";
int                                syslog_err{}, syslog_probe_err{};
supramatic::syslog::ProbeReason    syslog_probe_reason = supramatic::syslog::ProbeReason::None;
int                                diag_calls{};
supramatic::GarageObservation      obs{};
esp_app_desc_t                     app_desc{"0.7.72"};

void reset_http(const std::string& body = "") {
    req_body = body;
    req_pos  = 0;
    resp_status.clear();
    resp_type.clear();
    resp_body.clear();
    resp_headers.clear();
    fail_recv = false;
}
} // namespace

int64_t               esp_timer_get_time() { return clock_us; }
const esp_app_desc_t* esp_app_get_description() { return &app_desc; }

esp_err_t httpd_resp_set_type(httpd_req_t*, const char* type) {
    resp_type = type ? type : "";
    return ESP_OK;
}
esp_err_t httpd_resp_set_status(httpd_req_t*, const char* status) {
    resp_status = status ? status : "";
    return ESP_OK;
}
esp_err_t httpd_resp_set_hdr(httpd_req_t*, const char* key, const char* val) {
    resp_headers[key ? key : ""] = val ? val : "";
    return ESP_OK;
}
esp_err_t httpd_resp_send(httpd_req_t*, const char* buf, ssize_t len) {
    if (buf && len > 0)
        resp_body.assign(buf, static_cast<size_t>(len));
    else if (buf && len == HTTPD_RESP_USE_STRLEN)
        resp_body = buf;
    return ESP_OK;
}
int httpd_req_recv(httpd_req_t*, char* out, size_t cap) {
    if (fail_recv) return -1;
    if (req_pos >= req_body.size()) return 0;
    const size_t n = std::min({cap, size_t{64}, req_body.size() - req_pos});
    std::memcpy(out, req_body.data() + req_pos, n);
    req_pos += n;
    return static_cast<int>(n);
}

namespace supramatic {
GarageObservation read_hcp_observation() { return obs; }
namespace diagnostics {
esp_err_t send_mcp_report(httpd_req_t* req, const mcp::RpcId&) {
    ++diag_calls;
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    httpd_resp_set_hdr(req, "X-Content-Type-Options", "nosniff");
    return httpd_resp_sendstr(req, "{\"jsonrpc\":\"2.0\",\"id\":1,\"result\":{\"ok\":true}}");
}
} // namespace diagnostics
namespace syslog {
bool snapshot(Snapshot& out) {
    if (!syslog_ok) return false;
    out = {};
    std::snprintf(out.config.server, sizeof(out.config.server), "%s", syslog_server.c_str());
    out.state        = syslog_state.c_str();
    out.sent         = 3;
    out.error        = syslog_err;
    out.reachable    = syslog_reachable;
    out.probe_reason = syslog_probe_reason;
    out.probe_error  = syslog_probe_err;
    return true;
}
} // namespace syslog
namespace ota {
int build_status_json(char* out, size_t cap) {
    return std::snprintf(out, cap, "{\"phase\":\"idle\"}");
}
} // namespace ota
} // namespace supramatic

int main() {
    using namespace supramatic::mcp;

    // 1. GET returns 405 with Allow and security headers; nonzero body returns ESP_FAIL.
    {
        reset_http();
        httpd_req_t req{};
        assert(handle_get(&req) == ESP_OK);
        assert(resp_status == "405 Method Not Allowed");
        assert(resp_headers["Allow"] == "POST");
        assert(resp_headers["Cache-Control"] == "no-store");
        assert(resp_headers["X-Content-Type-Options"] == "nosniff");
        assert(resp_body.find("use POST") != std::string::npos);

        reset_http();
        req.content_len = 10;
        assert(handle_get(&req) == ESP_FAIL);
        assert(resp_headers["Cache-Control"] == "no-store");
        assert(resp_headers["X-Content-Type-Options"] == "nosniff");
    }

    // 2. Oversized POST (> 2048) returns 413 + ESP_FAIL + security headers.
    {
        reset_http();
        httpd_req_t req{};
        req.content_len = 2049;
        assert(handle_post(&req) == ESP_FAIL);
        assert(resp_status == "413 Payload Too Large");
        assert(resp_headers["Cache-Control"] == "no-store");
        assert(resp_headers["X-Content-Type-Options"] == "nosniff");
    }

    // 3. Zero-length POST returns JSON-RPC error with security headers.
    {
        reset_http();
        httpd_req_t req{};
        assert(handle_post(&req) == ESP_OK);
        assert(resp_body.find("missing method") != std::string::npos);
        assert(resp_headers["Cache-Control"] == "no-store");
        assert(resp_headers["X-Content-Type-Options"] == "nosniff");
    }

    // 4. Read error returns ESP_FAIL + parse error.
    {
        reset_http("{\"jsonrpc\":\"2.0\"}");
        fail_recv = true;
        httpd_req_t req{};
        req.content_len = req_body.size();
        assert(handle_post(&req) == ESP_FAIL);
        assert(resp_body.find("parse error") != std::string::npos);
        assert(resp_headers["Cache-Control"] == "no-store");
    }

    // 5. Notification returns 202 Accepted + security headers.
    {
        reset_http("{\"jsonrpc\":\"2.0\",\"method\":\"notifications/initialized\"}");
        httpd_req_t req{};
        req.content_len = req_body.size();
        assert(handle_post(&req) == ESP_OK);
        assert(resp_status == "202 Accepted");
        assert(resp_headers["Cache-Control"] == "no-store");
        assert(resp_headers["X-Content-Type-Options"] == "nosniff");
        assert(resp_body.empty());
    }

    // 6. Initialize, ping, tools/list, and tools/call paths.
    for (const char* payload :
         {"{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"initialize\",\"params\":{"
          "\"protocolVersion\":\"2025-06-18\"}}",
          "{\"jsonrpc\":\"2.0\",\"id\":2,\"method\":\"ping\"}",
          "{\"jsonrpc\":\"2.0\",\"id\":3,\"method\":\"tools/list\"}",
          "{\"jsonrpc\":\"2.0\",\"id\":4,\"method\":\"tools/call\",\"params\":{\"name\":"
          "\"get_diagnostics\"}}",
          "{\"jsonrpc\":\"2.0\",\"id\":5,\"method\":\"tools/call\",\"params\":{\"name\":"
          "\"get_door_state\"}}",
          "{\"jsonrpc\":\"2.0\",\"id\":6,\"method\":\"tools/call\",\"params\":{\"name\":"
          "\"get_syslog_status\"}}",
          "{\"jsonrpc\":\"2.0\",\"id\":7,\"method\":\"tools/call\",\"params\":{\"name\":"
          "\"get_ota_status\"}}"}) {
        reset_http(payload);
        httpd_req_t req{};
        req.content_len = req_body.size();
        assert(handle_post(&req) == ESP_OK);
        assert(resp_headers["Cache-Control"] == "no-store");
        assert(resp_headers["X-Content-Type-Options"] == "nosniff");
        assert(resp_body.find("\"jsonrpc\":\"2.0\"") != std::string::npos);
    }
    assert(diag_calls == 1);

    // 7. Busy syslog snapshot emits isError=true tool result.
    {
        syslog_ok = false;
        reset_http("{\"jsonrpc\":\"2.0\",\"id\":8,\"method\":\"tools/call\",\"params\":{"
                   "\"name\":\"get_syslog_status\"}}");
        httpd_req_t req{};
        req.content_len = req_body.size();
        assert(handle_post(&req) == ESP_OK);
        assert(resp_body.find("syslog status busy") != std::string::npos);
        assert(resp_body.find("\\\"error\\\"") != std::string::npos);
    }

    // 8. Max-length 127-char domain, DNS states, and probe reason fields fit cleanly without
    // truncation.
    {
        syslog_ok     = true;
        syslog_server = std::string(63, 'a') + "." + std::string(63, 'b');
        struct Case {
            const char*                     state;
            bool                            reachable;
            supramatic::syslog::ProbeReason reason;
            int                             probe_err;
            const char*                     expected_reason;
        };
        for (const auto& tc : {
                 Case{"resolving", false, supramatic::syslog::ProbeReason::None, 0, "none"},
                 Case{"dns_error", false, supramatic::syslog::ProbeReason::Dns, EHOSTUNREACH,
                      "dns"},
                 Case{"sending", false, supramatic::syslog::ProbeReason::Refused, ECONNREFUSED,
                      "refused"},
                 Case{"sending", true, supramatic::syslog::ProbeReason::Ok, 0, "ok"},
             }) {
            syslog_state        = tc.state;
            syslog_err          = std::strcmp(tc.state, "dns_error") == 0 ? 113 : 0;
            syslog_reachable    = tc.reachable;
            syslog_probe_reason = tc.reason;
            syslog_probe_err    = tc.probe_err;
            reset_http("{\"jsonrpc\":\"2.0\",\"id\":9,\"method\":\"tools/call\",\"params\":{"
                       "\"name\":\"get_syslog_status\"}}");
            httpd_req_t req{};
            req.content_len = req_body.size();
            assert(handle_post(&req) == ESP_OK);
            assert(resp_body.find(syslog_server) != std::string::npos);
            assert(resp_body.find(tc.state) != std::string::npos);
            assert(resp_body.find(tc.reachable ? "\\\"reachable\\\":true"
                                               : "\\\"reachable\\\":false") != std::string::npos);
            assert(resp_body.find(std::string("\\\"probe_reason\\\":\\\"") + tc.expected_reason +
                                  "\\\"") != std::string::npos);
            assert(resp_body.find("\"isError\":false") != std::string::npos);
        }
    }

    std::puts("MCP HTTP runtime: GET 405, 413/recv ESP_FAIL, security headers, notifications and "
              "tool dispatch passed");
}
