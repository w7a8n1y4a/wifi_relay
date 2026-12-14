/* From pepeunit_esp_idf_client e6c340e, AGPL-3.0-only. */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

bool pu_base64_decode(uint8_t *out, size_t capacity, size_t *written,
                      const char *encoded, size_t length);
char *pu_base64_encode(const uint8_t *input, size_t length);
