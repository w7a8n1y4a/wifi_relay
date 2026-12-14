// SPDX-License-Identifier: AGPL-3.0-only
#include <stdbool.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/time.h>

#include "driver/gpio.h"
#include "driver/pwm.h"
#include "driver/rtc.h"
#include "esp_event.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "lwip/apps/sntp.h"
#include "lwip/ip4_addr.h"
#include "mqtt_client.h"
#include "pu8266_config.h"
#include "pu8266_http.h"
#include "pu_documents.h"
#include "relay_command.h"
#include "spi_flash.h"
#include "tcpip_adapter.h"

#define IP_READY BIT0
#define BROKER_CONNECTED BIT1
#define BROKER_DISCONNECTED BIT2
#define BROKER_READY BIT3
#define BROKER_ERROR BIT4
#define OTA_COMMAND_MAX 4096
#define LOG_CAPACITY 8
#define LOG_BYTES 112
#define MIN_VALID_EPOCH UINT64_C(1577836800000)

typedef enum {
    TOPIC_RELAY,
    TOPIC_UPDATE,
    TOPIC_ENV,
    TOPIC_MAP,
    TOPIC_LOG_SYNC,
    TOPIC_RESET,
    TOPIC_LAST,
    TOPIC_STATE,
    TOPIC_LOG,
    TOPIC_COUNT,
} topic_t;

typedef struct {
    char address[170];
    int qos;
} topic_entry_t;

typedef struct {
    topic_t topic;
    size_t length;
    size_t received;
    uint8_t data[];
} message_t;

typedef struct {
    int pin;
    unsigned frequency;
    bool active_low;
    bool timers;
} relay_hardware_t;

typedef enum {
    LOG_DEBUG,
    LOG_INFO,
    LOG_WARNING,
    LOG_ERROR,
    LOG_CRITICAL,
} relay_log_level_t;

typedef struct {
    char text[LOG_BYTES];
    relay_log_level_t level;
} relay_log_t;

static const char *const log_level_names[] = {"Debug", "Info", "Warning", "Error", "Critical"};

static const char *const names[] = {
    "relay_command", "update", "env_update", "io_topics_update",
    "log_sync", "reset", "last_command", "state", "log",
};
static const char *TAG = "wifi_relay";
static EventGroupHandle_t connection_events;
static QueueHandle_t network_commands, relay_commands, subscribe_acks;
static SemaphoreHandle_t relay_lock;
static relay_config_t settings;
static relay_hardware_t relay_hardware;
static bool shutdown_relay;
static bool relay_is_off;
static char status_json[RELAY_STATUS_MAX_BYTES] = "null";
static topic_entry_t topics[TOPIC_COUNT];
static esp_mqtt_client_handle_t mqtt;
static bool subscriptions_ready;
static bool have_topics;
static message_t *fragment;
static relay_log_t logs[LOG_CAPACITY];
static unsigned log_count, log_next, log_pending;
static char *pending_dotenv;
static size_t pending_length;
static uint64_t pending_until;
static uint64_t started_at_ms;

static uint64_t monotonic_ms(void)
{
    return (uint64_t)esp_timer_get_time() / 1000;
}

static uint64_t epoch_ms(void)
{
    struct timeval now;
    if (gettimeofday(&now, NULL) != 0 || now.tv_sec <= 0) return 0;
    uint64_t millis = (uint64_t)now.tv_sec * 1000 + (uint64_t)now.tv_usec / 1000;
    return millis >= MIN_VALID_EPOCH ? millis : 0;
}

static int publish(topic_t topic, const char *payload)
{
    EventBits_t bits = xEventGroupGetBits(connection_events);
    if (!subscriptions_ready || mqtt == NULL || !topics[topic].address[0] ||
        (bits & (IP_READY | BROKER_READY | BROKER_DISCONNECTED)) !=
            (IP_READY | BROKER_READY)) return -1;
    return esp_mqtt_client_publish(mqtt, topics[topic].address, payload, 0,
                                   topics[topic].qos, false);
}

static bool logs_publish(unsigned count)
{
    if (!count) return true;
    if (!subscriptions_ready) return false;
    cJSON *batch = cJSON_CreateArray();
    if (!batch) return false;
    for (unsigned i = 0; i < count; ++i) {
        unsigned index = (log_next + LOG_CAPACITY - count + i) % LOG_CAPACITY;
        const relay_log_t *log = &logs[index];
        cJSON *entry = cJSON_CreateObject();
        if (!entry || !cJSON_AddStringToObject(entry, "level", log_level_names[log->level]) ||
            !cJSON_AddStringToObject(entry, "text", log->text)) {
            cJSON_Delete(entry);
            cJSON_Delete(batch);
            return false;
        }
        cJSON_AddItemToArray(batch, entry);
    }
    char *json = cJSON_PrintUnformatted(batch);
    bool sent = json && publish(TOPIC_LOG, json) >= 0;
    free(json);
    cJSON_Delete(batch);
    return sent;
}

static void log_push(relay_log_level_t level, const char *format, ...)
{
    const cJSON *minimum = cJSON_GetObjectItemCaseSensitive(settings.values, "PU_MIN_LOG_LEVEL");
    if (cJSON_IsString(minimum)) {
        for (unsigned i = 0; i < sizeof(log_level_names) / sizeof(*log_level_names); ++i) {
            if (strcasecmp(minimum->valuestring, log_level_names[i]) == 0 && (unsigned)level < i) {
                return;
            }
        }
    }

    relay_log_t *entry = &logs[log_next];
    va_list args;
    va_start(args, format);
    vsnprintf(entry->text, sizeof(entry->text), format, args);
    va_end(args);
    static const esp_log_level_t uart_levels[] = {
        ESP_LOG_DEBUG, ESP_LOG_INFO, ESP_LOG_WARN, ESP_LOG_ERROR, ESP_LOG_ERROR,
    };
    esp_log_write(uart_levels[level], TAG, "%s", entry->text);

    int64_t limit = LOG_CAPACITY;
    (void)pu_json_int64(cJSON_GetObjectItemCaseSensitive(settings.values, "PU_MAX_LOG_LENGTH"), &limit);
    if (limit > LOG_CAPACITY) limit = LOG_CAPACITY;
    entry->level = level;
    log_next = (log_next + 1) % LOG_CAPACITY;
    if (limit <= 0) {
        (void)logs_publish(1);
        log_count = log_pending = 0;
        return;
    }
    log_count = log_count >= (unsigned)limit ? (unsigned)limit : log_count + 1;
    if (log_pending < log_count) ++log_pending;
    if (log_pending > log_count) log_pending = log_count;
    if (logs_publish(log_pending)) log_pending = 0;
}

static void configure_output(const relay_config_t *config)
{
    xSemaphoreTake(relay_lock, portMAX_DELAY);
    relay_hardware = (relay_hardware_t){
        .pin = config->pin, .frequency = config->pwm_hz,
        .active_low = config->active_low, .timers = config->timers,
    };
    xSemaphoreGive(relay_lock);
}

static bool pwm_prepare(relay_hardware_t hardware)
{
    gpio_set_level(hardware.pin, hardware.active_low);
    if (gpio_set_direction(hardware.pin, GPIO_MODE_OUTPUT) != ESP_OK) return false;
    uint32_t period = UINT32_C(1000000) / hardware.frequency;
    uint32_t duty = hardware.active_low ? period : 0;
    uint32_t pin = (uint32_t)hardware.pin;
    return pwm_init(period, &duty, 1, &pin) == ESP_OK;
}

static bool pwm_apply(relay_hardware_t hardware, uint32_t duty)
{
    if (duty == 0 || duty == RELAY_DUTY_MAX) {
        unsigned level = (duty == RELAY_DUTY_MAX) != hardware.active_low;
        (void)pwm_stop(level);
        return gpio_set_level(hardware.pin, level) == ESP_OK;
    }
    uint32_t period = UINT32_C(1000000) / hardware.frequency;
    uint32_t high = ((uint64_t)period * duty + RELAY_DUTY_MAX / 2) / RELAY_DUTY_MAX;
    if (hardware.active_low) high = period - high;
    return pwm_set_duty(0, high) == ESP_OK && pwm_start() == ESP_OK;
}

static void relay_loop(void *unused)
{
    (void)unused;
    relay_state_t state = {0};
    relay_hardware_t active = {.pin = -1};
    bool have_pwm = false;
    uint32_t last_duty = UINT32_MAX;

    for (;;) {
        xSemaphoreTake(relay_lock, portMAX_DELAY);
        relay_hardware_t hardware = relay_hardware;
        bool stopping = shutdown_relay;
        xSemaphoreGive(relay_lock);

        if (active.pin != hardware.pin || active.active_low != hardware.active_low ||
            active.frequency != hardware.frequency) {
            if (have_pwm) {
                (void)pwm_apply(active, 0);
                (void)pwm_deinit();
            }
            active = hardware;
            have_pwm = pwm_prepare(hardware);
            state = (relay_state_t){0};
            last_duty = UINT32_MAX;
            if (!have_pwm) ESP_LOGE(TAG, "Relay PWM initialization failed; output inactive");
        }

        message_t *message = NULL;
        if (xQueueReceive(relay_commands, &message, 1) == pdTRUE) {
            if (have_pwm && !stopping &&
                !relay_receive(&state, message->data, message->length, hardware.timers,
                               monotonic_ms(), epoch_ms())) {
                ESP_LOGW(TAG, "Rejected relay command");
            }
            free(message);
        }
        relay_poll(&state, hardware.timers, monotonic_ms(), epoch_ms());
        if (stopping) state.duty = 0;
        if (have_pwm && state.duty != last_duty) {
            if (!pwm_apply(hardware, state.duty)) {
                ESP_LOGE(TAG, "Relay PWM write failed; output inactive");
                (void)pwm_apply(hardware, 0);
                state.duty = 0;
                state.action = RELAY_ACTION_NONE;
            }
            last_duty = state.duty;
        }
        char json[RELAY_STATUS_MAX_BYTES];
        if (relay_status(&state, json, sizeof(json))) {
            xSemaphoreTake(relay_lock, portMAX_DELAY);
            strcpy(status_json, json);
            relay_is_off = state.duty == 0;
            xSemaphoreGive(relay_lock);
        }
    }
}

static void restart(void)
{
    xSemaphoreTake(relay_lock, portMAX_DELAY);
    shutdown_relay = true;
    xSemaphoreGive(relay_lock);
    /* The relay task drives the output inactive before reboot. */
    uint64_t deadline = monotonic_ms() + 200;
    while (monotonic_ms() < deadline) {
        vTaskDelay(1);
        xSemaphoreTake(relay_lock, portMAX_DELAY);
        bool off = relay_is_off;
        xSemaphoreGive(relay_lock);
        if (off) break;
    }
    esp_restart();
}

static void wifi_event(void *context, esp_event_base_t base, int32_t id, void *data)
{
    (void)context;
    (void)data;
    if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        xEventGroupSetBits(connection_events, IP_READY);
    }
    if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
        xEventGroupClearBits(connection_events, IP_READY | BROKER_READY);
        xEventGroupSetBits(connection_events, BROKER_DISCONNECTED);
    }
}

static esp_err_t wifi_configure(const relay_config_t *config)
{
    wifi_config_t wifi = {0};
    memcpy(wifi.sta.ssid, config->ssid, strlen(config->ssid));
    memcpy(wifi.sta.password, config->password, strlen(config->password));
    if (*config->password) wifi.sta.threshold.authmode = WIFI_AUTH_WPA2_PSK;
    return esp_wifi_set_config(ESP_IF_WIFI_STA, &wifi);
}

static esp_err_t mqtt_event(esp_mqtt_event_handle_t event)
{
    if (event->event_id == MQTT_EVENT_CONNECTED) {
        xEventGroupSetBits(connection_events, BROKER_CONNECTED);
    } else if (event->event_id == MQTT_EVENT_DISCONNECTED) {
        xEventGroupClearBits(connection_events, BROKER_READY);
        xEventGroupSetBits(connection_events, BROKER_DISCONNECTED);
    } else if (event->event_id == MQTT_EVENT_ERROR) {
        xEventGroupSetBits(connection_events, BROKER_ERROR);
    } else if (event->event_id == MQTT_EVENT_SUBSCRIBED) {
        (void)xQueueSend(subscribe_acks, &event->msg_id, 0);
    } else if (event->event_id == MQTT_EVENT_DATA) {
        if (event->current_data_offset == 0) {
            free(fragment);
            fragment = NULL;
            if (event->topic == NULL || event->topic_len <= 0) return ESP_OK;
            EventBits_t bits = xEventGroupGetBits(connection_events);
            if ((bits & (BROKER_DISCONNECTED | IP_READY | BROKER_CONNECTED)) !=
                (IP_READY | BROKER_CONNECTED)) return ESP_OK;

            for (topic_t i = TOPIC_RELAY; i <= TOPIC_RESET; ++i) {
                size_t length = strlen(topics[i].address);
                if (length == (size_t)event->topic_len &&
                    memcmp(event->topic, topics[i].address, length) == 0) {
                    size_t max = i == TOPIC_UPDATE ? OTA_COMMAND_MAX : RELAY_COMMAND_MAX_BYTES;
                    if (event->total_data_len > 0 && (size_t)event->total_data_len <= max) {
                        fragment = malloc(sizeof(*fragment) + (size_t)event->total_data_len + 1);
                        if (fragment) {
                            fragment->topic = i;
                            fragment->length = (size_t)event->total_data_len;
                            fragment->received = 0;
                        }
                    }
                    if (!fragment) ESP_LOGW(TAG, "Could not buffer MQTT input %s", names[i]);
                    break;
                }
            }
        }
        if (fragment == NULL) return ESP_OK;
        if (event->current_data_offset < 0 || (size_t)event->current_data_offset != fragment->received ||
            event->data_len < 0 || (size_t)event->data_len > fragment->length - fragment->received ||
            (event->data_len > 0 && event->data == NULL)) {
            free(fragment);
            fragment = NULL;
            return ESP_OK;
        }
        if (event->data_len > 0) {
            memcpy(fragment->data + fragment->received, event->data, (size_t)event->data_len);
        }
        fragment->received += (size_t)event->data_len;
        if (fragment->received == fragment->length) {
            fragment->data[fragment->length] = 0;
            QueueHandle_t queue = fragment->topic == TOPIC_RELAY ? relay_commands : network_commands;
            if (xQueueSend(queue, &fragment, 0) != pdTRUE) {
                ESP_LOGW(TAG, "MQTT input queue full: %s", names[fragment->topic]);
                free(fragment);
            }
            fragment = NULL;
        }
    }
    return ESP_OK;
}

static void mqtt_stop(void)
{
    subscriptions_ready = false;
    xEventGroupClearBits(connection_events, BROKER_CONNECTED | BROKER_READY);
    if (mqtt != NULL) {
        (void)esp_mqtt_client_stop(mqtt);
        (void)esp_mqtt_client_destroy(mqtt);
        mqtt = NULL;
    }
    xEventGroupClearBits(connection_events, BROKER_CONNECTED | BROKER_DISCONNECTED |
                        BROKER_READY | BROKER_ERROR);
    xQueueReset(subscribe_acks);
    free(fragment);
    fragment = NULL;
}

static bool topics_apply(const char *yaml, size_t length)
{
    cJSON *map = pu_topics_parse(yaml, length);
    if (!map) return false;
    topic_entry_t *candidate = calloc(TOPIC_COUNT, sizeof(*candidate));
    if (!candidate) {
        cJSON_Delete(map);
        return false;
    }
    bool valid = true;
    for (topic_t i = TOPIC_RELAY; i < TOPIC_COUNT; ++i) {
        cJSON *section = cJSON_GetObjectItemCaseSensitive(map, i <= TOPIC_RESET ? "input" : "output");
        cJSON *entry = cJSON_GetObjectItemCaseSensitive(section, names[i]);
        cJSON *address = cJSON_GetObjectItemCaseSensitive(entry, "topic");
        cJSON *qos = cJSON_GetObjectItemCaseSensitive(entry, "qos");
        if (cJSON_IsString(address) && strlen(address->valuestring) < sizeof(candidate[i].address)) {
            strcpy(candidate[i].address, address->valuestring);
            candidate[i].qos = cJSON_IsNumber(qos) ? qos->valueint : 0;
        } else {
            valid = false;
            break;
        }
    }
    if (valid) {
        memcpy(topics, candidate, sizeof(topics));
        have_topics = true;
    }
    free(candidate);
    cJSON_Delete(map);
    return valid;
}

static bool topics_fetch(void)
{
    char *yaml = NULL;
    size_t length = 0;
    log_push(LOG_DEBUG, "Downloading io_topics.yml from Pepeunit");
    esp_err_t err = relay_http_get(&settings, "topics", "application/yaml",
                                   PU8266_TOPICS_LIMIT, &yaml, &length);
    bool refreshed = err == ESP_OK && topics_apply(yaml, length);
    free(yaml);
    if (refreshed) {
        log_push(LOG_INFO, "Pepeunit REST reachable; io_topics.yml loaded");
    } else if (err == ESP_OK) {
        log_push(LOG_WARNING, "Downloaded io_topics.yml is invalid");
    } else {
        log_push(LOG_WARNING, "Could not download io_topics.yml: %s", esp_err_to_name(err));
    }
    return refreshed;
}

static bool mqtt_start(void)
{
    bool secure = relay_mqtt_tls(&settings);
    log_push(LOG_DEBUG, "Starting MQTT connection (%s)", secure ? "TLS" : "TCP");
    if (secure && !relay_tls_prepare()) {
        log_push(LOG_ERROR, "MQTT TLS roots could not be loaded");
        return false;
    }

    esp_mqtt_client_config_t config = {
        .event_handle = mqtt_event,
        .host = settings.broker,
        .port = settings.broker_port,
        .username = settings.token,
        .password = "",
        .client_id = settings.uuid,
        .keepalive = settings.keepalive,
        .use_global_ca_store = secure,
        .transport = secure ? MQTT_TRANSPORT_OVER_SSL : MQTT_TRANSPORT_OVER_TCP,
        .disable_auto_reconnect = true,
        .buffer_size = 768,
        .task_stack = 4096,
    };
    mqtt = esp_mqtt_client_init(&config);
    if (mqtt == NULL || esp_mqtt_client_start(mqtt) != ESP_OK) {
        log_push(LOG_WARNING, "MQTT client could not start");
        mqtt_stop();
        return false;
    }
    return true;
}

static bool subscribe(void)
{
    int subscriptions[TOPIC_RESET + 1];
    for (topic_t i = TOPIC_RELAY; i <= TOPIC_RESET; ++i) {
        subscriptions[i] = esp_mqtt_client_subscribe(mqtt, topics[i].address, topics[i].qos);
        if (subscriptions[i] < 0) {
            log_push(LOG_WARNING, "MQTT subscribe failed: %s (QoS %d)", names[i], topics[i].qos);
            return false;
        }
    }

    unsigned pending = (1u << (TOPIC_RESET + 1)) - 1;
    uint64_t deadline = monotonic_ms() + 4000;
    while (pending && monotonic_ms() < deadline &&
           !(xEventGroupGetBits(connection_events) & BROKER_DISCONNECTED)) {
        int acknowledged;
        if (xQueueReceive(subscribe_acks, &acknowledged, pdMS_TO_TICKS(100)) == pdTRUE) {
            for (topic_t i = TOPIC_RELAY; i <= TOPIC_RESET; ++i) {
                if (subscriptions[i] == acknowledged) pending &= ~(1u << i);
            }
        }
    }
    if (pending) {
        for (topic_t i = TOPIC_RELAY; i <= TOPIC_RESET; ++i) {
            if (pending & (1u << i)) log_push(LOG_WARNING, "MQTT SUBACK missing: %s", names[i]);
        }
    }
    EventBits_t bits = xEventGroupGetBits(connection_events);
    return pending == 0 &&
           (bits & (IP_READY | BROKER_CONNECTED | BROKER_DISCONNECTED)) ==
               (IP_READY | BROKER_CONNECTED);
}

static bool add_unsigned_json(cJSON *object, const char *key, uint64_t value)
{
    /* The ESP8266 nano formatter omits the digits when cJSON prints a double. */
    char decimal[sizeof("18446744073709551615")];
    char *digits = decimal + sizeof(decimal) - 1;
    *digits = '\0';
    do {
        *--digits = (char)('0' + value % 10);
        value /= 10;
    } while (value != 0);

    cJSON *number = cJSON_CreateRaw(digits);
    if (number == NULL) return false;
    cJSON_AddItemToObject(object, key, number);
    if (cJSON_GetObjectItemCaseSensitive(object, key) == number) return true;
    cJSON_Delete(number);
    return false;
}

static bool add_ip_address(cJSON *network, const char *key, const ip4_addr_t *ip)
{
    if (ip->addr == 0) return true;
    char address[16];
    return ip4addr_ntoa_r(ip, address, sizeof(address)) != NULL &&
           cJSON_AddStringToObject(network, key, address) != NULL;
}

static bool add_network_state(cJSON *state)
{
    tcpip_adapter_ip_info_t info;
    if (!(xEventGroupGetBits(connection_events) & IP_READY) ||
        tcpip_adapter_get_ip_info(TCPIP_ADAPTER_IF_STA, &info) != ESP_OK ||
        info.ip.addr == 0) {
        return true;
    }
    cJSON *network = cJSON_AddObjectToObject(state, "network");
    return network && add_ip_address(network, "ip", &info.ip) &&
           add_ip_address(network, "netmask", &info.netmask) &&
           add_ip_address(network, "gateway", &info.gw);
}

static void report_state(void)
{
    cJSON *state = cJSON_CreateObject();
    if (state == NULL) {
        ESP_LOGW(TAG, "Could not allocate state report");
        return;
    }
    cJSON *time = cJSON_AddObjectToObject(state, "time");
    cJSON *memory = cJSON_AddObjectToObject(state, "memory");
    cJSON *cpu = cJSON_AddObjectToObject(state, "cpu");
    uint64_t now = epoch_ms();
    size_t flash_size = spi_flash_get_chip_size();
    uint32_t hz = 0;
    switch (rtc_clk_cpu_freq_get()) {
    case RTC_CPU_FREQ_80M: hz = 80000000; break;
    case RTC_CPU_FREQ_160M: hz = 160000000; break;
    }
    bool valid = time && memory && cpu &&
                 cJSON_AddStringToObject(state, "pu_tag_version", settings.tag) &&
                 add_unsigned_json(time, "uptime", monotonic_ms() - started_at_ms) &&
                 (!now || add_unsigned_json(time, "current_datetime", now)) &&
                 add_unsigned_json(memory, "ram_free", esp_get_free_heap_size()) &&
                 (!flash_size || add_unsigned_json(memory, "flash_size", flash_size)) &&
                 (!hz || add_unsigned_json(cpu, "frequency", hz)) &&
                 add_unsigned_json(cpu, "cores", 1) && add_network_state(state);
    char *payload = valid ? cJSON_PrintUnformatted(state) : NULL;
    if (payload == NULL) {
        ESP_LOGW(TAG, "Could not encode state report");
    } else if (publish(TOPIC_STATE, payload) < 0) {
        ESP_LOGW(TAG, "Could not publish state report");
    }
    free(payload);
    cJSON_Delete(state);
}

static bool settings_refresh(void)
{
    char *dotenv = NULL;
    size_t length;
    relay_config_t next = {0};
    esp_err_t err = relay_http_get(&settings, "env", "text/plain", PU8266_ENV_LIMIT,
                                   &dotenv, &length);
    if (err != ESP_OK) {
        log_push(LOG_WARNING, "Could not download Unit environment: %s", esp_err_to_name(err));
        return false;
    }
    char *retagged = relay_config_keep_tag(dotenv, settings.tag, &length);
    free(dotenv);
    if (retagged == NULL) return false;
    bool okay = relay_config_parse(retagged, length, &next) &&
                strcmp(settings.uuid, next.uuid) == 0;
    if (!okay) {
        log_push(LOG_WARNING, "Downloaded Unit environment is invalid or belongs to another Unit");
        free(retagged);
        relay_config_free(&next);
        return false;
    }
    bool wifi_changed = strcmp(settings.ssid, next.ssid) != 0 ||
                        strcmp(settings.password, next.password) != 0;
    bool identity_changed = strcmp(settings.origin, next.origin) != 0 ||
                            strcmp(settings.token, next.token) != 0;
    bool transport_changed = wifi_changed || identity_changed ||
                             strcmp(settings.broker, next.broker) != 0 ||
                             settings.broker_port != next.broker_port ||
                             settings.keepalive != next.keepalive;
    if (wifi_changed) {
        (void)esp_wifi_disconnect();
        xEventGroupClearBits(connection_events, IP_READY);
        if (wifi_configure(&next) != ESP_OK) {
            (void)wifi_configure(&settings);
            (void)esp_wifi_connect();
            free(retagged);
            relay_config_free(&next);
            return false;
        }
    }
    if (!transport_changed) {
        err = relay_config_save(retagged, length);
        if (err != ESP_OK) {
            log_push(LOG_WARNING, "Could not save Unit environment: %s", esp_err_to_name(err));
            free(retagged);
            relay_config_free(&next);
            return false;
        }
    }
    if (wifi_changed) (void)esp_wifi_connect();
    relay_config_free(&settings);
    settings = next;
    if (transport_changed) {
        char *small = realloc(retagged, length + 1);
        pending_dotenv = small ? small : retagged;
        pending_length = length;
        pending_until = monotonic_ms() + 45000;
        if (identity_changed) have_topics = false;
        log_push(LOG_INFO, "New Unit environment will be saved after MQTT reconnects");
    } else {
        free(retagged);
        configure_output(&settings);
        log_push(LOG_INFO, "Unit environment saved and applied");
    }
    return true;
}

static void restore_settings(void)
{
    mqtt_stop();
    relay_config_t previous = {0};
    if (relay_config_load(&previous) != ESP_OK) {
        ESP_LOGE(TAG, "Could not reload the last saved .env; restarting");
        restart();
        return;
    }
    (void)esp_wifi_disconnect();
    xEventGroupClearBits(connection_events, IP_READY);
    if (wifi_configure(&previous) == ESP_OK) (void)esp_wifi_connect();
    relay_config_free(&settings);
    settings = previous;
    have_topics = false;
    free(pending_dotenv);
    pending_dotenv = NULL;
    log_push(LOG_WARNING, "New connection settings failed; restored last saved .env");
}

static bool confirm_settings(void)
{
    if (pending_dotenv == NULL) return true;
    if (relay_config_save(pending_dotenv, pending_length) != ESP_OK) {
        restore_settings();
        return false;
    }
    free(pending_dotenv);
    pending_dotenv = NULL;
    configure_output(&settings);
    log_push(LOG_INFO, "Unit environment saved after confirming the new connection");
    return true;
}

static bool update(cJSON *command)
{
    const cJSON *version = cJSON_GetObjectItemCaseSensitive(command, "pu_tag_version");
    const cJSON *asset = cJSON_GetObjectItemCaseSensitive(command, "asset_url");
    const cJSON *name = cJSON_GetObjectItemCaseSensitive(command, "asset_name");
    if (!cJSON_IsString(version) || !cJSON_IsString(asset) || !cJSON_IsString(name) ||
        !*version->valuestring || !*name->valuestring || strlen(asset->valuestring) > 2048) {
        return false;
    }
    log_push(LOG_INFO, "OTA requested for the %s tag",
             strcmp(settings.tag, version->valuestring) == 0 ? "installed" : "selected");
    char *dotenv = NULL;
    size_t length;
    relay_config_t next = {0};
    esp_err_t err = relay_http_get(&settings, "env", "text/plain", PU8266_ENV_LIMIT,
                                   &dotenv, &length);
    if (err != ESP_OK) {
        log_push(LOG_WARNING, "OTA could not download the selected environment: %s", esp_err_to_name(err));
    } else if (!relay_config_parse(dotenv, length, &next) ||
               strcmp(settings.uuid, next.uuid) != 0 ||
               strcmp(next.tag, version->valuestring) != 0) {
        log_push(LOG_WARNING, "OTA environment does not match the Unit and requested tag");
        err = ESP_ERR_INVALID_RESPONSE;
    } else {
        log_push(LOG_INFO, "Downloading and verifying the OTA asset");
        err = relay_http_install(&settings, asset->valuestring, dotenv, length);
        if (err != ESP_OK) log_push(LOG_WARNING, "OTA installation failed: %s", esp_err_to_name(err));
    }
    relay_config_free(&next);
    free(dotenv);
    if (err == ESP_OK) {
        log_push(LOG_INFO, "OTA staged; rebooting into the selected firmware");
        restart();
    }
    return err == ESP_OK;
}

static void command_apply(const message_t *message)
{
    static const char *const commands[] = {
        [TOPIC_UPDATE] = "Update", [TOPIC_ENV] = "EnvUpdate", [TOPIC_MAP] = "IOTopicsUpdate",
        [TOPIC_LOG_SYNC] = "LogSync", [TOPIC_RESET] = "Reset",
    };
    const char *name = names[message->topic];
    if (!pu_text_valid((const char *)message->data, message->length)) {
        log_push(LOG_WARNING, "Invalid text on MQTT input %s", name);
        return;
    }
    cJSON *payload = cJSON_ParseWithOpts((const char *)message->data, NULL, true);
    const cJSON *command = cJSON_GetObjectItemCaseSensitive(payload, "command");
    if (!cJSON_IsObject(payload) || !cJSON_IsString(command) ||
        strcmp(command->valuestring, commands[message->topic]) != 0) {
        log_push(LOG_WARNING, "Invalid command on MQTT input %s", name);
        cJSON_Delete(payload);
        return;
    }
    log_push(LOG_INFO, "Received Pepeunit command: %s", name);
    bool success = true;
    switch (message->topic) {
    case TOPIC_UPDATE:
    case TOPIC_ENV:
        if (pending_dotenv != NULL) {
            log_push(LOG_WARNING, "Cannot run %s while verifying new connection settings", name);
            break;
        }
        /* Release MQTT transport memory before opening HTTPS on ESP8266. */
        mqtt_stop();
        success = message->topic == TOPIC_UPDATE ? update(payload) : settings_refresh();
        break;
    case TOPIC_MAP:
        log_push(LOG_INFO, "Reloading topics and subscriptions on reconnect");
        mqtt_stop();
        break;
    case TOPIC_LOG_SYNC:
        success = logs_publish(log_count);
        if (success) log_push(LOG_INFO, "Log sync sent %u stored entries", log_count);
        break;
    case TOPIC_RESET:
        restart();
        break;
    default:
        success = false;
        break;
    }
    cJSON_Delete(payload);
    if (!success) log_push(LOG_WARNING, "Pepeunit command failed: %s", name);
}

void app_main(void)
{
    started_at_ms = monotonic_ms();
    if (relay_config_load(&settings) != ESP_OK) {
        ESP_LOGE(TAG, "No valid .env configuration. Provision the pu_env partition.");
        return;
    }
    esp_log_level_set(TAG, ESP_LOG_DEBUG);
    log_push(LOG_INFO, "Pepeunit relay environment loaded");
    connection_events = xEventGroupCreate();
    network_commands = xQueueCreate(3, sizeof(message_t *));
    relay_commands = xQueueCreate(4, sizeof(message_t *));
    subscribe_acks = xQueueCreate(TOPIC_RESET + 1, sizeof(int));
    relay_lock = xSemaphoreCreateMutex();
    if (!connection_events || !network_commands || !relay_commands ||
        !subscribe_acks || !relay_lock) {
        ESP_LOGE(TAG, "Not enough memory for relay startup");
        return;
    }
    configure_output(&settings);
    if (xTaskCreate(relay_loop, "relay", 3072, NULL, 6, NULL) != pdPASS) {
        ESP_LOGE(TAG, "Could not start relay task");
        return;
    }

    tcpip_adapter_init();
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    ESP_ERROR_CHECK(esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, wifi_event, NULL));
    ESP_ERROR_CHECK(esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, wifi_event, NULL));
    wifi_init_config_t init = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&init));
    ESP_ERROR_CHECK(esp_wifi_set_storage(WIFI_STORAGE_RAM));
    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    ESP_ERROR_CHECK(wifi_configure(&settings));
    ESP_ERROR_CHECK(esp_wifi_start());

    uint64_t wifi_attempt = 0, broker_attempt = 0;
    uint64_t broker_started = 0, next_state = 0, next_output = 0;
    bool sntp_started = false, had_ip = false, waiting_for_clock = false;
    bool current_topics = false;
    for (;;) {
        uint64_t now = monotonic_ms();
        if (pending_dotenv != NULL && now >= pending_until) {
            restore_settings();
            broker_attempt = now + 1000;
        }
        EventBits_t bits = xEventGroupGetBits(connection_events);
        bool ip_ready = (bits & IP_READY) != 0;
        if (ip_ready != had_ip) {
            if (ip_ready) {
                log_push(LOG_INFO, "Wi-Fi connected; station has an IP address");
            } else {
                log_push(LOG_WARNING, "Wi-Fi connection lost; waiting to reconnect");
                wifi_attempt = now;
            }
            had_ip = ip_ready;
        }
        if (!ip_ready) {
            if (mqtt != NULL) mqtt_stop();
            if (now >= wifi_attempt) {
                esp_err_t err = esp_wifi_connect();
                if (err == ESP_OK) log_push(LOG_DEBUG, "Wi-Fi connection requested");
                else log_push(LOG_DEBUG, "Wi-Fi connect request: %s", esp_err_to_name(err));
                wifi_attempt = now + 5000;
            }
        } else {
            if (!sntp_started) {
                sntp_setoperatingmode(SNTP_OPMODE_POLL);
                sntp_setservername(0, "pool.ntp.org");
                sntp_init();
                sntp_started = true;
            }
            bool clock_required = strncmp(settings.origin, "http://", 7) != 0 ||
                                  relay_mqtt_tls(&settings);
            bool waiting = clock_required && epoch_ms() == 0;
            if (waiting != waiting_for_clock) {
                if (waiting) log_push(LOG_INFO, "Waiting for SNTP time before TLS");
                else if (epoch_ms()) log_push(LOG_INFO, "SNTP time synchronized; TLS can start");
                waiting_for_clock = waiting;
            }
            if (bits & BROKER_ERROR) {
                xEventGroupClearBits(connection_events, BROKER_ERROR);
                log_push(LOG_WARNING, "MQTT broker or transport reported an error");
            }
            if (mqtt != NULL && ((bits & BROKER_DISCONNECTED) ||
                (!subscriptions_ready && now - broker_started > 12000))) {
                log_push(LOG_WARNING, "%s; reconnecting MQTT",
                         bits & BROKER_DISCONNECTED ? "MQTT disconnected" : "MQTT connection timed out");
                mqtt_stop();
                broker_attempt = now + 3000;
            }
            if (mqtt == NULL && now >= broker_attempt && !waiting) {
                current_topics = topics_fetch();
                if (have_topics && mqtt_start()) {
                    broker_started = monotonic_ms();
                } else {
                    broker_attempt = monotonic_ms() + 3000;
                }
            }
            if (mqtt != NULL && !subscriptions_ready && (bits & BROKER_CONNECTED) &&
                !(bits & BROKER_DISCONNECTED)) {
                log_push(LOG_INFO, "MQTT broker accepted connection; subscribing to inputs");
                subscriptions_ready = subscribe() && confirm_settings();
                if (!subscriptions_ready) {
                    mqtt_stop();
                    broker_attempt = monotonic_ms() + 3000;
                } else {
                    xEventGroupSetBits(connection_events, BROKER_READY);
                    next_state = next_output = monotonic_ms();
                    log_push(LOG_INFO, "MQTT ready; received %u subscription acknowledgements%s",
                             (unsigned)(TOPIC_RESET + 1), current_topics ? "" : " using cached topics");
                }
            }

            if (subscriptions_ready && now >= next_state) {
                report_state();
                next_state = now + (uint64_t)settings.state_interval * 1000;
            }
            if (subscriptions_ready && now >= next_output) {
                char json[RELAY_STATUS_MAX_BYTES];
                xSemaphoreTake(relay_lock, portMAX_DELAY);
                strcpy(json, status_json);
                xSemaphoreGive(relay_lock);
                if (publish(TOPIC_LAST, json) < 0) {
                    log_push(LOG_WARNING, "Could not publish last_command");
                }
                next_output = now + RELAY_REPORT_INTERVAL_MS;
            }
            if (subscriptions_ready && !current_topics && now - broker_started >= 30000) {
                log_push(LOG_INFO, "Retrying the Pepeunit topic map download");
                mqtt_stop();
                broker_attempt = now + 1000;
            }
        }

        message_t *message = NULL;
        if (xQueueReceive(network_commands, &message, pdMS_TO_TICKS(100)) == pdTRUE) {
            command_apply(message);
            free(message);
        }
    }
}
