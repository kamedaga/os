#include <netinet/in.h>
#include <poll.h>
#include <stdint.h>
#include <sys/socket.h>
#include <unistd.h>

int main(void)
{
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return 1;
    struct sockaddr_in server = {
        .sin_family = AF_INET,
        .sin_port = htons(6000),
        .sin_addr = {.s_addr = htonl(INADDR_LOOPBACK)},
    };
    if (connect(fd, (const struct sockaddr *)&server, sizeof(server))) return 2;

    static const uint8_t setup[12] = {'l', 0, 11};
    if (write(fd, setup, sizeof(setup)) != sizeof(setup)) return 3;
    struct pollfd ready = {.fd = fd, .events = POLLIN};
    uint8_t result;
    if (poll(&ready, 1, 4000) != 1 || !(ready.revents & POLLIN) ||
        read(fd, &result, 1) != 1 || result != 1)
        return 4;
    if (close(fd)) return 5;
    static const char passed[] = "X11 setup over Win7 loopback passed\n";
    return write(1, passed, sizeof(passed) - 1) == sizeof(passed) - 1 ? 0 : 6;
}
