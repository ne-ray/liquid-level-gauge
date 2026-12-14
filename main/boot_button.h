#pragma once

#include <stdbool.h>
#include <stdint.h>

#define BOOT_DEBOUNCE_MS 40U
#define BOOT_LONG_PRESS_MS 5000U

typedef enum {
    BOOT_NO_ACTION,
    BOOT_REPORT,
    BOOT_RESET_ZIGBEE,
} boot_action_t;

typedef struct {
    bool raw_pressed;
    bool pressed;
    uint32_t raw_since_ms;
    uint32_t pressed_since_ms;
} boot_button_t;

// Both edges are debounced. Emit exactly one action on release. In particular,
// never reboot while GPIO9 is low: it is also the ESP32-C6 boot strap.
static inline boot_action_t boot_button_sample(boot_button_t *button, bool raw, uint32_t now_ms)
{
    if (raw != button->raw_pressed) {
        button->raw_pressed = raw;
        button->raw_since_ms = now_ms;
    }
    if (raw == button->pressed || now_ms - button->raw_since_ms < BOOT_DEBOUNCE_MS) {
        return BOOT_NO_ACTION;
    }
    button->pressed = raw;
    if (raw) {
        button->pressed_since_ms = button->raw_since_ms;
        return BOOT_NO_ACTION;
    }
    uint32_t duration = button->raw_since_ms - button->pressed_since_ms;
    return duration >= BOOT_LONG_PRESS_MS ? BOOT_RESET_ZIGBEE : BOOT_REPORT;
}

static inline bool boot_button_reset_armed(const boot_button_t *button, uint32_t now_ms)
{
    return button->pressed && button->raw_pressed &&
           now_ms - button->pressed_since_ms >= BOOT_LONG_PRESS_MS;
}
