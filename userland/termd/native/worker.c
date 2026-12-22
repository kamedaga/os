/* SPDX-License-Identifier: MIT */
#include "host.h"
#include "boot.h"
#include "boot/pty_service.h"

extern const unsigned char term_core[], term_core_end[];
int term_serve(int (*request)(struct kobox_pty *, int, struct term_request *));

static void serve(const struct kobox_linux_task_report *report, void *context)
{
    (void)report;
    (void)context;
    void *symbol = ph_image_lookup(&ph_core, "kobox_linux_pty_request");
    PH_CHECK(symbol);
    PH_OK(term_serve(symbol));
}

void ph_main(void)
{
    ph_core.ram_size = 128u << 20;
    ph_boot_run(term_core, term_core_end - term_core, NULL, serve, NULL);
}
