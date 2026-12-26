#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

/* 同じ IP とポートを使う別 LAN のサーバーに届いた場合も区別する。 */
static void require(int ok, const char *stage)
{
    if (!ok) {
        fprintf(stderr, "LAN check failed at %s (errno %d)\n", stage, errno);
        exit(1);
    }
}

static int listen_on(struct sockaddr_in *addr, int type)
{
    int fd = socket(AF_INET, type, 0);
    require(fd >= 0, "socket");
    require(bind(fd, (void *)addr, sizeof *addr) == 0, "bind");
    if (type == SOCK_STREAM) {
        require(!listen(fd, 4), "listen");
    }
    return fd;
}

static void serve(struct sockaddr_in *addr, char identity)
{
    struct pollfd listeners[] = {
        {listen_on(addr, SOCK_STREAM), POLLIN, 0},
        {listen_on(addr, SOCK_DGRAM), POLLIN, 0}
    };
    for (;;) {
        require(poll(listeners, 2, -1) > 0, "poll");
        if (listeners[0].revents & POLLIN) {
            int peer = accept(listeners[0].fd, NULL, NULL);
            require(peer >= 0, "accept");
            require(write(peer, &identity, 1) == 1, "TCP reply");
            close(peer);
        }
        if (listeners[1].revents & POLLIN) {
            char byte;
            int fd = listeners[1].fd;
            struct sockaddr_in peer;
            socklen_t size = sizeof peer;
            require(recvfrom(fd, &byte, 1, 0, (void *)&peer, &size) == 1, "request");
            require(sendto(fd, &identity, 1, 0, (void *)&peer, size) == 1, "UDP reply");
        }
    }
}

static void probe(struct sockaddr_in *addr, int type, char expected)
{
    int fd = socket(AF_INET, type, 0);
    require(fd >= 0, "client socket");
    require(!connect(fd, (void *)addr, sizeof *addr), "connect");
    if (type == SOCK_DGRAM) {
        require(write(fd, "?", 1) == 1, "send");
    }

    struct pollfd receiver = {fd, POLLIN, 0};
    int n = poll(&receiver, 1, expected ? 2000 : 500);
    if (expected) {
        char reply;
        require(n == 1 && read(fd, &reply, 1) == 1, "receive");
        require(reply == expected, "LAN identity");
    } else {
        require(n == 0, "unreachable peer");
    }
    close(fd);
}

int main(int argc, char **argv)
{
    struct sockaddr_in addr = {.sin_family = AF_INET, .sin_port = htons(18763)};
    require(argc == 4 && strlen(argv[3]) == 1, "arguments");
    require(inet_pton(AF_INET, argv[2], &addr.sin_addr) == 1, "address");
    if (!strcmp(argv[1], "serve")) {
        serve(&addr, argv[3][0]);
    } else if (!strcmp(argv[1], "isolated")) {
        probe(&addr, SOCK_DGRAM, 0);
        puts("LAN isolation passed");
    } else {
        require(!strcmp(argv[1], "probe"), "operation");
        alarm(6);
        probe(&addr, SOCK_DGRAM, argv[3][0]);
        probe(&addr, SOCK_STREAM, argv[3][0]);
        puts("LAN UDP and TCP passed");
    }
    return 0;
}
