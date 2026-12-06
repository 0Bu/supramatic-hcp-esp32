#pragma once
#include "esp_err.h"
#include <cstddef>
#include <sys/types.h>
struct httpd_req {
    size_t content_len{};
};
using httpd_req_t = httpd_req;
esp_err_t httpd_resp_set_type(httpd_req_t*, const char*);
esp_err_t httpd_resp_set_hdr(httpd_req_t*, const char*, const char*);
esp_err_t httpd_resp_send_chunk(httpd_req_t*, const char*, ssize_t);

int       httpd_req_to_sockfd(httpd_req_t*);
size_t    httpd_req_get_hdr_value_len(httpd_req_t*, const char*);
esp_err_t httpd_req_get_hdr_value_str(httpd_req_t*, const char*, char*, size_t);

inline constexpr ssize_t HTTPD_RESP_USE_STRLEN  = -1;
inline constexpr int     HTTPD_SOCK_ERR_TIMEOUT = -3;
esp_err_t                httpd_resp_set_status(httpd_req_t*, const char*);
esp_err_t                httpd_resp_send(httpd_req_t*, const char*, ssize_t);
inline esp_err_t         httpd_resp_sendstr(httpd_req_t* r, const char* s) {
    return httpd_resp_send(r, s, HTTPD_RESP_USE_STRLEN);
}
int httpd_req_recv(httpd_req_t*, char*, size_t);
using httpd_handle_t = void*;
esp_err_t httpd_queue_work(httpd_handle_t, void (*)(void*), void*);
