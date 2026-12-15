#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "cJSON.h"
#include "esp_err.h"

#define PU8266_ENV_LIMIT 8192

typedef struct {
    char *strings;
    const char *ssid;
    const char *password;
    const char *token;
    const char *tag;
    const char *broker;
    char origin[160];
    char uuid[37];
    char log_minimum[sizeof("Critical")];
    int64_t log_limit;
    int broker_port;
    int keepalive;
    int state_interval;
    int pin;
    unsigned pwm_hz;
    bool active_low;
    bool timers;
} relay_config_t;

static inline bool relay_mqtt_tls(const relay_config_t *config)
{
    return config->broker_port == 8883;
}

bool relay_config_parse(const char *text, size_t length, relay_config_t *result);
void relay_config_free(relay_config_t *config);
esp_err_t relay_config_load(relay_config_t *config);
esp_err_t relay_config_save(const char *text, size_t length);
/* blob reserves sizeof(uint32_t) bytes before the length bytes of dotenv. */
esp_err_t relay_config_stage(char *blob, size_t length, uint32_t app_address);
char *relay_config_keep_tag(const char *text, const char *tag, size_t *length);
bool relay_origin(const char *url, size_t *length);
