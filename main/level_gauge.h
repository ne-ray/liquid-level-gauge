#pragma once

#include <stdbool.h>
#include "sdkconfig.h"

#define CLOSURE_PIN_1 CONFIG_CLOSURE_PIN_1
#define CLOSURE_PIN_2 CONFIG_CLOSURE_PIN_2
#define CONTACT_SAMPLE_MS 50

typedef struct {
    bool ready;
    bool closed; // Last stable reading, valid only when ready.
} contact_state_t;

void init_closure_pins(void);
bool lower_contact_closed(void);
bool upper_contact_closed(void);
// Lower contact first. Each input becomes ready independently.
void sample_contacts(bool lower_closed, bool upper_closed, contact_state_t states[2]);
bool contacts_sample_pending(void);
