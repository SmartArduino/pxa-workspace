/* SPDX-License-Identifier: MIT */
#include "pxa_test_platform.h"
#include "pxa_esp_http_exchange.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>

/* A client double with the documented behavior of esp_http_client: one read
 * goes on until its buffer is full or the socket stays silent for the timeout
 * that is set at that moment. */
static int64_t now_us;
static int timeout_ms, status_code, open_error, header_wait_ms, accepted, body_size, sent, received;
static int gap_ms;      /* Time between two packets of the body. */
static int packet;      /* Bytes per packet. */
static bool broken, complete;
static int64_t silent_until_us;
static unsigned stops, events, reads;
static bool (*stop_when)(void);

int64_t esp_timer_get_time(void) { return now_us; }
esp_err_t esp_http_client_set_timeout_ms(esp_http_client_handle_t client, int value) {
    assert(client && value >= 0);
    timeout_ms = value;
    return ESP_OK;
}
esp_err_t esp_http_client_open(esp_http_client_handle_t client, int bytes) {
    assert(client && bytes >= 0);
    return open_error;
}
int esp_http_client_write(esp_http_client_handle_t client, const char *data, int bytes) {
    (void)client;
    if (sent == accepted) return -1;
    for (int i = 0; i < bytes; ++i) assert(data[i] == (char)(sent + i));
    sent += bytes;
    now_us += 1000;
    return bytes;
}
static bool wait_for_socket(void) {
    if (now_us >= silent_until_us) return true;
    if (now_us + timeout_ms * 1000ll < silent_until_us) {
        now_us += timeout_ms * 1000ll;
        return false;
    }
    now_us = silent_until_us;
    return true;
}
int64_t esp_http_client_fetch_headers(esp_http_client_handle_t client) {
    (void)client;
    if (!wait_for_socket()) return -ESP_ERR_HTTP_EAGAIN;
    silent_until_us = now_us;
    return status_code < 0 ? -1 : 0;
}
int esp_http_client_get_status_code(esp_http_client_handle_t client) { (void)client; return status_code; }
int esp_http_client_read(esp_http_client_handle_t client, char *data, int bytes) {
    int done = 0;
    ++reads;
    while (done < bytes) {
        esp_http_client_event_t event = {.client = client, .event_id = HTTP_EVENT_ON_DATA, .data = data + done};
        int amount = packet < bytes - done ? packet : bytes - done;
        if (body_size && received == body_size) { complete = !broken; return done ? done : broken ? -1 : 0; }
        if (!wait_for_socket()) return done ? done : -ESP_ERR_HTTP_EAGAIN;
        if (body_size && amount > body_size - received) amount = body_size - received;
        event.data_len = amount;
        ++events;
        pxa_esp_http_exchange_yield(&event);
        received += amount;
        done += amount;
        silent_until_us = now_us + gap_ms * 1000ll;
    }
    return done;
}
bool esp_http_client_is_complete_data_received(esp_http_client_handle_t client) { (void)client; return complete; }

static bool stopped(void *context) {
    assert(context == &stops);
    ++stops;
    return stop_when && stop_when();
}
static bool over_limit(void) { return received >= 3000; }
static bool cancelled(void) { return now_us >= 700000; }
static esp_err_t run(bool head, int request_bytes, int64_t deadline_us) {
    static char request[3000], scratch[1024];
    pxa_esp_http_exchange_t exchange = {.request_body = request, .request_bytes = request_bytes,
        .scratch = scratch, .scratch_bytes = sizeof(scratch), .deadline_us = deadline_us,
        .idle_ms = 30000, .head = head, .stopped = stopped, .context = &stops};
    for (unsigned i = 0; i < sizeof(request); ++i) request[i] = (char)i;
    now_us = 0; sent = received = 0; complete = false; stops = events = reads = 0;
    silent_until_us = header_wait_ms * 1000ll;
    return pxa_esp_http_exchange(&exchange, &exchange);
}

int main(void) {
    status_code = 200; accepted = -1; packet = 1000; body_size = 5000;
    assert(run(false, 2500, 0) == ESP_OK && received == 5000 && sent == 2500);
    accepted = 2048;
    assert(run(false, 2500, 0) == ESP_FAIL && sent == 2048 && !received); /* Rejected upload. */
    accepted = -1;

    /* A quiet server is polled, so that a cancelled request ends at once. */
    header_wait_ms = 20000;
    assert(run(false, 0, 0) == ESP_OK && now_us == 20000000);
    assert(run(false, 0, 1200000) == ESP_ERR_TIMEOUT && now_us == 1200000);
    header_wait_ms = 40000;
    assert(run(false, 0, 0) == ESP_ERR_TIMEOUT && now_us == 30000000);
    stop_when = cancelled;
    assert(run(false, 0, 0) == ESP_FAIL && now_us == 1000000 && !received);
    stop_when = NULL; header_wait_ms = 0;

    /* The body never ends. perform() would not return from any of these. */
    body_size = 0;
    gap_ms = 1;
    assert(run(false, 0, 2000000) == ESP_ERR_TIMEOUT && now_us >= 2000000 && now_us < 2100000);
    packet = 1; gap_ms = 400; /* One byte at a time, always inside the timeout. */
    assert(run(false, 0, 10000000) == ESP_ERR_TIMEOUT && now_us >= 10000000 && now_us < 10500000);
    stop_when = cancelled;
    assert(run(false, 0, 0) == ESP_FAIL && now_us < 1300000);
    packet = 1000; gap_ms = 0;
    stop_when = over_limit; /* A handler that rejects data stops the transfer. */
    assert(run(false, 0, 0) == ESP_FAIL && received < 5000);
    stop_when = NULL;

    body_size = 5000; gap_ms = 31000; /* Silence inside a body. */
    assert(run(false, 0, 0) == ESP_ERR_TIMEOUT && received == 1000);
    gap_ms = 0; broken = true; /* Closed before the declared length. */
    assert(run(false, 0, 0) == ESP_FAIL && received == 5000);
    broken = false;

    assert(run(true, 0, 0) == ESP_OK && !reads);
    status_code = 204;
    assert(run(false, 0, 0) == ESP_OK && !reads);
    status_code = 304;
    assert(run(false, 0, 0) == ESP_OK && !reads);
    status_code = -1; /* No valid response. */
    assert(run(false, 0, 0) == ESP_FAIL && !reads);
    open_error = ESP_ERR_NO_MEM;
    assert(run(false, 0, 0) == ESP_ERR_NO_MEM && !stops);
    puts("bounded HTTP exchange tests passed");
    return 0;
}
