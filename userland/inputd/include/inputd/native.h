#pragma once
#include <inputd/event_ring.h>

/* OPEN の返信は通知 pipe の読取り端と共有 Memory。最後の読取り端の
 * 消滅で購読が終了するため、fork/dup 先から独立した CLOSE は不要。 */
enum { INPUT_KEYBOARD, INPUT_POINTER, INPUT_DEVICES };
struct input_open { uint32_t index; };
struct input_identity {
    uint16_t bus, vendor, product, version;
    char name[128];
    uint64_t types, keys[12], relative, properties;
};

/* VirtIO ABS_INFO の並び。ポインターは ABS_X と ABS_Y のみを公開する。 */
struct input_axis {
    int32_t minimum, maximum, fuzz, flat, resolution;
};
struct input_position {
    uint64_t axes;
    struct input_axis range[2];
    int32_t value[2];
};

struct input_stream {
    struct inputd_event_ring ring;
    struct input_identity identity;
    uint64_t pressed[12];
    int clock_id;
    struct input_position position;
};
_Static_assert(sizeof(struct input_stream) <= INPUTD_RING_BYTES, "evdev stream size");
