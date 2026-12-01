# Both radio sources and Settings must agree on the features this build can run.
set(pxa_bt_backend "")
if(CONFIG_IDF_TARGET_ESP32S31 AND CONFIG_BT_BLUEDROID_ENABLED AND CONFIG_BT_CLASSIC_ENABLED
   AND CONFIG_BT_CTRL_BREDR_ENABLE AND CONFIG_BT_CTRL_BLE_ENABLE AND CONFIG_BT_BLE_42_SCAN_EN)
    set(pxa_bt_backend "radio_bluedroid.c")
elseif(CONFIG_IDF_TARGET_ESP32S3 AND CONFIG_BT_CONTROLLER_ENABLED
       AND CONFIG_BT_NIMBLE_ENABLED AND CONFIG_BT_NIMBLE_ROLE_OBSERVER)
    set(pxa_bt_backend "radio_nimble.c")
endif()
