#pragma once

#include "esp_partition.h"
#include "pu8266_config.h"

#define PU8266_TOPICS_LIMIT 6144

bool relay_tls_prepare(void);
/* The returned buffer reserves prefix_bytes before the NUL-terminated body. */
esp_err_t relay_http_get(const relay_config_t *config, const char *resource,
                         const char *accept, size_t limit, size_t prefix_bytes, char **out,
                         size_t *out_length);
esp_err_t relay_http_download_firmware(const relay_config_t *config, const char *url,
                                       const esp_partition_t **destination);
