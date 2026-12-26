#pragma once
#include <inputd/native.h>

struct source {
    struct input_identity id;
    int irq;
    uint64_t pressed[12];
    struct input_position position;
};

int input_sources(struct source sources[INPUT_DEVICES]);
int input_drain(struct source *);
void input_frame(struct source *, inputd_input_event_t *, unsigned, uint32_t *notify_mask);
void input_notify(uint32_t notify_mask);
void *input_map(int fd, size_t bytes);
