/* From pepeunit_esp_idf_client e6c340e, AGPL-3.0-only. */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "cJSON.h"

bool pu_text_valid(const char *text, size_t length);
cJSON *pu_dotenv_parse(const char *text, size_t length);
cJSON *pu_topics_parse(const char *text, size_t length);
bool pu_json_int64(const cJSON *item, int64_t *value);
bool pu_uuid_valid(const char *value);
