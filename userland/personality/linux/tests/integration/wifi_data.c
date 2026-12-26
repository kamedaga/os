#include <arpa/inet.h>
#include <net/if.h>
#include <netpacket/packet.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

/* 宛先がローカル IP だと lo を通るので、実験用 EtherType で無線経路を確認する。 */
enum { TEST_PROTOCOL = 0x88b5 };

static int radio(const char *name, struct sockaddr_ll *address)
{
    int fd = socket(AF_PACKET, SOCK_DGRAM, htons(TEST_PROTOCOL));
    if (fd < 0) {
        perror("packet socket");
        exit(1);
    }
    struct ifreq req = {0};
    snprintf(req.ifr_name, sizeof req.ifr_name, "%s", name);
    if (ioctl(fd, SIOCGIFHWADDR, &req)) {
        perror("radio address");
        exit(1);
    }
    address->sll_family = AF_PACKET;
    address->sll_protocol = htons(TEST_PROTOCOL);
    address->sll_ifindex = if_nametoindex(name);
    address->sll_halen = 6;
    memcpy(address->sll_addr, req.ifr_hwaddr.sa_data, 6);
    if (!address->sll_ifindex || bind(fd, (void *)address, sizeof *address)) {
        perror("bind radio");
        exit(1);
    }
    return fd;
}

int main(void)
{
    struct sockaddr_ll station = {0};
    struct sockaddr_ll ap = {0};
    int rx = radio("wlan1", &ap);
    int tx = radio("wlan0", &station);
    struct sockaddr_ll destination = ap;
    destination.sll_ifindex = station.sll_ifindex;

    const char payload[] = "pacha virtual radio data";
    if (sendto(tx, payload, sizeof payload, 0, (void *)&destination,
               sizeof destination) != sizeof payload) {
        perror("Wi-Fi send");
        return 1;
    }

    struct pollfd wait = {.fd = rx, .events = POLLIN};
    char bytes[128];
    struct sockaddr_ll source;
    socklen_t size = sizeof source;
    if (poll(&wait, 1, 3000) != 1 ||
        recvfrom(rx, bytes, sizeof bytes, 0, (void *)&source, &size) < (ssize_t)sizeof payload ||
        source.sll_ifindex != ap.sll_ifindex || source.sll_pkttype != PACKET_HOST ||
        memcmp(source.sll_addr, station.sll_addr, 6) || memcmp(payload, bytes, sizeof payload)) {
        fputs("Wi-Fi receive failed\n", stderr);
        return 1;
    }
    close(tx);
    close(rx);
    puts("Wi-Fi data passed");
    return 0;
}
