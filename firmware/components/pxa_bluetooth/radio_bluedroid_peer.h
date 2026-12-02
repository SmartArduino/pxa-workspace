#pragma once

#include "esp_gap_ble_api.h"
#include "esp_gap_bt_api.h"
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"

void pxa_bt_peer_reset(EventGroupHandle_t events);
esp_err_t pxa_bt_peer_stop(void);
void pxa_bt_peer_ble_event(esp_gap_ble_cb_event_t event, esp_ble_gap_cb_param_t *param);
void pxa_bt_peer_classic_event(esp_bt_gap_cb_event_t event, esp_bt_gap_cb_param_t *param);
