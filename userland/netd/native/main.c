#include "driver.h"
#include <stdio.h>

int main(void)
{
    int error = driver_open();
    if (!error) {
        error = lease_open();
    }
    if (!error) {
        error = network_serve();
    }
    lease_close();
    int stopped = driver_close();
    if (error || stopped) {
        fprintf(stderr, "netd: service error %d, shutdown %d\n", error, stopped);
        return 1;
    }
    return 0;
}
