#pragma once

#include <stdbool.h>
#include <stdint.h>

typedef struct {
    bool candidate;
    bool closed;
    bool started;
    bool ready;
    uint32_t since_ms;
} contact_filter_t;

// Start with a zero-initialized filter for each contact.
void contact_sample(contact_filter_t *filter, bool closed, uint32_t now_ms, uint32_t debounce_ms);
bool contact_sample_pending(const contact_filter_t *filter);
