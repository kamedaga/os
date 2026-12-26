/* Isolated boot test only. This source has no access to hardware. */
#include "../native/service.h"
#include <pacha/native.h>
#include <errno.h>

static unsigned steps[INPUT_DEVICES];

int input_sources(struct source sources[INPUT_DEVICES])
{
    for (unsigned i = 0; i < INPUT_DEVICES; ++i) {
        struct source *s = &sources[i];
        s->id = (struct input_identity){.bus = 6, .vendor = 0x627, .product = i + 1, .version = 1};
        if (i == INPUT_KEYBOARD) {
            strcpy(s->id.name, "PachaOS test keyboard");
            s->id.types = 3;
            s->id.keys[0] = ~UINT64_C(1);
            s->id.keys[1] = s->id.keys[2] = UINT64_MAX;
        } else {
            strcpy(s->id.name, "PachaOS test mouse");
            s->id.types = 7;
            s->id.keys[4] = 0x1f0000;
            s->id.relative = 0x103;
        }
        struct pacha_alloc timer = {{-1, 0, PACHA_R_WAIT | PACHA_R_READ | PACHA_R_CONFIG},
                                    PACHA_MONOTONIC};
        s->irq = pacha_sys_time_timer(timer);
        if (s->irq < 0) return s->irq;
        struct pacha_timer old;
        struct pacha_timer next = {.first = UINT64_C(30000000000), .period = 100000000};
        int rc = pacha_sys_time_arm(s->irq, next, &old);
        if (rc) return rc;
    }
    return 0;
}

static void click(struct source *s, unsigned code)
{
    inputd_input_event_t f[2] = {{.type = 1, .code = code, .value = 1}, {0}};
    input_frame(s, f, 2);
    f[0].value = 0;
    input_frame(s, f, 2);
}

int input_drain(struct source *s)
{
    uint64_t expirations;
    struct pacha_range buf = {(uintptr_t)&expirations, sizeof expirations};
    struct pacha_list list = {(uintptr_t)&buf, 1};
    if (pacha_sys_io_read(s->irq, list) != sizeof expirations) return -EIO;
    unsigned index = s->id.product - 1;
    unsigned step = ++steps[index];

    /* With the pointer centered in the North firstboot window, enter one
     * character, focus the confirmation field, then type three. No Enter. */
    if (index == INPUT_KEYBOARD) {
        if (step == 1 || step == 42 || step == 46 || step == 50) click(s, 30);
    } else if (step > 3 && step <= 11) {
        inputd_input_event_t f[2] = {{.type = 2, .code = 1, .value = 10}, {0}};
        input_frame(s, f, 2);
    } else if (step == 32) click(s, 272);
    if (step == 51) {
        struct pacha_timer old;
        return pacha_sys_time_arm(s->irq, (struct pacha_timer){0}, &old);
    }
    return 0;
}
