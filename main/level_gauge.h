#pragma once

#include "sdkconfig.h"
#include "water_level.h"

#define CLOSURE_PIN_1 CONFIG_CLOSURE_PIN_1
#define CLOSURE_PIN_2 CONFIG_CLOSURE_PIN_2
#define CONTACT_SAMPLE_MS 50

void init_closure_pins(void);
bool lower_contact_closed(void);
bool upper_contact_closed(void);
water_level_t sample_water_level(alarm_contacts_t mode, bool lower_closed, bool upper_closed);
bool water_level_sample_pending(void);
