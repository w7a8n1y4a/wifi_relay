#pragma once

#include "pu8266_config.h"

#define PU8266_TOPICS_LIMIT 6144

bool relay_tls_prepare(void);
esp_err_t relay_http_get(const relay_config_t *config, const char *resource,
                         const char *accept, size_t limit, char **out,
                         size_t *out_length);
esp_err_t relay_http_install(const relay_config_t *config, const char *url,
                             const char *dotenv, size_t length);
