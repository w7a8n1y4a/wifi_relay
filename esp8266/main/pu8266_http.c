// SPDX-License-Identifier: AGPL-3.0-only
#include "pu8266_http.h"

#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "esp_http_client.h"
#include "esp_image_format.h"
#include "esp_ota_ops.h"
#include "esp_system.h"
#include "esp_tls.h"
#include "relay_log.h"

#define URL_LIMIT 2048
#define OTA_BLOCK_BYTES 1024
#define BOOTLOADER_IRAM_ADDRESS 0x40100000u

typedef struct {
    esp_image_header_t image;
    esp_image_segment_header_t segment;
} ota_image_head_t;

typedef struct {
    char *location;
} header_data_t;

bool relay_tls_prepare(void)
{
    static bool ready;
    if (ready) return true;

    extern const unsigned char roots_start[] asm("_binary_tls_roots_pem_start");
    extern const unsigned char roots_end[] asm("_binary_tls_roots_pem_end");
    esp_err_t err = esp_tls_set_global_ca_store(roots_start, roots_end - roots_start);
    if (err != ESP_OK) {
        esp_tls_free_global_ca_store();
        relay_log(RELAY_LOG_ERROR, "tls", "Could not load built-in TLS roots: %s", esp_err_to_name(err));
        return false;
    }
    ready = true;
    return true;
}

static esp_err_t header_callback(esp_http_client_event_t *event)
{
    if (event->event_id == HTTP_EVENT_ON_HEADER && event->user_data != NULL &&
        event->header_key != NULL && event->header_value != NULL &&
        strcasecmp(event->header_key, "location") == 0) {
        header_data_t *headers = event->user_data;
        free(headers->location);
        headers->location = strlen(event->header_value) <= URL_LIMIT
                               ? strdup(event->header_value) : NULL;
    }
    return ESP_OK;
}

static void http_close(esp_http_client_handle_t client)
{
    if (client != NULL) {
        esp_http_client_close(client);
        esp_http_client_cleanup(client);
    }
}

static bool same_origin(const char *url, size_t origin_length,
                        const relay_config_t *config)
{
    return origin_length == strlen(config->origin) &&
           strncasecmp(url, config->origin, origin_length) == 0;
}

static esp_http_client_handle_t open_http(const relay_config_t *config,
                                          const char *url, bool asset,
                                          const char *accept, header_data_t *headers,
                                          int *length, int *status)
{
    size_t origin_length;
    bool secure = strncmp(url, "https://", 8) == 0;
    if (!relay_origin(url, &origin_length) ||
        (!secure && strncmp(config->origin, "http://", 7) != 0) ||
        (secure && !relay_tls_prepare())) {
        return NULL;
    }
    esp_http_client_config_t request = {
        .url = url,
        .use_global_ca_store = secure,
        .timeout_ms = 5000,
        .disable_auto_redirect = true,
        .buffer_size = 768,
        .buffer_size_tx = 768,
        .event_handler = header_callback,
        .user_data = headers,
    };
    esp_http_client_handle_t client = esp_http_client_init(&request);
    if (client == NULL) return NULL;
    esp_err_t error = esp_http_client_set_header(client, "Accept", accept);
    if (error == ESP_OK && same_origin(url, origin_length, config)) {
        if (asset) {
            char token[sizeof("Bearer ") + 163];
            snprintf(token, sizeof(token), "Bearer %s", config->token);
            error = esp_http_client_set_header(client, "Authorization", token);
        } else {
            error = esp_http_client_set_header(client, "x-auth-token", config->token);
        }
    }
    if (error == ESP_OK) error = esp_http_client_open(client, 0);
    if (error != ESP_OK) {
        http_close(client);
        return NULL;
    }
    *length = esp_http_client_fetch_headers(client);
    *status = esp_http_client_get_status_code(client);
    if (*length < 0) {
        http_close(client);
        return NULL;
    }
    return client;
}

esp_err_t relay_http_get(const relay_config_t *config, const char *resource,
                         const char *accept, size_t limit, size_t prefix_bytes, char **out,
                         size_t *out_length)
{
    *out = NULL;
    *out_length = 0;
    char url[256];
    int written = snprintf(url, sizeof(url), "%s/api/v1/units/%s/%s",
                           config->origin, config->uuid, resource);
    if (written < 0 || (size_t)written >= sizeof(url)) return ESP_ERR_INVALID_SIZE;
    int length, status;
    esp_http_client_handle_t client = open_http(config, url, false, accept, NULL,
                                               &length, &status);
    if (client == NULL) return ESP_FAIL;
    if (status != 200 || (size_t)length > limit) {
        http_close(client);
        return ESP_ERR_INVALID_RESPONSE;
    }
    size_t capacity = length > 0 ? (size_t)length : limit;
    char *text = malloc(prefix_bytes + capacity + 1);
    if (text == NULL) {
        http_close(client);
        return ESP_ERR_NO_MEM;
    }
    size_t used = 0;
    int count = 0;
    do {
        count = esp_http_client_read(client, text + prefix_bytes + used, capacity + 1 - used);
        if (count <= 0) break;
        used += (size_t)count;
    } while (used <= capacity);
    bool complete = esp_http_client_is_complete_data_received(client);
    http_close(client);
    if (count < 0 || used == 0 || used > capacity ||
        (length > 0 && used != (size_t)length) || !complete) {
        free(text);
        return ESP_ERR_INVALID_RESPONSE;
    }
    text[prefix_bytes + used] = 0;
    *out_length = used;
    *out = text;
    return ESP_OK;
}

static char *redirect_url(const char *current, const char *location)
{
    size_t origin;
    if (location == NULL || *location == 0 ||
        !relay_origin(current, &origin)) return NULL;
    if (strstr(location, "://") != NULL) return strdup(location);

    size_t prefix = origin;
    if (location[0] == '/' && location[1] == '/') {
        prefix = (size_t)(strchr(current, ':') - current + 1);
    } else if (location[0] != '/') {
        prefix = strcspn(current, "?#");
        while (prefix > origin && current[prefix - 1] != '/') --prefix;
    }
    bool separator = location[0] != '/' && prefix == origin;
    size_t size = prefix + (separator ? 1 : 0) + strlen(location);
    if (size > URL_LIMIT) return NULL;
    char *result = malloc(size + 1);
    if (result != NULL) {
        snprintf(result, size + 1, "%.*s%s%s", (int)prefix, current,
                 separator ? "/" : "", location);
    }
    return result;
}

static esp_http_client_handle_t open_asset(const relay_config_t *config,
                                           const char *url, int *length,
                                           header_data_t *headers)
{
    if (strlen(url) > URL_LIMIT) return NULL;
    const char *current = url;
    char *redirected = NULL;
    bool secure_only = strncmp(url, "https://", 8) == 0;
    esp_http_client_handle_t result = NULL;
    for (int hop = 0; hop < 5 && current != NULL; ++hop) {
        bool secure = strncmp(current, "https://", 8) == 0;
        if (secure_only && !secure) break;
        secure_only = secure_only || secure;
        int status;
        esp_http_client_handle_t client = open_http(
            config, current, true, "application/octet-stream", headers, length, &status);
        if (client == NULL) break;
        if (status == 200) {
            result = client;
            break;
        }
        char *next = status >= 300 && status < 400
                         ? redirect_url(current, headers->location) : NULL;
        http_close(client);
        free(headers->location);
        headers->location = NULL;
        free(redirected);
        current = redirected = next;
    }
    free(headers->location);
    headers->location = NULL;
    free(redirected);
    return result;
}

static esp_err_t read_exact(esp_http_client_handle_t client, void *buffer, size_t length)
{
    char *cursor = buffer;
    while (length > 0) {
        int count = esp_http_client_read(client, cursor, length);
        if (count <= 0) return ESP_ERR_INVALID_RESPONSE;
        cursor += count;
        length -= (size_t)count;
    }
    return ESP_OK;
}

static esp_err_t skip_bytes(esp_http_client_handle_t client, char *block, size_t length)
{
    while (length > 0) {
        size_t chunk = length < OTA_BLOCK_BYTES ? length : OTA_BLOCK_BYTES;
        esp_err_t error = read_exact(client, block, chunk);
        if (error != ESP_OK) return error;
        length -= chunk;
    }
    return ESP_OK;
}

static esp_err_t read_app_header(esp_http_client_handle_t client, char *block,
                                 int *expected, ota_image_head_t *head)
{
    esp_err_t error = read_exact(client, head, sizeof(*head));
    if (error != ESP_OK || head->image.magic != ESP_IMAGE_HEADER_MAGIC) {
        return ESP_ERR_INVALID_RESPONSE;
    }
    // The combined image starts with the RTOS bootloader's IRAM segment.
    if (head->segment.load_addr != BOOTLOADER_IRAM_ADDRESS) return ESP_OK;

    const esp_partition_t *app = esp_partition_find_first(
        ESP_PARTITION_TYPE_APP, ESP_PARTITION_SUBTYPE_APP_OTA_0, NULL);
    if (!app || app->address < ESP_PARTITION_TABLE_OFFSET + ESP_PARTITION_TABLE_MAX_LEN ||
        (*expected > 0 && (size_t)*expected <= app->address)) {
        return ESP_ERR_INVALID_RESPONSE;
    }
    error = skip_bytes(client, block, ESP_PARTITION_TABLE_OFFSET - sizeof(*head));
    if (error != ESP_OK) return error;

    size_t cursor = ESP_PARTITION_TABLE_OFFSET;
    for (size_t index = 0; index < ESP_PARTITION_TABLE_MAX_ENTRIES; ++index) {
        esp_partition_info_t entry;
        error = read_exact(client, &entry, sizeof(entry));
        if (error != ESP_OK) return error;
        cursor += sizeof(entry);
        if (entry.magic != ESP_PARTITION_MAGIC) break;
        if (entry.type == ESP_PARTITION_TYPE_APP && entry.subtype == ESP_PARTITION_SUBTYPE_APP_OTA_0) {
            if (entry.pos.offset != app->address || entry.pos.size != app->size) {
                return ESP_ERR_INVALID_RESPONSE;
            }
            error = skip_bytes(client, block, app->address - cursor);
            if (error == ESP_OK) error = read_exact(client, head, sizeof(*head));
            if (error != ESP_OK || head->image.magic != ESP_IMAGE_HEADER_MAGIC ||
                head->segment.load_addr == BOOTLOADER_IRAM_ADDRESS) {
                return ESP_ERR_INVALID_RESPONSE;
            }
            if (*expected > 0) *expected -= app->address;
            return ESP_OK;
        }
    }
    return ESP_ERR_INVALID_RESPONSE;
}

esp_err_t relay_http_download_firmware(const relay_config_t *config, const char *url,
                                       const esp_partition_t **destination)
{
    *destination = NULL;
    const esp_partition_t *partition = esp_ota_get_next_update_partition(NULL);
    if (!partition) return ESP_ERR_NOT_FOUND;
    int expected = 0;
    header_data_t headers = {0};
    relay_log(RELAY_LOG_DEBUG, "ota", "Free heap before opening firmware HTTPS: %u bytes",
              (unsigned)esp_get_free_heap_size());
    esp_http_client_handle_t client = open_asset(config, url, &expected, &headers);
    if (!client) return ESP_FAIL;
    relay_log(RELAY_LOG_DEBUG, "ota", "Firmware headers received; free heap: %u bytes",
              (unsigned)esp_get_free_heap_size());
    char *block = malloc(OTA_BLOCK_BYTES);
    ota_image_head_t head;
    esp_err_t error = block ? read_app_header(client, block, &expected, &head) : ESP_ERR_NO_MEM;
    if (error == ESP_OK && expected > 0 && (size_t)expected > partition->size) {
        error = ESP_ERR_INVALID_SIZE;
    }

    esp_ota_handle_t update;
    if (error == ESP_OK) {
        error = esp_ota_begin(partition, expected > 0 ? (size_t)expected : OTA_SIZE_UNKNOWN,
                              &update);
    }
    if (error != ESP_OK) {
        http_close(client);
        free(block);
        return error;
    }

    error = esp_ota_write(update, &head, sizeof(head));
    size_t total = sizeof(head);
    while (error == ESP_OK) {
        int count = esp_http_client_read(client, block, OTA_BLOCK_BYTES);
        if (count < 0) {
            relay_log(RELAY_LOG_ERROR, "ota", "Firmware read failed after %u app bytes; free heap: %u bytes",
                      (unsigned)total, (unsigned)esp_get_free_heap_size());
            error = ESP_FAIL;
        } else if (count == 0) {
            break;
        } else if ((size_t)count > partition->size - total) {
            error = ESP_ERR_INVALID_SIZE;
        } else {
            error = esp_ota_write(update, block, count);
            total += count;
        }
    }
    free(block);
    if (error == ESP_OK && !esp_http_client_is_complete_data_received(client)) {
        error = ESP_ERR_INVALID_RESPONSE;
    }
    http_close(client);
    free(headers.location);
    esp_err_t ended = esp_ota_end(update);
    if (error == ESP_OK && (total == 0 || (expected > 0 && total != (size_t)expected))) {
        error = ESP_ERR_INVALID_RESPONSE;
    }
    if (error == ESP_OK) error = ended;
    if (error == ESP_OK) *destination = partition;
    return error;
}
