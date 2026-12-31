/* SPDX-License-Identifier: MIT */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_http_client.h"
#include "esp_timer.h"

/*
 * esp_http_client_perform() returns when the response ends and at no other
 * time: it ignores event handler errors, and its timeout restarts with every
 * byte. A server that never finishes would hold the calling worker for good.
 *
 * This runs the same exchange in steps, so that a cancelled caller, a rejected
 * body and a deadline all end it. Data still arrives through
 * HTTP_EVENT_ON_DATA. The handler must call pxa_esp_http_exchange_yield() for
 * that event: it ends the current read once the socket has no more data.
 */
typedef struct {
    const void *request_body;
    int request_bytes;
    char *scratch; /* The client copies the body here; the event is enough. */
    int scratch_bytes;
    int64_t deadline_us; /* Absolute limit for the exchange. 0: none. */
    uint32_t idle_ms;    /* Longest silence to accept from the server. */
    bool head;           /* The response has headers only. */
    bool (*stopped)(void *context);
    void *context;
} pxa_esp_http_exchange_t;

#define PXA_ESP_HTTP_EXCHANGE_POLL_MS 500

static inline void pxa_esp_http_exchange_yield(const esp_http_client_event_t *event) {
    if (event->client != NULL) (void)esp_http_client_set_timeout_ms(event->client, 0);
}

/* Returns ESP_OK while the exchange may go on, and arms the next wait. */
static inline esp_err_t pxa_esp_http_exchange_wait(esp_http_client_handle_t client,
                                                   const pxa_esp_http_exchange_t *exchange,
                                                   int64_t last_data_us) {
    const int64_t now = esp_timer_get_time();
    int64_t end = last_data_us + (int64_t)exchange->idle_ms * 1000;
    int64_t wait_ms;
    if (exchange->stopped(exchange->context)) return ESP_FAIL;
    if (exchange->deadline_us != 0 && exchange->deadline_us < end)
        end = exchange->deadline_us;
    if (now >= end) return ESP_ERR_TIMEOUT;
    wait_ms = (end - now + 999) / 1000;
    if (wait_ms > PXA_ESP_HTTP_EXCHANGE_POLL_MS) wait_ms = PXA_ESP_HTTP_EXCHANGE_POLL_MS;
    return esp_http_client_set_timeout_ms(client, (int)wait_ms);
}

static inline esp_err_t pxa_esp_http_exchange(esp_http_client_handle_t client,
                                              const pxa_esp_http_exchange_t *exchange) {
    int sent = 0;
    int status;
    int64_t last_data_us;
    /* Connecting and sending use the timeout of the client configuration. */
    esp_err_t error = esp_http_client_open(client, exchange->request_bytes);
    if (error != ESP_OK) return error;
    while (sent < exchange->request_bytes) {
        int amount = exchange->request_bytes - sent;
        if (amount > 1024) amount = 1024;
        if (exchange->stopped(exchange->context)) return ESP_FAIL;
        if (exchange->deadline_us != 0 && esp_timer_get_time() >= exchange->deadline_us)
            return ESP_ERR_TIMEOUT;
        amount = esp_http_client_write(
            client, (const char *)exchange->request_body + sent, amount);
        if (amount <= 0) return ESP_FAIL;
        sent += amount;
    }
    last_data_us = esp_timer_get_time();
    for (;;) {
        int64_t length;
        error = pxa_esp_http_exchange_wait(client, exchange, last_data_us);
        if (error != ESP_OK) return error;
        length = esp_http_client_fetch_headers(client);
        if (length >= 0) break;
        if (length != -ESP_ERR_HTTP_EAGAIN) return ESP_FAIL;
    }
    /* Some client versions wait for the declared length even without a body. */
    status = esp_http_client_get_status_code(client);
    if (exchange->head || status == 204 || status == 304) return ESP_OK;
    last_data_us = esp_timer_get_time();
    for (;;) {
        int amount;
        error = pxa_esp_http_exchange_wait(client, exchange, last_data_us);
        if (error != ESP_OK) return error;
        amount = esp_http_client_read(client, exchange->scratch, exchange->scratch_bytes);
        if (amount > 0) {
            last_data_us = esp_timer_get_time();
        } else if (amount == 0) {
            return esp_http_client_is_complete_data_received(client) ? ESP_OK : ESP_FAIL;
        } else if (amount != -ESP_ERR_HTTP_EAGAIN) {
            return ESP_FAIL;
        }
    }
}
