#include <stdatomic.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#include "driver/gpio.h"
#include "driver/ledc.h"
#include "esp_ota_ops.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "nvs.h"
#include "nvs_flash.h"
#include "provision.h"
#include "pu_client.h"
#include "relay_command.h"
#include "soc/soc_caps.h"

#define PWM_MODE LEDC_LOW_SPEED_MODE
#define PWM_TIMER LEDC_TIMER_0
#define PWM_CHANNEL LEDC_CHANNEL_0
#define MIN_SYNCED_EPOCH_MS UINT64_C(1577836800000)
#define RELAY_NETWORK_PROBE_MS UINT64_C(250)

static const char *TAG = "wifi_relay";

static void relay_log(pu_client_t *client, pu_log_level_t level, const char *format, ...)
    __attribute__((format(printf, 3, 4)));

static void relay_log(pu_client_t *client, pu_log_level_t level, const char *format, ...)
{
    char message[160];
    va_list args;
    va_start(args, format);
    vsnprintf(message, sizeof(message), format, args);
    va_end(args);
    if (client != NULL) {
#ifdef PU_CLIENT_HAS_COMPONENT_LOGGING
        pu_client_log_component(client, level, TAG, "%s", message);
#else
        pu_client_log(client, level, "%s: %s", TAG, message);
#endif
        return;
    }
    static const char *const levels[] = {"DEBUG", "INFO", "WARNING", "ERROR", "CRITICAL"};
    printf("%lld ms %s %s: %s\n", (long long)(esp_timer_get_time() / 1000),
           levels[level], TAG, message);
}

static const struct {
    const char *chip;
    int gpio;
} chip_pins[] = {
    {"esp32", 23}, {"esp32s2", 16}, {"esp32s3", 16}, {"esp32c2", 4},
    {"esp32c3", 4}, {"esp32c5", 4}, {"esp32c6", 18}, {"esp32c61", 4},
    {"esp32s31", 16},
};

typedef struct {
    size_t len;
    uint8_t bytes[RELAY_COMMAND_MAX_BYTES];
} queued_command_t;

typedef struct {
    char text[RELAY_STATUS_MAX_BYTES];
    bool controller_ready;
} queued_status_t;

typedef struct {
    int gpio;
    uint32_t hz;
    uint32_t pwm_levels;
    bool active_low;
    bool timers_enabled;
} relay_settings_t;

typedef struct {
    pu_client_t *client;
    QueueHandle_t commands;
    QueueHandle_t reports;
    TaskHandle_t controller_task;
    atomic_bool settings_changed;
    relay_boot_options_t boot;
} relay_app_t;

static const char *compiled_chip(void)
{
    return CONFIG_IDF_TARGET;
}

static int default_gpio(void)
{
    for (size_t i = 0; i < sizeof(chip_pins) / sizeof(chip_pins[0]); ++i) {
        if (strcmp(compiled_chip(), chip_pins[i].chip) == 0) {
            return chip_pins[i].gpio;
        }
    }
    return -1;
}

static bool get_flag(pu_client_t *client, const char *key)
{
    bool value = false;
    (void)pu_client_env_get_bool(client, key, &value);
    return value;
}

static void on_input(pu_client_t *client, const char *key, const char *topic,
                     const uint8_t *payload, size_t length, void *context)
{
    (void)topic;
    relay_app_t *app = context;
    if (!key || strcmp(key, "relay_command") != 0 || !payload || length == 0 ||
        length > RELAY_COMMAND_MAX_BYTES) {
        return;
    }
    queued_command_t message = {.len = length};
    memcpy(message.bytes, payload, length);
    if (xQueueSend(app->commands, &message, 0) != pdPASS) {
        relay_log(client, PU_LOG_WARNING, "Relay command queue full");
    } else {
        xTaskNotifyGive(app->controller_task);
    }
}

static void on_config_reloaded(pu_client_t *client, bool env, bool topics, void *context)
{
    (void)client;
    (void)topics;
    relay_app_t *app = context;
    if (env) {
        atomic_store(&app->settings_changed, true);
        xTaskNotifyGive(app->controller_task);
    }
}

static bool read_settings(pu_client_t *client, relay_settings_t *settings)
{
    int64_t pin = -1;
    esp_err_t err = pu_client_env_get_int64(client, "PIN_RELAY", &pin);
    if (err != ESP_OK && err != ESP_ERR_NOT_FOUND) {
        return false;
    }
    if (pin == -1) {
        pin = default_gpio();
    }
    if (pin < 0 || pin >= GPIO_NUM_MAX || !GPIO_IS_VALID_OUTPUT_GPIO((gpio_num_t)pin)) {
        relay_log(client, PU_LOG_ERROR, "Select a valid relay output GPIO for %s", compiled_chip());
        return false;
    }
    int64_t frequency = 10000;
    err = pu_client_env_get_int64(client, "PIN_RELAY_PWM_FREQUENCY", &frequency);
    if ((err != ESP_OK && err != ESP_ERR_NOT_FOUND) || frequency < 1 || frequency > 10000) {
        return false;
    }
    *settings = (relay_settings_t){
        .gpio = (int)pin,
        .hz = (uint32_t)frequency,
        .active_low = get_flag(client, "RELAY_ACTIVE_LOW"),
        .timers_enabled = get_flag(client, "FF_TIMER_COMMAND_ENABLE"),
    };
    return true;
}

static bool transport_mode_changed(const relay_app_t *app)
{
    char scheme[6] = "https";
    int64_t port = 1883;
    (void)pu_client_env_get_string(app->client, "PU_HTTP_TYPE", scheme, sizeof(scheme));
    (void)pu_client_env_get_int64(app->client, "PU_MQTT_PORT", &port);
    return (strcmp(scheme, "http") == 0) != app->boot.allow_http ||
           (port == 8883) != app->boot.mqtt_tls;
}

static void drive_inactive(int gpio, bool active_low)
{
    gpio_set_level(gpio, active_low);
    gpio_set_direction(gpio, GPIO_MODE_OUTPUT);
}

static void stop_output(const relay_settings_t *settings)
{
    if (settings->gpio >= 0) {
        ledc_stop(PWM_MODE, PWM_CHANNEL, settings->active_low);
        drive_inactive(settings->gpio, settings->active_low);
    }
}

static esp_err_t start_output(relay_settings_t *settings)
{
    drive_inactive(settings->gpio, settings->active_low);
    ledc_timer_config_t timer = {
        .speed_mode = PWM_MODE,
        .timer_num = PWM_TIMER,
        .freq_hz = settings->hz,
        .clk_cfg = LEDC_AUTO_CLK,
    };
    // Avoid the maximum resolution, where full-scale duty can overflow the timer.
    int bits = SOC_LEDC_TIMER_BIT_WIDTH > 16 ? 15 : SOC_LEDC_TIMER_BIT_WIDTH - 1;
    esp_err_t err = ESP_ERR_INVALID_ARG;
    for (; bits >= 8; --bits) {
        timer.duty_resolution = (ledc_timer_bit_t)bits;
        err = ledc_timer_config(&timer);
        if (err == ESP_OK) {
            break;
        }
    }
    if (err != ESP_OK) {
        return err;
    }
    settings->pwm_levels = 1u << bits;
    const ledc_channel_config_t channel = {
        .gpio_num = settings->gpio,
        .speed_mode = PWM_MODE,
        .channel = PWM_CHANNEL,
        .intr_type = LEDC_INTR_DISABLE,
        .timer_sel = PWM_TIMER,
        .duty = settings->active_low ? settings->pwm_levels : 0,
        .hpoint = 0,
    };
    return ledc_channel_config(&channel);
}

static esp_err_t set_output(const relay_settings_t *settings, uint32_t duty)
{
    uint32_t scaled = (duty * settings->pwm_levels + RELAY_DUTY_MAX / 2) / RELAY_DUTY_MAX;
    if (settings->active_low) {
        scaled = settings->pwm_levels - scaled;
    }
    return ledc_set_duty_and_update(PWM_MODE, PWM_CHANNEL, scaled, 0);
}

static void publish_status(void *context)
{
    relay_app_t *app = context;
    bool confirmed = false;
    queued_status_t status;
    for (;;) {
        if (xQueueReceive(app->reports, &status, portMAX_DELAY) != pdPASS ||
            !pu_client_is_connected(app->client)) {
            continue;
        }
        if (!confirmed && status.controller_ready) {
            esp_ota_img_states_t state;
            const esp_partition_t *running = esp_ota_get_running_partition();
            if (esp_ota_get_state_partition(running, &state) == ESP_OK &&
                state == ESP_OTA_IMG_PENDING_VERIFY) {
                esp_err_t err = esp_ota_mark_app_valid_cancel_rollback();
                if (err != ESP_OK) {
                    relay_log(app->client, PU_LOG_ERROR, "OTA confirmation failed: %s", esp_err_to_name(err));
                    continue;
                }
            }
            confirmed = true;
        }
        esp_err_t err = pu_client_publish_to_topics(app->client, "last_command", status.text);
        if (err != ESP_OK) {
            relay_log(app->client, PU_LOG_WARNING, "Could not publish last_command: %s",
                      esp_err_to_name(err));
        }
    }
}

static esp_err_t add_flash_state(pu_client_t *client, cJSON *state, void *context)
{
    (void)client;
    (void)context;
    cJSON *memory = cJSON_GetObjectItemCaseSensitive(state, "memory");
    if (!cJSON_IsObject(memory) || cJSON_HasObjectItem(memory, "flash_free")) {
        return ESP_OK;
    }

    /* The pinned SDK provides chip size only. The relay stores data in NVS. */
    nvs_stats_t stats;
    if (nvs_get_stats(RELAY_NVS_PARTITION, &stats) != ESP_OK || stats.total_entries == 0) {
        return ESP_OK;
    }
    const size_t entry_bytes = 32;
    const double free_bytes = (double)stats.available_entries * entry_bytes;
    const double total_bytes = (double)stats.total_entries * entry_bytes;
    cJSON *size = cJSON_GetObjectItemCaseSensitive(memory, "flash_size");
    if (cJSON_IsNumber(size)) {
        if (cJSON_AddNumberToObject(memory, "flash_free", free_bytes)) {
            cJSON_SetNumberValue(size, total_bytes);
        }
    } else if (cJSON_AddNumberToObject(memory, "flash_size", total_bytes)) {
        cJSON_AddNumberToObject(memory, "flash_free", free_bytes);
    }
    return ESP_OK;
}

static uint64_t wait_until(uint64_t maximum, uint64_t now, uint64_t deadline)
{
    const uint64_t remaining = deadline > now ? deadline - now : 0;
    return remaining < maximum ? remaining : maximum;
}

static void run_relay(relay_app_t *app)
{
    relay_settings_t current = {.gpio = -1};
    relay_state_t state = {0};
    queued_status_t report = {0};
    bool report_dirty = true;
    uint64_t next_report = 0;
    bool connected_before = false;
    uint32_t applied = 0;
    vTaskPrioritySet(NULL, 6);

    for (;;) {
        if (atomic_exchange(&app->settings_changed, false)) {
            if (transport_mode_changed(app)) {
                stop_output(&current);
                relay_log(app->client, PU_LOG_CRITICAL, "Transport settings changed; restarting device");
                esp_restart();
            }
            relay_settings_t next;
            bool valid = read_settings(app->client, &next);
            if (!valid || current.gpio != next.gpio || current.hz != next.hz ||
                current.active_low != next.active_low) {
                stop_output(&current);
                state.duty = 0;
                state.action = RELAY_ACTION_NONE;
                applied = 0;
                current.gpio = -1;
                if (valid) {
                    esp_err_t err = start_output(&next);
                    if (err != ESP_OK) {
                        drive_inactive(next.gpio, next.active_low);
                        relay_log(app->client, PU_LOG_ERROR, "PWM setup failed: %s", esp_err_to_name(err));
                        valid = false;
                    }
                }
                if (!valid) {
                    xQueueReset(app->commands);
                }
            } else {
                next.pwm_levels = current.pwm_levels;
            }
            if (valid) {
                current = next;
            }
            next_report = 0;
        }

        queued_command_t message;
        const bool received = xQueueReceive(app->commands, &message, 0) == pdPASS;
        uint64_t now = (uint64_t)esp_timer_get_time() / 1000;
        uint64_t epoch = 0;
        if (received || state.action == RELAY_ACTION_TIMER_PENDING) {
            const int64_t sdk_epoch = pu_client_epoch_ms(app->client);
            if (sdk_epoch >= (int64_t)MIN_SYNCED_EPOCH_MS) {
                epoch = (uint64_t)sdk_epoch;
            }
        }
        relay_poll(&state, current.timers_enabled, now, epoch);
        if (received && current.gpio >= 0) {
            if (relay_receive(&state, message.bytes, message.len, current.timers_enabled, now, epoch)) {
                report_dirty = true;
            } else {
                relay_log(app->client, PU_LOG_WARNING, "Rejected invalid or disabled relay command");
            }
        }
        if (current.gpio >= 0 && state.duty != applied) {
            esp_err_t err = set_output(&current, state.duty);
            if (err == ESP_OK) {
                applied = state.duty;
            } else {
                stop_output(&current);
                current.gpio = -1;
                state.duty = 0;
                state.action = RELAY_ACTION_NONE;
                relay_log(app->client, PU_LOG_ERROR, "PWM output disabled: %s", esp_err_to_name(err));
            }
        }

        bool connected = pu_client_is_connected(app->client);
        if (connected && (!connected_before || now >= next_report)) {
            if (report_dirty) {
                report_dirty = !relay_status(&state, report.text, sizeof(report.text));
            }
            if (!report_dirty) {
                report.controller_ready = current.gpio >= 0;
                xQueueOverwrite(app->reports, &report);
            }
            next_report = now + RELAY_REPORT_INTERVAL_MS;
        }
        connected_before = connected;

        if (received) {
            continue;
        }

        // Commands and configuration changes wake this task. Probe the SDK's
        // connection state and possible clock adjustments on the fallback timer.
        uint64_t wait = RELAY_NETWORK_PROBE_MS;
        if (connected) {
            wait = wait_until(wait, now, next_report);
        }
        if (state.action == RELAY_ACTION_DURATION || state.action == RELAY_ACTION_TIMER_ACTIVE) {
            wait = wait_until(wait, now, state.activated_ms + state.last.duration_ms);
        } else if (state.action == RELAY_ACTION_TIMER_PENDING && epoch != 0) {
            wait = wait_until(wait, epoch, state.last.start_epoch_ms);
        }
        const uint64_t elapsed = (uint64_t)esp_timer_get_time() / 1000 - now;
        if (elapsed < wait) {
            const TickType_t ticks = pdMS_TO_TICKS(wait - elapsed);
            ulTaskNotifyTake(pdTRUE, ticks > 0 ? ticks : 1);
        }
    }
}

void app_main(void)
{
    static relay_app_t app;
    esp_err_t err = nvs_flash_init();
    if (err != ESP_OK) {
        relay_log(NULL, PU_LOG_CRITICAL, "Wi-Fi NVS could not be initialized: %s", esp_err_to_name(err));
        return;
    }
    err = relay_provision(&app.boot);
    if (err != ESP_OK) {
        relay_log(NULL, PU_LOG_CRITICAL, "Provision a Pepeunit .env before connecting the relay: %s",
                  esp_err_to_name(err));
        return;
    }
    app.commands = xQueueCreate(8, sizeof(queued_command_t));
    app.reports = xQueueCreate(1, sizeof(queued_status_t));
    if (!app.commands || !app.reports) {
        relay_log(NULL, PU_LOG_CRITICAL, "Relay queues could not be created");
        if (app.commands) {
            vQueueDelete(app.commands);
        }
        if (app.reports) {
            vQueueDelete(app.reports);
        }
        return;
    }
    app.controller_task = xTaskGetCurrentTaskHandle();
    atomic_init(&app.settings_changed, true);
    pu_client_config_t config = PU_CLIENT_CONFIG_DEFAULT();
    config.nvs_partition = RELAY_NVS_PARTITION;
    config.nvs_namespace = RELAY_NVS_NAMESPACE;
    config.env_key = RELAY_ENV_KEY;
    config.env_max_bytes = RELAY_ENV_MAX_BYTES;
    config.manage_wifi = true;
    config.allow_plain_http = app.boot.allow_http;
    config.mqtt_tls = app.boot.mqtt_tls;
    config.skip_same_version = false;
    config.callbacks.on_input = on_input;
    config.callbacks.on_config_reloaded = on_config_reloaded;
    config.callbacks.add_state = add_flash_state;
    config.callbacks.context = &app;
    err = pu_client_create(&config, &app.client);
    if (err == ESP_OK) {
        err = pu_client_start(app.client);
    }
    if (err == ESP_OK && xTaskCreate(publish_status, "relay_status", 4096, &app, 3, NULL) == pdPASS) {
        run_relay(&app);
    }
    relay_log(app.client, PU_LOG_CRITICAL, "Relay startup failed: %s",
              esp_err_to_name(err == ESP_OK ? ESP_ERR_NO_MEM : err));
    if (app.client) {
        pu_client_destroy(app.client);
    }
    vQueueDelete(app.commands);
    vQueueDelete(app.reports);
}
