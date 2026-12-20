#pragma once

#include <stdbool.h>
#include <stdint.h>

#define JOIN_RETRY_FIRST_MS 5000U
#define JOIN_RETRY_MAX_MS 300000U
#define CONTACT_RETRY_FIRST_MS 250U
#define CONTACT_RETRY_MAX_MS 5000U
#define JOIN_BLINK_WINDOW_MS 60000U

typedef struct {
    uint32_t since_ms;
    uint32_t delay_ms;
    bool pending;
} retry_timer_t;

// Keep the previous delay while an asynchronous attempt is in flight.
// Reset the timer on success. Unsigned subtraction tolerates millis() wrap.
static inline void retry_schedule(retry_timer_t *timer, uint32_t now,
                                  uint32_t first_ms, uint32_t max_ms)
{
    uint32_t delay = timer->delay_ms;
    timer->delay_ms = delay == 0 ? first_ms : (delay >= max_ms / 2 ? max_ms : delay * 2);
    timer->since_ms = now;
    timer->pending = true;
}

static inline uint32_t retry_remaining_ms(const retry_timer_t *timer, uint32_t now)
{
    if (!timer->pending) {
        return UINT32_MAX;
    }
    uint32_t elapsed = now - timer->since_ms;
    return elapsed >= timer->delay_ms ? 0 : timer->delay_ms - elapsed;
}

typedef struct {
    uint32_t since_ms;
    bool offline;
    bool expired;
} join_indicator_t;

// A failed scan must not restart the LED window during the same outage.
static inline bool join_indicator_active(join_indicator_t *indicator, bool joined, uint32_t now)
{
    if (joined) {
        *indicator = (join_indicator_t){0};
        return false;
    }
    if (!indicator->offline) {
        indicator->offline = true;
        indicator->since_ms = now;
    }
    if (now - indicator->since_ms >= JOIN_BLINK_WINDOW_MS) {
        indicator->expired = true;
    }
    return !indicator->expired;
}
