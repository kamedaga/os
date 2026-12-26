/* SPDX-License-Identifier: MIT */
#include "../../personality/linux/tests/integration/shell.h"

int main(void)
{
    struct shell app = start("gears");
    await(app, SESSION_RUNNING);
    CHECK(!capsule_ready());
    pacha_sys_wait_sleep((struct pacha_value){PACHA_FOREVER});
    return 0;
}
