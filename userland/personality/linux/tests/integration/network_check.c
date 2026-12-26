#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <linux/genetlink.h>
#include <linux/rtnetlink.h>
#include <net/if.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

static void check(bool ok, const char *operation)
{
    if (!ok) {
        perror(operation);
        exit(1);
    }
}

/* lo だけの環境では、物理インターフェースと外部経路の両方がないことを確認する。 */
static void interfaces(bool isolated)
{
    int fd = socket(AF_NETLINK, SOCK_RAW, NETLINK_ROUTE);
    check(fd >= 0, "NETLINK_ROUTE");
    struct {
        struct nlmsghdr header;
        struct ifinfomsg info;
    } query = {
        .header = {
            .nlmsg_len = sizeof query,
            .nlmsg_type = RTM_GETLINK,
            .nlmsg_flags = NLM_F_REQUEST | NLM_F_DUMP,
        },
    };
    check(send(fd, &query, sizeof query, 0) == sizeof query, "RTM_GETLINK");

    bool loopback = false;
    bool ethernet = false;
    bool done = false;
    while (!done) {
        unsigned char buffer[16384] __attribute__((aligned(8)));
        int left = recv(fd, buffer, sizeof buffer, 0);
        check(left > 0, "receive link list");
        struct nlmsghdr *h = (void *)buffer;
        for (; NLMSG_OK(h, left); h = NLMSG_NEXT(h, left)) {
            if (h->nlmsg_type == NLMSG_DONE) {
                done = true;
                break;
            }
            check(h->nlmsg_type == RTM_NEWLINK, "link response");
            struct ifinfomsg *info = NLMSG_DATA(h);
            if (info->ifi_flags & IFF_LOOPBACK) {
                loopback = info->ifi_flags & IFF_UP;
            }
            if (info->ifi_flags & IFF_BROADCAST) {
                ethernet = true;
            }
        }
    }
    check(loopback && ethernet != isolated, "link visibility");
    close(fd);

    fd = socket(AF_INET, SOCK_DGRAM, 0);
    check(fd >= 0, "IPv4 socket");
    struct ifreq req = {.ifr_name = "lo"};
    check(ioctl(fd, SIOCGIFINDEX, &req) == 0 && req.ifr_ifindex > 0, "SIOCGIFINDEX");
    check(ioctl(fd, SIOCGIFFLAGS, &req) == 0, "SIOCGIFFLAGS");
    check(ioctl(fd, SIOCSIFFLAGS, &req) < 0 && errno == EPERM, "CAP_NET_ADMIN");
    struct sockaddr_in remote = {.sin_family = AF_INET, .sin_port = htons(53)};
    inet_pton(AF_INET, "10.0.2.3", &remote.sin_addr);
    int result = connect(fd, (void *)&remote, sizeof remote);
    check(isolated ? result < 0 && errno == ENETUNREACH : result == 0, "default route");

    uint64_t cookie = 0;
    socklen_t bytes = sizeof cookie;
    check(getsockopt(fd, SOL_SOCKET, SO_NETNS_COOKIE, &cookie, &bytes) == 0, "namespace");
    printf("network namespace %llu\n", (unsigned long long)cookie);
    close(fd);
}

static void generic_netlink(void)
{
    int fd = socket(AF_NETLINK, SOCK_RAW, NETLINK_GENERIC);
    check(fd >= 0, "NETLINK_GENERIC");
    struct {
        struct nlmsghdr header;
        struct genlmsghdr family;
        struct nlattr attr;
        char name[8];
    } query = {
        .header = {
            .nlmsg_len = sizeof query,
            .nlmsg_type = GENL_ID_CTRL,
            .nlmsg_flags = NLM_F_REQUEST,
        },
        .family.cmd = CTRL_CMD_GETFAMILY,
        .attr = {.nla_type = CTRL_ATTR_FAMILY_NAME, .nla_len = NLA_HDRLEN + 7},
        .name = "nlctrl",
    };
    check(send(fd, &query, sizeof query, 0) == sizeof query, "CTRL_CMD_GETFAMILY");
    unsigned char buffer[4096] __attribute__((aligned(8)));
    struct nlmsghdr *reply = (void *)buffer;
    check(recv(fd, buffer, sizeof buffer, 0) > 0, "receive family");
    check(reply->nlmsg_type == GENL_ID_CTRL, "generic family");
    close(fd);
}

static void loopback(int family, int type)
{
    struct sockaddr_in v4 = {.sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
    struct sockaddr_in6 v6 = {.sin6_family = AF_INET6, .sin6_addr = IN6ADDR_LOOPBACK_INIT};
    void *address = family == AF_INET ? (void *)&v4 : (void *)&v6;
    socklen_t length = family == AF_INET ? sizeof v4 : sizeof v6;

    int server = socket(family, type | SOCK_NONBLOCK, 0);
    int client = socket(family, type, 0);
    check(server >= 0 && client >= 0, "loopback sockets");
    check(bind(server, address, length) == 0, "bind");
    check(getsockname(server, address, &length) == 0, "getsockname");
    if (type == SOCK_STREAM) {
        check(listen(server, 1) == 0, "listen");
    }
    check(connect(client, address, length) == 0, "connect");
    int peer = server;
    if (type == SOCK_STREAM) {
        peer = accept4(server, NULL, NULL, SOCK_NONBLOCK);
        check(peer >= 0, "accept");
    }

    int queue = epoll_create1(0);
    struct epoll_event event = {.events = EPOLLIN, .data.fd = peer};
    check(epoll_ctl(queue, EPOLL_CTL_ADD, peer, &event) == 0, "epoll_ctl");
    char data[4];
    check(recv(peer, data, sizeof data, 0) < 0 && errno == EAGAIN, "empty receive");

    /* 親の待機が始まってから、子が継承したソケットに書き込む。 */
    pid_t pid = fork();
    check(pid >= 0, "fork");
    if (!pid) {
        usleep(50000);
        _exit(write(client, "ping", 4) == 4 ? 0 : 1);
    }
    close(client);
    check(epoll_wait(queue, &event, 1, 3000) == 1, "epoll_wait");
    check(event.data.fd == peer && (event.events & EPOLLIN), "readable");
    check(read(peer, data, sizeof data) == 4 && !memcmp(data, "ping", 4), "payload");
    int status;
    check(waitpid(pid, &status, 0) == pid && status == 0, "writer");
    close(queue);
    if (peer != server) {
        close(peer);
    }
    close(server);
}

int main(int argc, char **argv)
{
    if (argc != 2) {
        return 2;
    }
    if (!strcmp(argv[1], "none")) {
        check(socket(AF_INET, SOCK_STREAM, 0) < 0 && errno == EAFNOSUPPORT, "no grant");
        puts("network disabled passed");
        return 0;
    }
    if (!strcmp(argv[1], "denied")) {
        check(socket(AF_INET, SOCK_STREAM, 0) < 0 && errno == EACCES, "SELinux denial");
        puts("network SELinux denial passed");
        return 0;
    }
    check(socket(AF_PACKET, SOCK_RAW, 0) < 0 && errno == EPERM, "CAP_NET_RAW");
    interfaces(!strcmp(argv[1], "isolated"));
    generic_netlink();
    loopback(AF_INET, SOCK_DGRAM);
    loopback(AF_INET6, SOCK_DGRAM);
    loopback(AF_INET, SOCK_STREAM);
    loopback(AF_INET6, SOCK_STREAM);
    puts("network socket checks passed");
    return 0;
}
