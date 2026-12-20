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

bool contact_sample_pending(const contact_filter_t *filter)
{
    return !filter->ready || filter->candidate != filter->closed;
}
