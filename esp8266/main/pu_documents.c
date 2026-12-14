/* From pepeunit_esp_idf_client e6c340e, AGPL-3.0-only. */
#include "pu_documents.h"

#include <errno.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>

bool pu_text_valid(const char *text, size_t length) {
  if (text == NULL || length == 0) {
    return false;
  }
  size_t i = 0;
  while (i < length) {
    unsigned char first = (unsigned char)text[i++];
    if (first == 0) {
      return false;
    }
    if (first < 0x80) {
      continue;
    }
    size_t continuation;
    unsigned char minimum = 0x80;
    unsigned char maximum = 0xbf;
    if (first >= 0xc2 && first <= 0xdf) {
      continuation = 1;
    } else if (first >= 0xe0 && first <= 0xef) {
      continuation = 2;
      if (first == 0xe0) minimum = 0xa0;
      if (first == 0xed) maximum = 0x9f;
    } else if (first >= 0xf0 && first <= 0xf4) {
      continuation = 3;
      if (first == 0xf0) minimum = 0x90;
      if (first == 0xf4) maximum = 0x8f;
    } else {
      return false;
    }
    if (length - i < continuation || (unsigned char)text[i] < minimum ||
        (unsigned char)text[i] > maximum) {
      return false;
    }
    ++i;
    for (size_t j = 1; j < continuation; ++j) {
      unsigned char next = (unsigned char)text[i++];
      if (next < 0x80 || next > 0xbf) {
        return false;
      }
    }
  }
  return true;
}

static bool ascii_letter(char value) {
  return (value >= 'a' && value <= 'z') || (value >= 'A' && value <= 'Z');
}

static bool digit(char value) {
  return value >= '0' && value <= '9';
}

/* RTOS SDK v3.4 ships an older cJSON with void AddItemToObject. */
static bool add_item(cJSON *object, const char *key, cJSON *value) {
  cJSON_AddItemToObject(object, key, value);
  return cJSON_GetObjectItemCaseSensitive(object, key) == value;
}

bool pu_uuid_valid(const char *value) {
  if (value == NULL || strlen(value) != 36) {
    return false;
  }
  for (size_t i = 0; i < 36; ++i) {
    char ch = value[i];
    if (i == 8 || i == 13 || i == 18 || i == 23) {
      if (ch != '-') return false;
    } else if (!digit(ch) && !(ch >= 'a' && ch <= 'f') &&
               !(ch >= 'A' && ch <= 'F')) {
      return false;
    }
  }
  return true;
}

static bool valid_key(const char *key, bool dotenv) {
  if (*key == '\0' || (dotenv && !ascii_letter(*key) && *key != '_')) {
    return false;
  }
  for (; *key != '\0'; ++key) {
    if (!ascii_letter(*key) && !digit(*key) && *key != '_' &&
        (dotenv || (*key != '-' && *key != '.'))) {
      return false;
    }
  }
  return true;
}

static char *next_line(char **remaining) {
  char *line = *remaining;
  if (line == NULL) {
    return NULL;
  }
  char *next = strchr(line, '\n');
  if (next != NULL) {
    *next = '\0';
    ++next;
  }
  *remaining = next;
  size_t length = strlen(line);
  if (length > 0 && line[length - 1] == '\r') {
    line[length - 1] = '\0';
  }
  return line;
}

static bool json_number(const char *value, bool *integer) {
  const char *p = value;
  if (*p == '-') ++p;
  if (!digit(*p)) return false;
  if (*p == '0') {
    ++p;
  } else {
    while (digit(*p)) ++p;
  }
  *integer = true;
  if (*p == '.') {
    *integer = false;
    if (!digit(*++p)) return false;
    while (digit(*p)) ++p;
  }
  if (*p == 'e' || *p == 'E') {
    *integer = false;
    ++p;
    if (*p == '+' || *p == '-') ++p;
    if (!digit(*p)) return false;
    while (digit(*p)) ++p;
  }
  return *p == '\0';
}

bool pu_json_int64(const cJSON *item, int64_t *value) {
  if (cJSON_IsRaw(item)) {
    errno = 0;
    char *end;
    long long parsed = strtoll(item->valuestring, &end, 10);
    if (errno == 0 && end != item->valuestring && *end == '\0') {
      *value = (int64_t)parsed;
      return true;
    }
  } else if (cJSON_IsNumber(item)) {
    double number = item->valuedouble;
    if (number >= -0x1p63 && number < 0x1p63 && trunc(number) == number) {
      *value = (int64_t)number;
      return true;
    }
  }
  return false;
}

static cJSON *json_string(const char *value) {
  if (*value != '"') {
    return NULL;
  }
  /* A C string cannot hold a decoded U+0000. */
  for (const char *p = value; *p != '\0'; ++p) {
    if (*p == '\\') {
      ++p;
      if (*p == '\0' || strncmp(p, "u0000", 5) == 0) {
        return NULL;
      }
    }
  }
  cJSON *item = cJSON_ParseWithOpts(value, NULL, true);
  if (!cJSON_IsString(item)) {
    cJSON_Delete(item);
    return NULL;
  }
  return item;
}

static cJSON *dotenv_collection(char *text) {
  char *source = text + 1;
  char *end = text + strlen(text) - 1;
  if (end <= source || *end != '\'') {
    return NULL;
  }
  char *destination = source;
  while (source < end) {
    if (*source == '\\') {
      ++source;
      if (source == end || (*source != '\\' && *source != '\'')) {
        return NULL;
      }
    } else if (*source == '\'') {
      return NULL;
    }
    *destination++ = *source++;
  }
  *destination = '\0';
  cJSON *parsed = cJSON_ParseWithOpts(text + 1, NULL, true);
  if (!cJSON_IsObject(parsed) && !cJSON_IsArray(parsed)) {
    cJSON_Delete(parsed);
    return NULL;
  }
  cJSON_Delete(parsed);
  /* Keep the original numbers, including nested signed 64-bit integers. */
  return cJSON_CreateRaw(text + 1);
}

static cJSON *dotenv_value(char *text) {
  if (*text == '"') {
    return json_string(text);
  }
  if (*text == '\'') {
    return dotenv_collection(text);
  }
  if (strcmp(text, "null") == 0) return cJSON_CreateNull();
  if (strcmp(text, "true") == 0) return cJSON_CreateTrue();
  if (strcmp(text, "false") == 0) return cJSON_CreateFalse();
  bool integer = false;
  if (json_number(text, &integer)) {
    if (integer) {
      errno = 0;
      (void)strtoll(text, NULL, 10);
      return errno == 0 ? cJSON_CreateRaw(text) : NULL;
    }
    cJSON *number = cJSON_ParseWithOpts(text, NULL, true);
    if (cJSON_IsNumber(number) && isfinite(number->valuedouble)) {
      return number;
    }
    cJSON_Delete(number);
    return NULL;
  }
  if (strpbrk(text, "\t\"'\\") != NULL) {
    return NULL;
  }
  return cJSON_CreateString(text);
}

cJSON *pu_dotenv_parse(const char *text, size_t length) {
  if (!pu_text_valid(text, length)) {
    return NULL;
  }
  char *data = strndup(text, length);
  cJSON *document = cJSON_CreateObject();
  if (data == NULL || document == NULL) {
    free(data);
    cJSON_Delete(document);
    return NULL;
  }
  char *cursor = data;
  for (char *line; (line = next_line(&cursor)) != NULL;) {
    if (line[0] == '\0' || line[0] == '#') {
      continue;
    }
    char *equals = strchr(line, '=');
    if (equals == NULL) goto invalid;
    *equals = '\0';
    if (!valid_key(line, true) || cJSON_GetObjectItemCaseSensitive(document, line)) {
      goto invalid;
    }
    cJSON *value = dotenv_value(equals + 1);
    if (value == NULL || !add_item(document, line, value)) {
      cJSON_Delete(value);
      goto invalid;
    }
  }
  free(data);
  return document;

invalid:
  free(data);
  cJSON_Delete(document);
  return NULL;
}

static bool valid_topic(const char *address) {
  const char *slash = strchr(address, '/');
  return slash != NULL && slash != address && pu_uuid_valid(slash + 1) &&
         strpbrk(address, "+# \t\r\n") == NULL;
}

static bool valid_entry(const cJSON *entry) {
  return entry == NULL ||
         cJSON_IsString(cJSON_GetObjectItemCaseSensitive(entry, "topic"));
}

cJSON *pu_topics_parse(const char *text, size_t length) {
  if (!pu_text_valid(text, length)) return NULL;
  char *data = strndup(text, length);
  cJSON *map = cJSON_CreateObject();
  if (data == NULL || map == NULL) {
    free(data);
    cJSON_Delete(map);
    return NULL;
  }
  cJSON *section = NULL;
  cJSON *entry = NULL;
  char *cursor = data;
  for (char *line; (line = next_line(&cursor)) != NULL;) {
    if (line[0] == '\0' || line[0] == '#') continue;
    if (strcmp(line, "version: 1") == 0) {
      if (cJSON_GetObjectItemCaseSensitive(map, "version") != NULL ||
          !cJSON_AddNumberToObject(map, "version", 1)) goto invalid;
    } else if (strncmp(line, "input:", 6) == 0 ||
               strncmp(line, "output:", 7) == 0) {
      if (!valid_entry(entry)) goto invalid;
      entry = NULL;
      char *end = strchr(line, ':');
      bool empty = strcmp(end + 1, " {}") == 0;
      if (!empty && end[1] != '\0') goto invalid;
      *end = '\0';
      if (cJSON_GetObjectItemCaseSensitive(map, line) != NULL) goto invalid;
      section = cJSON_AddObjectToObject(map, line);
      if (section == NULL) goto invalid;
      if (empty) section = NULL;
    } else if (strncmp(line, "    topic: ", 11) == 0) {
      if (entry == NULL ||
          cJSON_GetObjectItemCaseSensitive(entry, "topic") != NULL) goto invalid;
      cJSON *address = json_string(line + 11);
      if (address == NULL || !valid_topic(address->valuestring) ||
          !add_item(entry, "topic", address)) {
        cJSON_Delete(address);
        goto invalid;
      }
    } else if (strncmp(line, "    qos: ", 9) == 0) {
      if (entry == NULL ||
          cJSON_GetObjectItemCaseSensitive(entry, "qos") != NULL ||
          (strcmp(line + 9, "0") != 0 && strcmp(line + 9, "1") != 0) ||
          !cJSON_AddNumberToObject(entry, "qos", line[9] - '0')) goto invalid;
    } else if (strncmp(line, "  \"", 3) == 0) {
      size_t size = strlen(line);
      if (section == NULL || !valid_entry(entry) || line[size - 1] != ':') {
        goto invalid;
      }
      line[size - 1] = '\0';
      cJSON *key = json_string(line + 2);
      if (key == NULL || !valid_key(key->valuestring, false) ||
          cJSON_GetObjectItemCaseSensitive(section, key->valuestring) != NULL) {
        cJSON_Delete(key);
        goto invalid;
      }
      entry = cJSON_AddObjectToObject(section, key->valuestring);
      cJSON_Delete(key);
      if (entry == NULL) goto invalid;
    } else {
      goto invalid;
    }
  }
  if (!valid_entry(entry) ||
      cJSON_GetObjectItemCaseSensitive(map, "version") == NULL ||
      cJSON_GetObjectItemCaseSensitive(map, "input") == NULL ||
      cJSON_GetObjectItemCaseSensitive(map, "output") == NULL) {
    goto invalid;
  }
  free(data);
  return map;

invalid:
  free(data);
  cJSON_Delete(map);
  return NULL;
}
