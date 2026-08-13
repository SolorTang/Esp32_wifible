idf_component_register(SRCS "main.c"
                    "ble_provision.c"
                    INCLUDE_DIRS "."
                    REQUIRES BSP bt nvs_flash mdns wpa_supplicant esp_wifi esp_netif lwip esp_https_ota esp_http_client mbedtls)

