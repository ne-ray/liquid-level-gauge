#include "water_level.h"

void contact_sample(contact_filter_t *filter, bool closed, uint32_t now_ms, uint32_t debounce_ms)
{
    if (!filter->started || closed != filter->candidate) {
        filter->started = true;
        filter->candidate = closed;
        filter->since_ms = now_ms;
    }
    if (now_ms - filter->since_ms >= debounce_ms) {
        filter->closed = closed;
        filter->ready = true;
    }
}

water_level_t water_level(bool lower_closed, bool upper_closed, alarm_contacts_t mode)
{
    if (mode < ALARM_CLOSED_OPEN || mode > ALARM_OPEN_OPEN) {
        return WATER_FAULT;
    }
    bool low = lower_closed == (mode == ALARM_CLOSED_OPEN || mode == ALARM_CLOSED_CLOSED);
    bool high = upper_closed == (mode == ALARM_OPEN_CLOSED || mode == ALARM_CLOSED_CLOSED);
    if (low && high) {
        return WATER_FAULT;
    }
    if (low) {
        return WATER_LOW;
    }
    return high ? WATER_HIGH : WATER_NORMAL;
}
