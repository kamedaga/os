#define _GNU_SOURCE
#include "cli.h"
#include <arpa/inet.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

/* wg genkey と wg pubkey が出力する 32 バイトの Base64 だけを受け付ける。 */
static int decode_key(const char *text, uint8_t key[32])
{
    static const char alphabet[] =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    if (strlen(text) != 44 || text[43] != '=') {
        return -1;
    }
    unsigned word = 0;
    unsigned bits = 0;
    for (unsigned i = 0; i < 43; ++i) {
        const char *digit = strchr(alphabet, text[i]);
        if (!digit) {
            return -1;
        }
        word = (word << 6) | (unsigned)(digit - alphabet);
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            *key++ = word >> bits;
        }
    }
    return word & 3 ? -1 : 0;
}

static void private_key(const char *path)
{
    int fd = open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    if (fd < 0) {
        fail("cannot open private key");
    }
    struct stat st;
    if (fstat(fd, &st) || !S_ISREG(st.st_mode) ||
        ((st.st_mode & 07777) != 0600 && (st.st_mode & 07777) != 0400) ||
        st.st_uid != geteuid()) {
        close(fd);
        fail("expected a private key owned by the caller with mode 0600 or 0400");
    }

    char text[47] = {0};
    ssize_t length = read(fd, text, sizeof text - 1);
    close(fd);
    if (length == 45 && text[44] == '\n') {
        text[--length] = 0;
    }
    int invalid = length != 44 || decode_key(text, plan->outlet.private_key);
    explicit_bzero(text, sizeof text);
    if (invalid) {
        kobox_clear_key(&plan->outlet);
        fail("invalid WireGuard private key");
    }
}

void wireguard_peer(const char *endpoint, const char *peer, const char *secret)
{
    struct kobox_uplink *config = &plan->outlet;
    const char *colon = strchr(endpoint, ':');
    char address[INET_ADDRSTRLEN];
    if (!colon || (size_t)(colon - endpoint) >= sizeof address) {
        fail("expected an IPv4 endpoint and port");
    }
    memcpy(address, endpoint, colon - endpoint);
    address[colon - endpoint] = 0;
    config->endpoint = network_ipv4(address);
    config->port = network_port(colon + 1);
    if (decode_key(peer, config->peer_key)) {
        fail("invalid WireGuard peer key");
    }
    private_key(secret);
}

void uplink_command(int argc, char **argv)
{
    if (argc == 1 && !strcmp(argv[0], "list")) {
        plan->op = CAP_EXIT_LIST;
        return;
    }
    if (argc == 2 && !strcmp(argv[0], "destroy")) {
        plan->op = CAP_EXIT_DESTROY;
        copy_name(plan->name, argv[1]);
        return;
    }
    if (argc != 4 || strcmp(argv[0], "create") || strcmp(argv[2], "-c")) {
        fail("expected uplink create NAME -c FILE.yaml, list or destroy NAME");
    }
    plan->op = CAP_EXIT_CREATE;
    copy_name(plan->name, argv[1]);
    load_config(argv[3]);
}
