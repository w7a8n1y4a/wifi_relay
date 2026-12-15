// SPDX-License-Identifier: AGPL-3.0-only
#include "pu8266_config.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "driver/gpio.h"
#include "esp_ota_ops.h"
#include "esp_partition.h"
#include "nvs.h"
#include "nvs_flash.h"
#include "pu_base64.h"
#include "pu_documents.h"

static const char *TAG_KEY = "PU_TAG_VERSION";
static const char *NAMESPACE = "wifi_relay";

static bool get_string(const cJSON *values, const char *key, const char *fallback,
                       size_t maximum, const char **result)
{
    const cJSON *item = cJSON_GetObjectItemCaseSensitive(values, key);
    if (item == NULL) {
        *result = fallback;
    } else if (cJSON_IsString(item) && strlen(item->valuestring) <= maximum) {
        *result = item->valuestring;
    } else {
        return false;
    }
    return true;
}

static bool get_int(const cJSON *values, const char *key, int fallback,
                    int minimum, int maximum, int *result)
{
    const cJSON *item = cJSON_GetObjectItemCaseSensitive(values, key);
    int64_t parsed = fallback;
    if ((item != NULL && !pu_json_int64(item, &parsed)) ||
        parsed < minimum || parsed > maximum) {
        return false;
    }
    *result = (int)parsed;
    return true;
}

static bool get_bool(const cJSON *values, const char *key, bool fallback, bool *result)
{
    const cJSON *item = cJSON_GetObjectItemCaseSensitive(values, key);
    if (item != NULL && !cJSON_IsBool(item)) {
        return false;
    }
    *result = item == NULL ? fallback : cJSON_IsTrue(item);
    return true;
}

static bool valid_host(const char *text, size_t length, bool port_allowed)
{
    if (length == 0 || length > 140 || !isalnum((unsigned char)text[0])) {
        return false;
    }
    size_t index = 0;
    while (index < length &&
           (isalnum((unsigned char)text[index]) || text[index] == '-' || text[index] == '.')) {
        ++index;
    }
    if (index == length) {
        return true;
    }
    if (!port_allowed || text[index++] != ':' || index == length || length - index > 5) {
        return false;
    }
    unsigned port = 0;
    for (; index < length; ++index) {
        if (!isdigit((unsigned char)text[index])) {
            return false;
        }
        port = port * 10 + (text[index] - '0');
    }
    return port > 0 && port <= 65535;
}

bool relay_origin(const char *url, size_t *length)
{
    size_t scheme;
    if (strncmp(url, "https://", 8) == 0) {
        scheme = 8;
    } else if (strncmp(url, "http://", 7) == 0) {
        scheme = 7;
    } else {
        return false;
    }
    size_t host = strcspn(url + scheme, "/?#");
    if (!valid_host(url + scheme, host, true)) {
        return false;
    }
    for (const unsigned char *ch = (const unsigned char *)url; *ch != 0; ++ch) {
        if (*ch < 0x21 || *ch == 0x7f || *ch == '\\') {
            return false;
        }
    }
    *length = scheme + host;
    return true;
}

static bool unit_uuid(const char *token, char *uuid)
{
    const char *first = strchr(token, '.');
    const char *second = first == NULL ? NULL : strchr(first + 1, '.');
    if (first == token || second == NULL || second == first + 1 ||
        second[1] == 0 || strchr(second + 1, '.') != NULL) {
        return false;
    }
    const char *p = token;
    for (; *p; ++p) {
        if (!isalnum((unsigned char)*p) && *p != '.' && *p != '-' && *p != '_') {
            return false;
        }
    }
    char payload[132];
    size_t length;
    size_t payload_length = (size_t)(second - first - 1);
    size_t padded = (payload_length + 3) & ~(size_t)3;
    char encoded[164];
    if (padded > sizeof(encoded)) return false;
    for (size_t i = 0; i < payload_length; ++i) {
        char ch = first[1 + i];
        encoded[i] = ch == '-' ? '+' : ch == '_' ? '/' : ch;
    }
    memset(encoded + payload_length, '=', padded - payload_length);
    if (!pu_base64_decode((uint8_t *)payload, sizeof(payload) - 1, &length,
                          encoded, padded)) {
        return false;
    }
    payload[length] = 0;
    cJSON *claims = cJSON_ParseWithOpts(payload, NULL, true);
    const cJSON *id = cJSON_GetObjectItemCaseSensitive(claims, "uuid");
    const cJSON *role = cJSON_GetObjectItemCaseSensitive(claims, "type");
    bool valid = cJSON_IsString(id) && pu_uuid_valid(id->valuestring) &&
                 cJSON_IsString(role) && strcmp(role->valuestring, "Unit") == 0;
    if (valid) {
        memcpy(uuid, id->valuestring, 37);
    }
    cJSON_Delete(claims);
    return valid;
}

static bool output_pin(int pin)
{
    /* Flash, UART0 and bootstrap pins are excluded from the relay GPIO choices. */
    switch (pin) {
    case 4: case 5: case 12: case 13: case 14:
        return true;
    default:
        return false;
    }
}

static bool retain_config_strings(relay_config_t *config)
{
    const char **fields[] = {
        &config->ssid, &config->password, &config->token, &config->tag, &config->broker,
    };
    size_t lengths[sizeof(fields) / sizeof(*fields)];
    size_t total = 0;
    for (size_t i = 0; i < sizeof(fields) / sizeof(*fields); ++i) {
        lengths[i] = strlen(*fields[i]) + 1;
        total += lengths[i];
    }
    config->strings = malloc(total);
    if (config->strings == NULL) return false;

    char *cursor = config->strings;
    for (size_t i = 0; i < sizeof(fields) / sizeof(*fields); ++i) {
        memcpy(cursor, *fields[i], lengths[i]);
        *fields[i] = cursor;
        cursor += lengths[i];
    }
    return true;
}

bool relay_config_parse(const char *text, size_t length, relay_config_t *result)
{
    memset(result, 0, sizeof(*result));
    cJSON *values = pu_dotenv_parse(text, length);
    if (!values) {
        return false;
    }
    const char *domain, *scheme;
    int hz, ping;
    if (!get_string(values, "PU_DOMAIN", NULL, 128, &domain) ||
        !get_string(values, "PU_HTTP_TYPE", "https", 5, &scheme) ||
        !get_string(values, "PU_MQTT_HOST", NULL, 128, &result->broker) ||
        !get_string(values, "PU_AUTH_TOKEN", NULL, 163, &result->token) ||
        !get_string(values, TAG_KEY, NULL, 1024, &result->tag) ||
        !get_string(values, "PUC_WIFI_SSID", NULL, 32, &result->ssid) ||
        !get_string(values, "PUC_WIFI_PASS", "", 64, &result->password) ||
        !get_int(values, "PIN_RELAY", -1, -1, 16, &result->pin) ||
        !get_int(values, "PIN_RELAY_PWM_FREQUENCY", 10000, 1, 10000, &hz) ||
        !get_int(values, "PU_MQTT_PORT", 1883, 1, 65535, &result->broker_port) ||
        !get_int(values, "PU_MQTT_KEEPALIVE", 60, 1, 600, &result->keepalive) ||
        !get_int(values, "PU_MQTT_PING_INTERVAL", 20, 1, 600, &ping) ||
        !get_int(values, "PU_STATE_SEND_INTERVAL", 60, 1, 600, &result->state_interval) ||
        !get_bool(values, "RELAY_ACTIVE_LOW", false, &result->active_low) ||
        !get_bool(values, "FF_TIMER_COMMAND_ENABLE", false, &result->timers)) {
        goto invalid;
    }
    /* The RTOS SDK sends PINGREQ after half the advertised keepalive. */
    if (ping * 2 < result->keepalive) result->keepalive = ping * 2;
    if (result->pin == -1) {
        result->pin = 5;
    }
    if (!output_pin(result->pin) || !domain || !valid_host(domain, strlen(domain), true) ||
        !result->broker || !valid_host(result->broker, strlen(result->broker), false) ||
        !result->ssid || !*result->ssid || !result->tag || !*result->tag ||
        !result->token || !unit_uuid(result->token, result->uuid)) {
        goto invalid;
    }
    if (strcmp(scheme, "https") != 0 && strcmp(scheme, "http") != 0) {
        goto invalid;
    }
    result->pwm_hz = (unsigned)hz;
    snprintf(result->origin, sizeof(result->origin), "%s://%s", scheme, domain);
    const cJSON *minimum = cJSON_GetObjectItemCaseSensitive(values, "PU_MIN_LOG_LEVEL");
    if (cJSON_IsString(minimum) && strlen(minimum->valuestring) < sizeof(result->log_minimum)) {
        strcpy(result->log_minimum, minimum->valuestring);
    }
    result->log_limit = INT64_MAX;
    (void)pu_json_int64(cJSON_GetObjectItemCaseSensitive(values, "PU_MAX_LOG_LENGTH"),
                        &result->log_limit);
    if (!retain_config_strings(result)) goto invalid;
    cJSON_Delete(values);
    return true;

invalid:
    cJSON_Delete(values);
    relay_config_free(result);
    return false;
}

void relay_config_free(relay_config_t *config)
{
    free(config->strings);
    memset(config, 0, sizeof(*config));
}

static uint32_t env_hash(const char *text, size_t length)
{
    uint32_t hash = UINT32_C(2166136261);
    for (size_t i = 0; i < length; ++i) {
        hash = (hash ^ (unsigned char)text[i]) * UINT32_C(16777619);
    }
    return hash;
}

static size_t read_blob(nvs_handle storage, const char *key, char *buffer, size_t limit)
{
    size_t length = limit;
    if (nvs_get_blob(storage, key, buffer, &length) != ESP_OK) {
        return 0;
    }
    return length;
}

esp_err_t relay_config_load(relay_config_t *config)
{
    memset(config, 0, sizeof(*config));
    esp_err_t err = nvs_flash_init();
    if (err != ESP_OK) return err;
    nvs_handle storage;
    err = nvs_open(NAMESPACE, NVS_READWRITE, &storage);
    if (err != ESP_OK) return err;
    char *text = malloc(PU8266_ENV_LIMIT + sizeof(uint32_t));
    if (text == NULL) {
        nvs_close(storage);
        return ESP_ERR_NO_MEM;
    }

    const esp_partition_t *raw = esp_partition_find_first(
        ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_ANY, "pu_env");
    bool parsed = false;
    if (raw != NULL && raw->size == PU8266_ENV_LIMIT &&
        esp_partition_read(raw, 0, text, raw->size) == ESP_OK) {
        size_t length = 0;
        while (length < raw->size && (uint8_t)text[length] != UINT8_MAX) ++length;
        uint32_t previous = 0;
        uint32_t actual = env_hash(text, length);
        bool same = nvs_get_u32(storage, "import_hash", &previous) == ESP_OK &&
                    previous == actual;
        if (length && !same && relay_config_parse(text, length, config)) {
            err = nvs_set_blob(storage, "env", text, length);
            if (err == ESP_OK) err = nvs_set_u32(storage, "import_hash", actual);
            if (err == ESP_OK) err = nvs_erase_key(storage, "update");
            if (err == ESP_ERR_NVS_NOT_FOUND) err = ESP_OK;
            if (err == ESP_OK) err = nvs_commit(storage);
            if (err != ESP_OK) goto finish;
            parsed = true;
        }
    }

    if (!parsed) {
        size_t length = read_blob(storage, "update", text, PU8266_ENV_LIMIT + sizeof(uint32_t));
        uint32_t target = 0;
        if (length > sizeof(target)) memcpy(&target, text, sizeof(target));
        const esp_partition_t *running = esp_ota_get_running_partition();
        if (length > sizeof(target) && running && target == running->address &&
            relay_config_parse(text + sizeof(target), length - sizeof(target), config)) {
            err = nvs_set_blob(storage, "env", text + sizeof(target), length - sizeof(target));
            if (err == ESP_OK) err = nvs_erase_key(storage, "update");
            if (err == ESP_OK) err = nvs_commit(storage);
            if (err != ESP_OK) goto finish;
            parsed = true;
        }
    }

    if (!parsed) {
        size_t length = read_blob(storage, "env", text, PU8266_ENV_LIMIT);
        parsed = length && relay_config_parse(text, length, config);
    }
    err = parsed ? ESP_OK : ESP_ERR_NOT_FOUND;

finish:
    free(text);
    nvs_close(storage);
    if (err != ESP_OK) relay_config_free(config);
    return err;
}

static esp_err_t save(const char *key, const char *text, size_t length)
{
    nvs_handle storage;
    esp_err_t err = nvs_open(NAMESPACE, NVS_READWRITE, &storage);
    if (err != ESP_OK) return err;
    if ((err = nvs_set_blob(storage, key, text, length)) == ESP_OK) {
        err = nvs_commit(storage);
    }
    nvs_close(storage);
    return err;
}

esp_err_t relay_config_save(const char *text, size_t length)
{
    return length > PU8266_ENV_LIMIT ? ESP_ERR_INVALID_SIZE : save("env", text, length);
}

esp_err_t relay_config_stage(char *blob, size_t length, uint32_t app_address)
{
    if (length > PU8266_ENV_LIMIT) return ESP_ERR_INVALID_SIZE;
    memcpy(blob, &app_address, sizeof(app_address));
    return save("update", blob, length + sizeof(app_address));
}

static bool is_tag_assignment(const char *line)
{
    return strncmp(line, "PU_TAG_VERSION=", sizeof("PU_TAG_VERSION=") - 1) == 0;
}

char *relay_config_keep_tag(const char *text, const char *tag, size_t *length)
{
    cJSON *value = cJSON_CreateString(tag);
    char *quoted = value ? cJSON_PrintUnformatted(value) : NULL;
    cJSON_Delete(value);
    if (quoted == NULL) return NULL;
    size_t capacity = strlen(TAG_KEY) + strlen(quoted) + sizeof("=\n");
    for (const char *line = text; *line;) {
        size_t count = strcspn(line, "\n");
        if (!is_tag_assignment(line)) capacity += count + 1;
        line += count + (line[count] == '\n' ? 1 : 0);
    }
    if (capacity > PU8266_ENV_LIMIT + 1) {
        cJSON_free(quoted);
        return NULL;
    }
    char *result = malloc(capacity);
    if (result == NULL) {
        cJSON_free(quoted);
        return NULL;
    }

    int n = snprintf(result, capacity, "%s=%s\n", TAG_KEY, quoted);
    cJSON_free(quoted);
    if (n < 0 || (size_t)n >= capacity) {
        free(result);
        return NULL;
    }
    size_t output = (size_t)n;
    for (const char *line = text; *line;) {
        size_t count = strcspn(line, "\n");
        if (!is_tag_assignment(line)) {
            memcpy(result + output, line, count);
            output += count;
            result[output++] = '\n';
        }
        line += count + (line[count] == '\n' ? 1 : 0);
    }
    result[output] = 0;
    *length = output;
    return result;
}
