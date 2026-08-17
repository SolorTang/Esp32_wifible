idf_component_register(SRCS "main.c" "ble_provision.c"
                    INCLUDE_DIRS "."
                    REQUIRES BSP bt nvs_flash mdns esp_event esp_wifi esp_netif
                              esp_https_ota esp_http_client mbedtls app_update)
