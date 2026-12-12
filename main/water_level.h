#pragma once

#include <stdbool.h>
#include <stdint.h>

// Zigbee attribute values. Keep in sync with Zigbee2MQTT.
typedef enum {
    WATER_LOW = 1,
    WATER_NORMAL = 2,
    WATER_HIGH = 3,
    WATER_FAULT = 4,
} water_level_t;

// Contact state that signals an alarm, lower contact first.
typedef enum {
    ALARM_CLOSED_OPEN = 1,
    ALARM_OPEN_CLOSED = 2,
    ALARM_CLOSED_CLOSED = 3,
    ALARM_OPEN_OPEN = 4,
} alarm_contacts_t;

typedef struct {
    bool candidate;
    bool closed;
    bool started;
    bool ready;
    uint32_t since_ms;
} contact_filter_t;

// Start with a zero-initialized filter for each contact.
void contact_sample(contact_filter_t *filter, bool closed, uint32_t now_ms, uint32_t debounce_ms);
water_level_t water_level(bool lower_closed, bool upper_closed, alarm_contacts_t mode);
