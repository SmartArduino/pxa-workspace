#include "identity_io.h"

#include <string.h>
#include "nvs.h"
#include "pxsys/types.h"

esp_err_t pxa_bt_load_name(char name[PXSYS_BT_NAME_MAX])
{
    nvs_handle_t handle;
    esp_err_t err = nvs_open("pxa_bt", NVS_READONLY, &handle);
    if (err == ESP_ERR_NVS_NOT_FOUND) return ESP_OK;
    if (err != ESP_OK) return err;
    char stored[PXSYS_BT_NAME_MAX];
    size_t size = sizeof(stored);
    err = nvs_get_str(handle, "name", stored, &size);
    nvs_close(handle);
    if (err == ESP_ERR_NVS_NOT_FOUND) return ESP_OK;
    if (err != ESP_OK) return err;
    if (size < 2 || size > sizeof(stored) || stored[size - 1] ||
        !pxsys_display_text_validate(pxsys_string(stored, size - 1), sizeof(stored) - 1))
        return ESP_ERR_INVALID_ARG;
    memcpy(name, stored, size);
    return ESP_OK;
}

esp_err_t pxa_bt_save_name(const char *name)
{
    nvs_handle_t handle;
    esp_err_t err = nvs_open("pxa_bt", NVS_READWRITE, &handle);
    if (err != ESP_OK) return err;
    err = nvs_set_str(handle, "name", name);
    if (err == ESP_OK) err = nvs_commit(handle);
    nvs_close(handle);
    return err;
}

esp_err_t pxa_bt_load_preferences(pxa_bt_preferences_t *preferences)
{
    nvs_handle_t handle;
    esp_err_t err = nvs_open("pxa_bt", NVS_READONLY, &handle);
    if (err == ESP_ERR_NVS_NOT_FOUND) return ESP_OK;
    if (err != ESP_OK) return err;
    pxa_bt_preferences_t stored;
    size_t size = sizeof(stored);
    err = nvs_get_blob(handle, "preferences", &stored, &size);
    nvs_close(handle);
    if (err == ESP_ERR_NVS_NOT_FOUND) return ESP_OK;
    if (err != ESP_OK) return err;
    if (size != sizeof(stored) || stored.enabled > 1 || stored.has_peer > 1 || stored.type > 3)
        return ESP_ERR_INVALID_ARG;
    *preferences = stored;
    return ESP_OK;
}

esp_err_t pxa_bt_save_preferences(const pxa_bt_preferences_t *preferences)
{
    nvs_handle_t handle;
    esp_err_t err = nvs_open("pxa_bt", NVS_READWRITE, &handle);
    if (err != ESP_OK) return err;
    err = nvs_set_blob(handle, "preferences", preferences, sizeof(*preferences));
    if (err == ESP_OK) err = nvs_commit(handle);
    nvs_close(handle);
    return err;
}
