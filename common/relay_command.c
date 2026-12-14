#include "relay_command.h"

#include <inttypes.h>
#include <stdio.h>
#include <string.h>

#include "cJSON.h"

#define RELAY_DURATION_MAX_MS UINT64_C(86400000)
#define RELAY_EPOCH_MAX_MS UINT64_C(9007199254740991)

static bool read_uint(const cJSON *object, const char *key, uint64_t maximum,
                      uint64_t *value)
{
    const cJSON *field = cJSON_GetObjectItemCaseSensitive(object, key);
    if (!cJSON_IsNumber(field)) {
        return false;
    }

    const double number = field->valuedouble;
    if (!(number >= 0 && number <= (double)maximum)) {
        return false;
    }

    const uint64_t integer = (uint64_t)number;
    if ((double)integer != number) {
        return false;
    }
    *value = integer;
    return true;
}

static bool parse_command(const cJSON *object, relay_command_t *command)
{
    if (!cJSON_IsObject(object)) {
        return false;
    }

    const cJSON *type = cJSON_GetObjectItemCaseSensitive(object, "command_type");
    uint64_t duty;
    if (!cJSON_IsString(type) || !read_uint(object, "target_duty", RELAY_DUTY_MAX, &duty)) {
        return false;
    }
    command->duty = (uint32_t)duty;

    if (strcmp(type->valuestring, "set") == 0) {
        command->type = RELAY_COMMAND_SET;
    } else if (strcmp(type->valuestring, "duration") == 0) {
        command->type = RELAY_COMMAND_DURATION;
    } else if (strcmp(type->valuestring, "timer") == 0) {
        command->type = RELAY_COMMAND_TIMER;
    } else {
        return false;
    }

    const char *const keys[] = {"command_type", "target_duty", "duration", "time_run"};
    unsigned seen = 0;
    const cJSON *field;
    cJSON_ArrayForEach(field, object) {
        size_t index = 0;
        while (index < sizeof(keys) / sizeof(keys[0]) && strcmp(field->string, keys[index]) != 0) {
            ++index;
        }
        unsigned bit = 1u << index;
        if (index == sizeof(keys) / sizeof(keys[0]) || (seen & bit) != 0) {
            return false;
        }
        seen |= bit;
    }
    uint64_t duration = 0;
    if (((seen & (1u << 2)) != 0 || command->type != RELAY_COMMAND_SET) &&
        !read_uint(object, "duration", RELAY_DURATION_MAX_MS, &duration)) {
        return false;
    }
    uint64_t start_epoch = 0;
    if (((seen & (1u << 3)) != 0 || command->type == RELAY_COMMAND_TIMER) &&
        !read_uint(object, "time_run", RELAY_EPOCH_MAX_MS, &start_epoch)) {
        return false;
    }
    command->duration_ms = (uint32_t)duration;
    command->start_epoch_ms = start_epoch;
    return true;
}

static void deactivate(relay_state_t *state)
{
    state->duty = 0;
    state->action = RELAY_ACTION_NONE;
}

static void activate_for_duration(relay_state_t *state, relay_action_t action,
                                  uint64_t monotonic_ms)
{
    if (state->last.duration_ms == 0) {
        deactivate(state);
        return;
    }
    state->duty = state->last.duty;
    state->action = action;
    state->activated_ms = monotonic_ms;
}

bool relay_receive(relay_state_t *state, const uint8_t *payload, size_t length,
                   bool timers_enabled, uint64_t monotonic_ms, uint64_t epoch_ms)
{
    if (payload == NULL || length == 0 || length > RELAY_COMMAND_MAX_BYTES ||
        memchr(payload, '\0', length) != NULL) {
        return false;
    }

    char document[RELAY_COMMAND_MAX_BYTES + 1];
    memcpy(document, payload, length);
    document[length] = '\0';
    /* Reject nested input before cJSON can use the relay task's stack recursively. */
    const char *opening = strpbrk(document, "{[");
    if (opening == NULL || *opening != '{' || strpbrk(opening + 1, "{[") != NULL) {
        return false;
    }
    /* cJSON stores decoded strings as C strings. Embedded NUL would hide a suffix. */
    if (strstr(document, "\\u0000") != NULL) {
        return false;
    }

    cJSON *object = cJSON_ParseWithOpts(document, NULL, true);
    relay_command_t command = {0};
    const bool valid = parse_command(object, &command);
    cJSON_Delete(object);
    if (!valid || (command.type == RELAY_COMMAND_TIMER && !timers_enabled)) {
        return false;
    }

    command.received_epoch_ms = epoch_ms <= RELAY_EPOCH_MAX_MS ? epoch_ms : 0;
    state->last = command;
    switch (command.type) {
    case RELAY_COMMAND_SET:
        state->duty = command.duty;
        state->action = RELAY_ACTION_NONE;
        break;
    case RELAY_COMMAND_DURATION:
        activate_for_duration(state, RELAY_ACTION_DURATION, monotonic_ms);
        break;
    case RELAY_COMMAND_TIMER:
        state->duty = 0;
        state->action = RELAY_ACTION_TIMER_PENDING;
        relay_poll(state, timers_enabled, monotonic_ms, epoch_ms);
        break;
    case RELAY_COMMAND_NONE:
        return false;
    }
    return true;
}

void relay_poll(relay_state_t *state, bool timers_enabled, uint64_t monotonic_ms,
                uint64_t epoch_ms)
{
    switch (state->action) {
    case RELAY_ACTION_TIMER_PENDING:
        if (!timers_enabled) {
            deactivate(state);
        } else if (epoch_ms != 0 && epoch_ms >= state->last.start_epoch_ms) {
            activate_for_duration(state, RELAY_ACTION_TIMER_ACTIVE, monotonic_ms);
        }
        break;
    case RELAY_ACTION_TIMER_ACTIVE:
        if (!timers_enabled || monotonic_ms - state->activated_ms >= state->last.duration_ms) {
            deactivate(state);
        }
        break;
    case RELAY_ACTION_DURATION:
        if (monotonic_ms - state->activated_ms >= state->last.duration_ms) {
            deactivate(state);
        }
        break;
    case RELAY_ACTION_NONE:
        break;
    }
}

static bool append_number(char *out, size_t capacity, size_t *used,
                          const char *field, uint64_t value)
{
    /* ESP8266 newlib nano does not implement the ll printf length modifier. */
    char decimal[sizeof("18446744073709551615")];
    char *digits = decimal + sizeof(decimal) - 1;
    *digits = '\0';
    do {
        *--digits = (char)('0' + value % 10);
        value /= 10;
    } while (value != 0);

    const int length = snprintf(out + *used, capacity - *used,
                                ",\"%s\":%s", field, digits);
    if (length < 0 || (size_t)length >= capacity - *used) {
        return false;
    }
    *used += (size_t)length;
    return true;
}

bool relay_status(const relay_state_t *state, char *out, size_t capacity)
{
    if (capacity == 0) {
        return false;
    }
    out[0] = '\0';
    if (state->last.type == RELAY_COMMAND_NONE) {
        if (capacity < sizeof("null")) {
            return false;
        }
        memcpy(out, "null", sizeof("null"));
        return true;
    }

    const relay_command_t *last = &state->last;
    const char *type = last->type == RELAY_COMMAND_SET ? "set" :
                       last->type == RELAY_COMMAND_DURATION ? "duration" : "timer";
    const int length = snprintf(out, capacity,
                                "{\"command_type\":\"%s\",\"target_duty\":%" PRIu32,
                                type, last->duty);
    if (length < 0 || (size_t)length >= capacity) {
        out[0] = '\0';
        return false;
    }

    size_t used = (size_t)length;
    if ((last->type != RELAY_COMMAND_SET &&
         !append_number(out, capacity, &used, "duration", last->duration_ms)) ||
        (last->type == RELAY_COMMAND_TIMER &&
         !append_number(out, capacity, &used, "time_run", last->start_epoch_ms)) ||
        (last->received_epoch_ms != 0 &&
         !append_number(out, capacity, &used, "time", last->received_epoch_ms)) ||
        capacity - used < 2) {
        out[0] = '\0';
        return false;
    }

    out[used++] = '}';
    out[used] = '\0';
    return true;
}
