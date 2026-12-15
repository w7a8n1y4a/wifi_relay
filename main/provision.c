#include "provision.h"

#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "esp_partition.h"
#include "nvs.h"
#include "nvs_flash.h"
#include "pu_client.h"

static bool dotenv_equals(const char *text, size_t len, const char *key, const char *expected)
{
    const size_t key_len = strlen(key);
    const size_t expected_len = strlen(expected);
    while (len > 0) {
        const char *end = memchr(text, '\n', len);
        const size_t line_len = end ? (size_t)(end - text) : len;
        size_t value_end = line_len;
        if (value_end > 0 && text[value_end - 1] == '\r') {
            --value_end;
        }
        if (value_end > key_len && text[key_len] == '=' && memcmp(text, key, key_len) == 0) {
            const char *value = text + key_len + 1;
            size_t value_len = value_end - key_len - 1;
            if (value_len >= 2 && value[0] == '"' && value[value_len - 1] == '"') {
                ++value;
                value_len -= 2;
            }
            return value_len == expected_len && memcmp(value, expected, expected_len) == 0;
        }
        if (!end) {
            break;
        }
        text = end + 1;
        len -= line_len + 1;
    }
    return false;
}

/* Import a changed staging partition once. OTA keeps the environment in NVS. */
esp_err_t relay_provision(relay_boot_options_t *options)
{
    esp_err_t err = nvs_flash_init_partition(RELAY_NVS_PARTITION);
    if (err != ESP_OK) {
        return err;
    }
    const esp_partition_t *partition = esp_partition_find_first(
        ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_ANY, "env_raw");
    if (!partition || partition->size != RELAY_ENV_MAX_BYTES) {
        return ESP_ERR_NOT_FOUND;
    }
    uint8_t hash[32];
    err = esp_partition_get_sha256(partition, hash);
    if (err != ESP_OK) {
        return err;
    }
    nvs_handle_t storage;
    err = nvs_open_from_partition(RELAY_NVS_PARTITION, RELAY_NVS_NAMESPACE,
                                  NVS_READWRITE, &storage);
    if (err != ESP_OK) {
        return err;
    }
    char *text = NULL;
    uint8_t imported_hash[32];
    size_t hash_size = sizeof(imported_hash);
    size_t length = 0;
    bool already_imported = nvs_get_blob(storage, "staged_hash", imported_hash, &hash_size) == ESP_OK
        && hash_size == sizeof(imported_hash)
        && memcmp(hash, imported_hash, sizeof(hash)) == 0;
    if (!already_imported) {
        text = malloc(RELAY_ENV_MAX_BYTES);
        if (!text) {
            err = ESP_ERR_NO_MEM;
            goto done;
        }
        length = RELAY_ENV_MAX_BYTES;
        err = esp_partition_read(partition, 0, text, length);
        if (err != ESP_OK) {
            goto done;
        }
        while (length > 0 && (uint8_t)text[length - 1] == UINT8_MAX) {
            --length;
        }
        if (length > 0) {
            err = pu_storage_nvs_provision_env(RELAY_NVS_PARTITION, RELAY_NVS_NAMESPACE,
                                               RELAY_ENV_KEY, text, length, RELAY_ENV_MAX_BYTES);
            if (err != ESP_OK) {
                goto done;
            }
        } else {
            free(text);
            text = NULL;
        }
    }
    if (!text) {
        err = nvs_get_blob(storage, RELAY_ENV_KEY, NULL, &length);
        if (err != ESP_OK) {
            goto done;
        }
        if (length == 0 || length > RELAY_ENV_MAX_BYTES) {
            err = ESP_ERR_INVALID_SIZE;
            goto done;
        }
        text = malloc(length);
        if (!text) {
            err = ESP_ERR_NO_MEM;
            goto done;
        }
        err = nvs_get_blob(storage, RELAY_ENV_KEY, text, &length);
        if (err != ESP_OK) {
            goto done;
        }
    }
    options->allow_http = dotenv_equals(text, length, "PU_HTTP_TYPE", "http");
    options->mqtt_tls = dotenv_equals(text, length, "PU_MQTT_PORT", "8883");
    if (!already_imported) {
        err = nvs_set_blob(storage, "staged_hash", hash, sizeof(hash));
        if (err == ESP_OK) {
            err = nvs_commit(storage);
        }
    }

done:
    free(text);
    nvs_close(storage);
    return err;
}
