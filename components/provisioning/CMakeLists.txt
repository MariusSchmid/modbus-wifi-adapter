idf_component_register(
    SRCS "provisioning.c"
    INCLUDE_DIRS "include"
    REQUIRES esp_http_server esp_wifi esp_netif lwip config_store esp_timer wifi_manager
)
