if(COMMAND pxa_bluetooth_check_compact_profile)
    pxa_bluetooth_check_compact_profile()
endif()
if(PXA_BLUETOOTH_DISCOVERY STREQUAL "ON" AND (NOT CONFIG_BT_ENABLED
   OR (PXA_BOARD_BT_P4_WIRELESS AND
       (NOT CONFIG_P4_WIRELESS OR NOT CONFIG_BT_CONTROLLER_DISABLED OR NOT CONFIG_BT_NIMBLE_ENABLED
        OR NOT CONFIG_BT_NIMBLE_ROLE_OBSERVER OR CONFIG_BT_NIMBLE_TRANSPORT_UART
        OR NOT CONFIG_BT_NIMBLE_ROLE_CENTRAL OR NOT CONFIG_BT_NIMBLE_GATT_CLIENT
        OR NOT CONFIG_BT_NIMBLE_SECURITY_ENABLE OR CONFIG_BT_NIMBLE_ROLE_PERIPHERAL
        OR CONFIG_BT_NIMBLE_ROLE_BROADCASTER))
   OR (PXA_BOARD_TARGET STREQUAL "esp32s3" AND
       (NOT CONFIG_BT_NIMBLE_ENABLED OR NOT CONFIG_BT_NIMBLE_ROLE_OBSERVER
        OR NOT CONFIG_BT_NIMBLE_ROLE_CENTRAL OR NOT CONFIG_BT_NIMBLE_GATT_CLIENT
        OR NOT CONFIG_BT_NIMBLE_SECURITY_ENABLE))
   OR (PXA_BOARD_TARGET STREQUAL "esp32s31" AND
       (NOT CONFIG_BT_BLUEDROID_ENABLED OR NOT CONFIG_BTDM_CTRL_MODE_BTDM
        OR NOT CONFIG_BT_CLASSIC_ENABLED OR NOT CONFIG_BT_BLE_42_SCAN_EN
        OR NOT CONFIG_BT_GATTC_ENABLE OR NOT CONFIG_BT_BLE_42_ADV_EN OR NOT CONFIG_BT_BLE_SMP_ENABLE))))
    message(FATAL_ERROR "Existing sdkconfig overrides the Bluetooth profile. Use a fresh PXA_FIRMWARE_BUILD_ROOT for the Bluetooth build.")
endif()
# A persisted sdkconfig keeps the larger startup DMA reserve it was generated
# with. The P4 wireless Bluetooth profile lowers it so NimBLE has internal SRAM
# left; a stale value makes PSRAM startup abort with ESP_ERR_NO_MEM before
# app_main. Reject that image instead of producing one that panics on boot.
if(PXA_BLUETOOTH_DISCOVERY STREQUAL "ON" AND PXA_BOARD_BT_P4_WIRELESS)
    file(STRINGS "${CMAKE_CURRENT_LIST_DIR}/esp32p4.defaults"
        pxa_bt_p4_reserve_line REGEX "^CONFIG_SPIRAM_MALLOC_RESERVE_INTERNAL=")
    string(REGEX REPLACE "^CONFIG_SPIRAM_MALLOC_RESERVE_INTERNAL=" ""
        pxa_bt_p4_reserve "${pxa_bt_p4_reserve_line}")
    if(NOT pxa_bt_p4_reserve MATCHES "^[0-9]+$")
        message(FATAL_ERROR "Missing SPIRAM_MALLOC_RESERVE_INTERNAL in cmake/bluetooth/esp32p4.defaults")
    endif()
    if(CONFIG_SPIRAM_MALLOC_RESERVE_INTERNAL GREATER pxa_bt_p4_reserve)
        message(FATAL_ERROR
            "Existing sdkconfig reserves ${CONFIG_SPIRAM_MALLOC_RESERVE_INTERNAL} bytes of internal DMA RAM, "
            "but the P4 wireless Bluetooth profile allows ${pxa_bt_p4_reserve}. "
            "Review ${SDKCONFIG} or use a fresh PXA_FIRMWARE_BUILD_ROOT for the Bluetooth build.")
    endif()
endif()
if(PXA_BLUETOOTH_DISCOVERY STREQUAL "OFF" AND CONFIG_BT_ENABLED AND
   (PXA_BOARD_TARGET MATCHES "^(esp32s3|esp32s31)$" OR PXA_BOARD_BT_P4_WIRELESS))
    message(FATAL_ERROR "Existing sdkconfig still enables Bluetooth. Use a fresh PXA_FIRMWARE_BUILD_ROOT for a build without Bluetooth.")
endif()
