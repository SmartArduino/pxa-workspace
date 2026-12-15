// SPDX-License-Identifier: Apache-2.0
#include "portal.h"
#include "form.h"
#include <esp_http_server.h>
#include <esp_random.h>
#include <esp_timer.h>
#include <lwip/tcpip.h>
#include <lwip/udp.h>
#include <cstdio>

namespace pxa_wifi {
namespace {
httpd_handle_t server;
PortalSubmit submit;
uint32_t generation;
char token[17];

// Captive DNS runs on lwIP's own thread. No permanently allocated socket
// task or buffer. Answer only a single, uncompressed IN/A question.
udp_pcb* dns;
void Reply(void*, udp_pcb* pcb, pbuf* request, const ip_addr_t* address, u16_t port) {
    const ip_addr_t peer = *address;
    uint8_t buf[288];
    const auto size = request->tot_len;
    bool ok = size >= 17 && size <= sizeof(buf) && pbuf_copy_partial(request, buf, size, 0) == size;
    pbuf_free(request);
    if (!ok || (buf[2] & 0xf8) || buf[4] || buf[5] != 1)
        return;
    size_t end = 12;
    while (end < size && buf[end]) {
        if (buf[end] > 63)
            return;
        end += 1 + buf[end];
    }
    if (end + 5 > size || end + 21 > sizeof(buf) || buf[end + 3] || buf[end + 4] != 1)
        return;
    const bool ipv4 = !buf[end + 1] && buf[end + 2] == 1;
    end += 5;
    buf[2] = 0x81;
    buf[3] = 0x80;
    memset(buf + 6, 0, 6);
    if (ipv4) {
        buf[7] = 1;
        const uint8_t answer[] = {0xc0, 12, 0, 1, 0, 1, 0, 0, 0, 0, 0, 4, 192, 168, 4, 1};
        memcpy(buf + end, answer, sizeof(answer));
        end += sizeof(answer);
    }
    auto* response = pbuf_alloc(PBUF_TRANSPORT, end, PBUF_RAM);
    if (!response)
        return;
    if (pbuf_take(response, buf, end) == ERR_OK)
        udp_sendto(pcb, response, &peer, port);
    pbuf_free(response);
}
void Dns(void* enable) {
    if (dns) {
        udp_remove(dns);
        dns = nullptr;
    }
    if (!enable)
        return;
    ip_addr_t address;
    IP_ADDR4(&address, 192, 168, 4, 1);
    dns = udp_new();
    if (!dns)
        return;
    if (udp_bind(dns, &address, 53) == ERR_OK)
        udp_recv(dns, Reply, nullptr);
    else {
        udp_remove(dns);
        dns = nullptr;
    }
}

esp_err_t Index(httpd_req_t* req) {
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    httpd_resp_set_hdr(req, "X-Frame-Options", "DENY");
    static const char page[] =
        R"(<html lang="zh-CN"><meta charset="UTF-8"><meta name="viewport" content="width=device-width,initial-scale=1">
<title>PXA Wi-Fi</title><style>body{max-width:24em;margin:10vh auto;padding:1em;font:16px system-ui;color:#18323a}
input,button{display:block;box-sizing:border-box;width:100%;padding:12px;border-radius:8px;border:1px solid #a6b9bf;margin:6px 0 20px;font:inherit}
button{background:#006957;color:white}p{line-height:1.6}</style>
<h1>PXA Wi-Fi</h1><form method="post" action="/join" autocomplete="off"><input type="hidden" name="token" value=")";
    if (httpd_resp_sendstr_chunk(req, page) != ESP_OK || httpd_resp_sendstr_chunk(req, token) != ESP_OK ||
        httpd_resp_sendstr_chunk(
            req, R"("><label>网络名称 · SSID<input name="ssid" required maxlength="32"></label>
<label>密码 · Password<input name="password" type="password" maxlength="64"></label>
<button>连接 · Connect</button></form><p>连接时配网热点会断开。若连接失败，请重新连接此热点。</p>
<p>The hotspot will close while connecting. Rejoin it if the connection fails.</p></html>)") != ESP_OK)
        return ESP_FAIL;
    return httpd_resp_send_chunk(req, nullptr, 0);
}
esp_err_t JoinNetwork(httpd_req_t* req) {
    char body[352]{};
    if (!req->content_len || req->content_len >= sizeof(body))
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Invalid form");
    size_t used = 0;
    const int64_t deadline = esp_timer_get_time() + 4000000;
    while (used < req->content_len) {
        if (esp_timer_get_time() >= deadline)
            return ESP_FAIL;
        const int n = httpd_req_recv(req, body + used, req->content_len - used);
        if (n <= 0)
            return ESP_FAIL;
        used += n;
    }
    Credentials credentials;
    if (!ParseForm(body, used, token, credentials))
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Check network name and password");
    const bool accepted = submit(generation, credentials);
    credentials.Clear();
    if (!accepted)
        return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Busy, try again");
    httpd_resp_set_type(req, "text/plain; charset=utf-8");
    return httpd_resp_sendstr(req, "正在连接，请查看设备状态。 Connecting. Check the device.");
}
} // namespace
bool StartPortal(uint32_t session, PortalSubmit callback) {
    generation = session;
    submit = callback;
    snprintf(token, sizeof(token), "%08lx%08lx", (unsigned long)esp_random(), (unsigned long)esp_random());
    httpd_config_t cfg = HTTPD_DEFAULT_CONFIG();
    cfg.uri_match_fn = httpd_uri_match_wildcard;
    cfg.max_open_sockets = 3;
    cfg.max_uri_handlers = 2;
    cfg.lru_purge_enable = true;
    cfg.recv_wait_timeout = cfg.send_wait_timeout = 2;
    if (httpd_start(&server, &cfg) != ESP_OK)
        return false;
    httpd_uri_t route{};
    route.uri = "/join";
    route.method = HTTP_POST;
    route.handler = JoinNetwork;
    const auto post = httpd_register_uri_handler(server, &route);
    route.uri = "/*";
    route.method = HTTP_GET;
    route.handler = Index;
    if (post != ESP_OK || httpd_register_uri_handler(server, &route) != ESP_OK) {
        StopPortal();
        return false;
    }
    tcpip_callback(Dns, &generation);
    return true;
}
void StopPortal() {
    tcpip_callback(Dns, nullptr);
    if (server)
        httpd_stop(server);
    server = nullptr;
}
} // namespace pxa_wifi
