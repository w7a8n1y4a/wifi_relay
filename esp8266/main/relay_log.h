// SPDX-License-Identifier: AGPL-3.0-only
#pragma once

#include <stdbool.h>
#include <stdint.h>

typedef enum {
    RELAY_LOG_DEBUG,
    RELAY_LOG_INFO,
    RELAY_LOG_WARNING,
    RELAY_LOG_ERROR,
    RELAY_LOG_CRITICAL,
} relay_log_level_t;

void relay_log_configure(const char *minimum, int64_t history_limit);

/* Component names must be static strings. Producers never write to UART or MQTT. */
void relay_log(relay_log_level_t level, const char *component, const char *format, ...)
    __attribute__((format(printf, 3, 4)));

/* Called only by the network task. */
void relay_log_console(void);
bool relay_log_publish(bool replay, int (*publish)(const char *), unsigned *sent);
