/* From pepeunit_esp_idf_client e6c340e, AGPL-3.0-only. */
#include "pu_base64.h"

#include <stdlib.h>
#include <string.h>

static const char alphabet[] =
    "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

bool pu_base64_decode(uint8_t *out, size_t capacity, size_t *written,
                      const char *encoded, size_t length) {
  if (length % 4 != 0) return false;
  *written = 0;
  for (size_t i = 0; i < length; i += 4) {
    uint32_t block = 0;
    size_t padding = 0;
    for (size_t j = 0; j < 4; ++j) {
      block <<= 6;
      char ch = encoded[i + j];
      if (ch == '=' && i + 4 == length && j >= 2) {
        ++padding;
      } else {
        const char *symbol = ch == '\0' ? NULL : strchr(alphabet, ch);
        if (symbol == NULL || padding != 0) return false;
        block |= (uint32_t)(symbol - alphabet);
      }
    }
    size_t bytes = 3 - padding;
    if (capacity - *written < bytes ||
        (padding == 1 && (block & 0xffU) != 0) ||
        (padding == 2 && (block & 0xffffU) != 0)) {
      return false;
    }
    for (size_t j = 0; j < bytes; ++j) {
      out[(*written)++] = (uint8_t)(block >> (16 - j * 8));
    }
  }
  return true;
}

char *pu_base64_encode(const uint8_t *input, size_t length) {
  if (length > ((SIZE_MAX - 1) / 4) * 3) return NULL;
  char *out = malloc(4 * ((length + 2) / 3) + 1);
  if (out == NULL) return NULL;
  size_t pos = 0;
  for (size_t i = 0; i < length; i += 3) {
    size_t left = length - i;
    uint32_t block = (uint32_t)input[i] << 16;
    if (left > 1) block |= (uint32_t)input[i + 1] << 8;
    if (left > 2) block |= input[i + 2];
    out[pos++] = alphabet[(block >> 18) & 63];
    out[pos++] = alphabet[(block >> 12) & 63];
    out[pos++] = left > 1 ? alphabet[(block >> 6) & 63] : '=';
    out[pos++] = left > 2 ? alphabet[block & 63] : '=';
  }
  out[pos] = '\0';
  return out;
}
