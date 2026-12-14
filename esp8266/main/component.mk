COMPONENT_SRCDIRS := .
COMPONENT_ADD_INCLUDEDIRS := . ../../common
COMPONENT_REQUIRES := esp8266 esp_common freertos nvs_flash app_update spi_flash lwip json mqtt esp_http_client esp-tls

# ISRG Root X1/X2 and Sectigo Public Server Authentication Root E46.
COMPONENT_EMBED_TXTFILES := tls_roots.pem
