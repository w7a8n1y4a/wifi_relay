#pragma once

#include <stdbool.h>

#include "esp_err.h"

#define RELAY_NVS_PARTITION "pepe_cfg"
#define RELAY_NVS_NAMESPACE "pepeunit"
#define RELAY_ENV_KEY "dotenv"
#define RELAY_ENV_MAX_BYTES 16384u

typedef struct {
    bool allow_http;
    bool mqtt_tls;
} relay_boot_options_t;

esp_err_t relay_provision(relay_boot_options_t *options);
