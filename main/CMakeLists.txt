idf_component_register(
    SRCS "main.c"
    INCLUDE_DIRS "."
    REQUIRES
        config_store
        rs485
        button
        status_led
        wifi_manager
        provisioning
        modbus_gateway
        foxess_emulator
        nvs_flash
        esp_wifi
        esp_netif
        esp_event
        esp_timer
)
