#include "../include/client.h"
#include <pacha/capsule.h>

int main(void)
{
    struct session_request request = {.operation = SESSION_CREATE, .profile = "beta"};
    struct session_response response;
    if (session_call(5, &request, PACHA_FOREVER, &response) || response.status) return 1;
    if (capsule_ready()) return 2;
    pacha_sys_wait_sleep((struct pacha_value){PACHA_FOREVER});
    return 3;
}
