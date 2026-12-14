#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define RELAY_COMMAND_MAX_BYTES 256u
#define RELAY_STATUS_MAX_BYTES 160u
#define RELAY_DUTY_MAX 65536u
#define RELAY_REPORT_INTERVAL_MS UINT64_C(5000)

typedef enum {
    RELAY_COMMAND_NONE,
    RELAY_COMMAND_SET,
    RELAY_COMMAND_DURATION,
    RELAY_COMMAND_TIMER,
} relay_command_type_t;

typedef enum {
    RELAY_ACTION_NONE,
    RELAY_ACTION_DURATION,
    RELAY_ACTION_TIMER_PENDING,
    RELAY_ACTION_TIMER_ACTIVE,
} relay_action_t;

typedef struct {
    relay_command_type_t type;
    uint32_t duty;
    uint32_t duration_ms;
    uint64_t start_epoch_ms;
    uint64_t received_epoch_ms;
} relay_command_t;

/* Zero initialization starts with the output de-energized and no last command. */
typedef struct {
    uint32_t duty;
    relay_action_t action;
    uint64_t activated_ms;
    relay_command_t last;
} relay_state_t;

/* epoch_ms is zero until the wall clock is synchronized. The caller serializes access. */
bool relay_receive(relay_state_t *state, const uint8_t *payload, size_t length,
                   bool timers_enabled, uint64_t monotonic_ms, uint64_t epoch_ms);

/* Supply an increasing monotonic clock, extending narrower tick counters before use. */
void relay_poll(relay_state_t *state, bool timers_enabled, uint64_t monotonic_ms,
                uint64_t epoch_ms);

/* Writes the last accepted command or JSON null. */
bool relay_status(const relay_state_t *state, char *out, size_t capacity);
