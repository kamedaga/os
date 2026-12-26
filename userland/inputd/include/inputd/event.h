#pragma once
#include <stdint.h>

typedef struct inputd_input_event {
    int64_t seconds;
    int64_t microseconds;
    uint16_t type;
    uint16_t code;
    int32_t value;
} inputd_input_event_t;

_Static_assert(sizeof(inputd_input_event_t) == 24, "inputd input_event size");
