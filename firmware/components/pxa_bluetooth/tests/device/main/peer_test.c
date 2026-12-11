// SPDX-License-Identifier: Apache-2.0
/* Same firmware radio implementation as the system. Connect only to the named
 * bench peer (the operator must have its discoverable window open). */
#include <stdio.h>
#include <fcntl.h>
#include <stdatomic.h>
#include <string.h>
#include <unistd.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "nvs_flash.h"
#include "radio.h"

#ifdef PXA_PEER_PERIPHERAL
#define OUR_NAME "PXA Mosaico Test"
#define THEIR_NAME "PXA GameKit Test"
#define THEIR_PRODUCT "PXA GameKit 2"
#define OUR_ALIAS "PXA 星云 Mosaico 1234567890"
#define THEIR_ALIAS "PXA 星云 GameKit 1234567890"
#else
#define OUR_NAME "PXA GameKit Test"
#define THEIR_NAME "PXA Mosaico Test"
#define THEIR_PRODUCT "PXA Mosaico"
#define OUR_ALIAS "PXA 星云 GameKit 1234567890"
#define THEIR_ALIAS "PXA 星云 Mosaico 1234567890"
#endif
_Static_assert(sizeof(OUR_ALIAS) == 30, "Exercise a complete 29-byte name");
static atomic_uint active_token;
#ifdef PXA_PEER_PERIPHERAL
static atomic_bool linked;
#endif
static uint32_t sequence;
static portMUX_TYPE lock = portMUX_INITIALIZER_UNLOCKED;
static struct {
    uint8_t address[6], type;
    bool found, connectable, named;
} target;

static void print_peer(const char *phase, uint8_t transport, const uint8_t addr[6], uint8_t type,
                       int status)
{
    printf("BT_PEER %s transport=%u addr=%02X:%02X:%02X:%02X:%02X:%02X type=%u status=%d\n",
           phase, transport, addr[0], addr[1], addr[2], addr[3], addr[4], addr[5], type, status);
}

void pxa_bt_radio_result(uint32_t token, uint8_t transport, const uint8_t address[6],
                         uint8_t addr_type, int8_t rssi, const uint8_t *name, size_t len,
                         bool connectable)
{
    (void)rssi;
    if (token != atomic_load(&active_token)) return;
    const char *observed = NULL;
    if (name && len == sizeof(THEIR_NAME) - 1 && !memcmp(name, THEIR_NAME, len))
        observed = THEIR_NAME;
    if (name && len == sizeof(THEIR_ALIAS) - 1 && !memcmp(name, THEIR_ALIAS, len))
        observed = THEIR_ALIAS;
    if (name && len == sizeof(THEIR_PRODUCT) - 1 && !memcmp(name, THEIR_PRODUCT, len))
        observed = THEIR_PRODUCT;
    if (!observed) return;
    portENTER_CRITICAL(&lock);
    bool first = !target.named;
    target.named = true;
    target.connectable |= connectable;
    target.type = addr_type;
    memcpy(target.address, address, sizeof(target.address));
    target.found = transport == PXA_BT_RADIO_BLE && target.connectable;
    portEXIT_CRITICAL(&lock);
    if (first) print_peer(observed, transport, address, addr_type, ESP_OK);
}

void pxa_bt_radio_scan_done(uint32_t token, esp_err_t status)
{
    atomic_compare_exchange_strong(&active_token, &token, 0);
    printf("BT_PEER scan_done status=%d\n", (int)status);
}

void pxa_bt_radio_link_changed(const uint8_t address[6], uint8_t type, bool connected, esp_err_t status)
{
#ifdef PXA_PEER_PERIPHERAL
    atomic_store(&linked, connected);
#endif
    print_peer(connected ? "connected" : "disconnected", PXA_BT_RADIO_BLE, address, type, status);
}

static esp_err_t scan(uint8_t transport, bool connect_after)
{
    esp_err_t err = pxa_bt_radio_set_visible(0);
    if (err != ESP_OK) return err;
    portENTER_CRITICAL(&lock);
    memset(&target, 0, sizeof(target));
    portEXIT_CRITICAL(&lock);
    atomic_store(&active_token, ++sequence);
    err = pxa_bt_radio_scan(transport, 8, sequence);
    if (err != ESP_OK) {
        atomic_store(&active_token, 0);
        return err;
    }
    for (unsigned i = 0; atomic_load(&active_token) && i < 160; ++i) vTaskDelay(pdMS_TO_TICKS(100));
    if (atomic_load(&active_token)) {
        (void)pxa_bt_radio_cancel();
        return ESP_ERR_TIMEOUT;
    }
    uint8_t address[6], type;
    portENTER_CRITICAL(&lock);
    bool found = connect_after ? target.found : target.named;
    type = target.type;
    memcpy(address, target.address, sizeof(address));
    portEXIT_CRITICAL(&lock);
    if (!found) return ESP_ERR_NOT_FOUND;
    return connect_after ? pxa_bt_radio_connect(address, type, false) : ESP_OK;
}

static esp_err_t command(char cmd)
{
    switch (cmd) {
    case 'p': {
        esp_err_t err = pxa_bt_radio_power(true);
        return err == ESP_OK ? pxa_bt_radio_set_name(OUR_NAME) : err;
    }
    case 'o': return pxa_bt_radio_power(false);
    case 'a': return pxa_bt_radio_set_name(OUR_ALIAS);
    case 'r': return pxa_bt_radio_set_name(OUR_NAME);
    case 'i':
        return pxa_bt_radio_set_name(OUR_ALIAS "!") == ESP_ERR_INVALID_ARG &&
               pxa_bt_radio_set_name("PXA \xe6\x98") == ESP_ERR_INVALID_ARG ? ESP_OK : ESP_FAIL;
    case 'v': return pxa_bt_radio_set_visible(PXA_BT_RADIO_BLE | PXA_BT_RADIO_CLASSIC);
    case 'h': return pxa_bt_radio_set_visible(0);
    case 'b': return scan(PXA_BT_RADIO_BLE, false);
    case 'c': return scan(PXA_BT_RADIO_CLASSIC, false);
    case 'l': return scan(PXA_BT_RADIO_BLE, true);
    case 'd': return pxa_bt_radio_disconnect();
    default: return ESP_ERR_INVALID_ARG;
    }
}

static void run(char cmd)
{
    esp_err_t err = command(cmd);
    printf("BT_PEER %s command=%c rc=%d %s\n", OUR_NAME, cmd, (int)err, esp_err_to_name(err));
}

#ifdef PXA_PEER_PERIPHERAL
_Noreturn void pxa_peer_rom(void);

static void rom_timeout(void *unused)
{
    (void)unused;
    vTaskDelay(pdMS_TO_TICKS(240000));
    puts("BT_PEER return to ROM");
    pxa_peer_rom();
}
#endif

void app_main(void)
{
    setvbuf(stdout, NULL, _IONBF, 0);
#ifdef PXA_PEER_PERIPHERAL
    if (xTaskCreate(rom_timeout, "peer_timeout", 3072, NULL, 5, NULL) != pdPASS)
        pxa_peer_rom();
#endif
    if (nvs_flash_init() != ESP_OK) {
        puts("BT_PEER FAIL nvs_init");
        return;
    }
    run('p');
#ifdef PXA_PEER_PERIPHERAL
    run('v');
#endif
    printf("BT_PEER ready %s. p=power/name o=off v=visible h=hide a=29-byte-name r=restore-name i=invalid-names b=BLE c=classic l=BLE-connect d=disconnect\n",
           OUR_NAME);
#ifdef PXA_PEER_PERIPHERAL
    size_t boot_command = 0;
    bool unattended = true;
    TickType_t started = xTaskGetTickCount();
    (void)fcntl(STDIN_FILENO, F_SETFL, O_NONBLOCK);
    puts("BT_PEER BOOT enters ROM. Without input, reverse roles after 90s. Automatic ROM return after 240s.");
#endif
    for (;;) {
        char cmd;
#ifdef PXA_PEER_PERIPHERAL
        if (unattended && xTaskGetTickCount() - started >= pdMS_TO_TICKS(90000) &&
            !atomic_load(&linked)) {
            unattended = false;
            run('c');
            run('l');
            vTaskDelay(pdMS_TO_TICKS(15000));
            run('d');
            run('v');
        }
#endif
        if (read(STDIN_FILENO, &cmd, 1) == 1) {
#ifdef PXA_PEER_PERIPHERAL
            unattended = false;
            if (cmd == "BOOT"[boot_command]) {
                if (++boot_command == 4) pxa_peer_rom();
            } else {
                boot_command = (cmd == 'B');
            }
#endif
            if (cmd && strchr("povharibcld", cmd)) run(cmd);
        }
        vTaskDelay(pdMS_TO_TICKS(20));
    }
}
