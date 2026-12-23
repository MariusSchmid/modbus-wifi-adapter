idf_component_register(
    SRCS "modbus_gateway.c"
    INCLUDE_DIRS "include"
    REQUIRES lwip rs485 config_store foxess_emulator esp_timer
)
