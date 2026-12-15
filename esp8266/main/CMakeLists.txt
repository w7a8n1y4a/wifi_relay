idf_component_register(
    SRCS "relay8266.c" "relay_log.c" "pu8266_config.c" "pu8266_http.c" "pu_documents.c" "pu_base64.c" "relay_shared.c"
    INCLUDE_DIRS "." "../../common"
    REQUIRES esp8266 esp_common freertos nvs_flash app_update spi_flash lwip json mqtt esp_http_client)
