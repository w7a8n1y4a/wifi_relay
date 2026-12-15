// SPDX-License-Identifier: AGPL-3.0-only
#include "relay_log.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <strings.h>

#include "cJSON.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#define LOG_CAPACITY 8
#define LOG_BYTES 104

typedef struct {
    uint64_t uptime_ms;
    const char *component;
    relay_log_level_t level;
    char message[LOG_BYTES];
} log_entry_t;

static const char *const levels[] = {"Debug", "Info", "Warning", "Error", "Critical"};
static const char *const console_levels[] = {"DEBUG", "INFO", "WARNING", "ERROR", "CRITICAL"};
static relay_log_level_t minimum_level = RELAY_LOG_INFO;
static unsigned history_limit = LOG_CAPACITY;
static log_entry_t entries[LOG_CAPACITY];
static unsigned stored;
static uint32_t next_entry, next_console, next_publish;

void relay_log_configure(const char *minimum, int64_t limit)
{
    relay_log_level_t parsed = RELAY_LOG_INFO;
    if (minimum != NULL) {
        for (unsigned i = 0; i < sizeof(levels) / sizeof(*levels); ++i) {
            if (strcasecmp(minimum, levels[i]) == 0) parsed = (relay_log_level_t)i;
        }
    }
    taskENTER_CRITICAL();
    minimum_level = parsed;
    history_limit = limit <= 0 ? 0 : limit >= LOG_CAPACITY ? LOG_CAPACITY : (unsigned)limit;
    taskEXIT_CRITICAL();
}

void relay_log(relay_log_level_t level, const char *component, const char *format, ...)
{
    taskENTER_CRITICAL();
    bool enabled = level >= minimum_level;
    taskEXIT_CRITICAL();
    if (!enabled) return;

    log_entry_t entry = {
        .uptime_ms = (uint64_t)esp_timer_get_time() / 1000,
        .component = component,
        .level = level,
    };
    va_list args;
    va_start(args, format);
    vsnprintf(entry.message, sizeof(entry.message), format, args);
    va_end(args);

    taskENTER_CRITICAL();
    entries[next_entry++ % LOG_CAPACITY] = entry;
    if (stored < LOG_CAPACITY) ++stored;
    taskEXIT_CRITICAL();
}

static unsigned available(uint32_t cursor, uint32_t end, unsigned limit)
{
    uint32_t count = end - cursor;
    return count > limit ? limit : (unsigned)count;
}

static bool read_entry(uint32_t sequence, log_entry_t *entry)
{
    taskENTER_CRITICAL();
    uint32_t age = next_entry - sequence;
    bool available = age > 0 && age <= stored;
    if (available) *entry = entries[sequence % LOG_CAPACITY];
    taskEXIT_CRITICAL();
    return available;
}

void relay_log_console(void)
{
    taskENTER_CRITICAL();
    uint32_t end = next_entry;
    uint32_t start = end - available(next_console, end, stored);
    taskEXIT_CRITICAL();
    for (uint32_t cursor = start; cursor != end; ++cursor) {
        log_entry_t entry;
        if (!read_entry(cursor, &entry)) continue;
        /* newlib nano on ESP8266 has no long-long printf conversion. */
        char decimal[sizeof("18446744073709551615")];
        char *digits = decimal + sizeof(decimal) - 1;
        *digits = '\0';
        uint64_t value = entry.uptime_ms;
        do {
            *--digits = (char)('0' + value % 10);
            value /= 10;
        } while (value);
        printf("%s ms %s %s: %s\n", digits, console_levels[entry.level],
               entry.component, entry.message);
    }
    next_console = end;
}

bool relay_log_publish(bool replay, int (*publish)(const char *), unsigned *sent)
{
    if (sent != NULL) *sent = 0;
    taskENTER_CRITICAL();
    uint32_t end = next_entry;
    unsigned retained = stored < history_limit ? stored : history_limit;
    unsigned count = replay ? retained : available(next_publish, end,
        publish != NULL && history_limit == 0 ? stored : retained);
    taskEXIT_CRITICAL();
    uint32_t start = end - count;
    if (publish == NULL) {
        next_publish = start;
        return false;
    }
    if (count == 0) return true;

    cJSON *batch = cJSON_CreateArray();
    if (batch == NULL) return false;
    unsigned encoded = 0;
    for (uint32_t cursor = start; cursor != end; ++cursor) {
        log_entry_t entry;
        if (!read_entry(cursor, &entry)) continue;
        char text[LOG_BYTES + 28];
        snprintf(text, sizeof(text), "%s: %s", entry.component, entry.message);
        cJSON *object = cJSON_CreateObject();
        if (object == NULL ||
            !cJSON_AddStringToObject(object, "level", levels[entry.level]) ||
            !cJSON_AddStringToObject(object, "text", text)) {
            cJSON_Delete(object);
            cJSON_Delete(batch);
            return false;
        }
        cJSON_AddItemToArray(batch, object);
        ++encoded;
    }
    char *json = encoded ? cJSON_PrintUnformatted(batch) : NULL;
    bool ok = encoded == 0 || (json != NULL && publish(json) >= 0);
    free(json);
    cJSON_Delete(batch);
    if (ok) {
        next_publish = end;
        if (sent != NULL) *sent = encoded;
    }
    return ok;
}
