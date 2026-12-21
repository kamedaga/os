#include <pacha/native.h>

int main(void)
{
    pacha_sys_wait_sleep((struct pacha_value){PACHA_FOREVER});
    return 1;
}
