#define _GNU_SOURCE
#include "cli.h"
#include <arpa/inet.h>

uint32_t network_ipv4(const char *text)
{
    struct in_addr ip;
    if (inet_pton(AF_INET, text, &ip) != 1 || !ip.s_addr || ip.s_addr == UINT32_MAX) {
        fail("invalid IPv4 address");
    }
    return ip.s_addr;
}

static void parse_cidr(const char *text, uint32_t *ip, uint32_t *mask, int route)
{
    char address[INET_ADDRSTRLEN];
    const char *slash = strchr(text, '/');
    if (!slash || slash == text || (size_t)(slash - text) >= sizeof address) {
        fail("expected IPv4 address and prefix length");
    }

    size_t length = slash - text;
    memcpy(address, text, length);
    address[length] = 0;
    const char *bits = slash + 1;
    if (!*bits || strlen(bits) > 2 || bits[strspn(bits, "0123456789")]) {
        fail("invalid IPv4 prefix");
    }
    unsigned prefix = strtoul(bits, NULL, 10);
    if (route) {
        if (!prefix || prefix > 32) {
            fail("expected a route prefix between 1 and 32");
        }
    } else if (prefix < 8 || prefix > 30) {
        fail("expected a LAN prefix between 8 and 30");
    }
    *ip = route && !strcmp(address, "0.0.0.0") ? 0 : network_ipv4(address);
    *mask = htonl(UINT32_MAX << (32 - prefix));
}

uint16_t network_port(const char *text)
{
    if (!text || !*text || strlen(text) > 5 || text[strspn(text, "0123456789")]) {
        fail("expected a port number");
    }
    unsigned number = strtoul(text, NULL, 10);
    if (!number || number > UINT16_MAX) {
        fail("port out of range");
    }
    return htons(number);
}

static void destination(struct kobox_ip_rule *rule, const char *text)
{
    if (!strcmp(text, "0.0.0.0/0")) {
        return;
    }
    if (strchr(text, '/')) {
        parse_cidr(text, &rule->address, &rule->mask, 1);
        if (rule->address & ~rule->mask) {
            fail("expected a network prefix");
        }
    } else {
        rule->address = network_ipv4(text);
        rule->mask = UINT32_MAX;
    }
}

/* 許可・拒否は [tcp|udp:]CIDR[:PORT]、公開は PROTO:PORT:IP:PORT。 */
void network_rule(unsigned kind, const char *text)
{
    struct cap_uplink *config = &plan->uplink;
    if (config->count >= KN_MAX_RULES) {
        fail("too many network rules");
    }

    struct kobox_ip_rule *rule = &config->rules[config->count++];
    rule->kind = kind;
    char buffer[64];
    if (strlen(text) >= sizeof buffer) {
        fail("network rule too long");
    }
    strcpy(buffer, text);
    char *rest = buffer;
    if (!strncmp(rest, "tcp:", 4)) {
        rule->protocol = IPPROTO_TCP;
        rest += 4;
    } else if (!strncmp(rest, "udp:", 4)) {
        rule->protocol = IPPROTO_UDP;
        rest += 4;
    }

    if (kind == KN_PUBLISH) {
        if (!rule->protocol) {
            fail("expected tcp or udp for port forwarding");
        }
        rule->port = network_port(strsep(&rest, ":"));
        if (ntohs(rule->port) < 1024 || !rest) {
            fail("expected external port >= 1024 and a target");
        }
        rule->address = network_ipv4(strsep(&rest, ":"));
        rule->target = network_port(rest);
        return;
    }

    destination(rule, strsep(&rest, ":"));
    if (rest) {
        if (!rule->protocol) {
            fail("a port requires tcp or udp");
        }
        rule->port = network_port(rest);
    }
}

void uplink_address(const char *text)
{
    parse_cidr(text, &plan->outlet.address, &plan->outlet.mask, 1);
}

void network_option(const char *key, const char *value)
{
    if (!strcmp(key, "subnet")) {
        struct cap_interface *subnet = &plan->interfaces[0];
        if (subnet->mask) {
            fail("duplicate subnet");
        }
        parse_cidr(value, &subnet->address, &subnet->mask, 0);
        if (subnet->address & ~subnet->mask) {
            fail("LAN address must be a network prefix");
        }
    } else if (!strcmp(key, "uplink")) {
        if (plan->uplink.name[0]) {
            fail("choose one uplink");
        }
        copy_name(plan->uplink.name, value);
    } else if (!strcmp(key, "dns")) {
        if (plan->uplink.dns) {
            fail("duplicate DNS server");
        }
        plan->uplink.dns = !strcmp(value, "none") ? UINT32_MAX : network_ipv4(value);
    } else {
        fail("invalid network option");
    }
}

static void create_options(int argc, char **argv)
{
    if (argc == 2 && !strcmp(argv[0], "-c")) {
        load_config(argv[1]);
        return;
    }
    for (int i = 0; i < argc; ++i) {
        const char *arg = argv[i];
        if (!strcmp(arg, "--internet")) {
            network_option("uplink", "physical");
        } else if (!strncmp(arg, "--uplink=", 9)) {
            network_option("uplink", arg + 9);
        } else if (!strncmp(arg, "--dns=", 6)) {
            network_option("dns", arg + 6);
        } else if (!strncmp(arg, "--allow=", 8)) {
            network_rule(KN_ALLOW, arg + 8);
        } else if (!strncmp(arg, "--deny=", 7)) {
            network_rule(KN_DENY, arg + 7);
        } else if (!strncmp(arg, "--publish=", 10)) {
            network_rule(KN_PUBLISH, arg + 10);
        } else if (arg[0] != '-') {
            network_option("subnet", arg);
        } else {
            fail("unknown network option");
        }
    }
}

void finish_lan(void)
{
    if (!plan->interfaces[0].mask) {
        network_option("subnet", "10.42.0.0/24");
    }
    if (!plan->uplink.name[0] && (plan->uplink.dns || plan->uplink.count)) {
        fail("network rules and DNS require --uplink or --internet");
    }
}

void network_command(int argc, char **argv)
{
    if (argc == 1 && !strcmp(argv[0], "tree")) {
        plan->op = CAP_NETWORK_TREE;
        return;
    }
    if (argc == 2 && !strcmp(argv[0], "down")) {
        plan->op = CAP_NETWORK_DOWN;
        copy_name(plan->name, argv[1]);
        return;
    }
    if (argc == 1 && !strcmp(argv[0], "list")) {
        plan->op = CAP_LAN_LIST;
        return;
    }
    if (argc < 2) {
        fail("expected network create NAME [options], list or destroy NAME");
    }
    copy_name(plan->name, argv[1]);
    if (argc == 2 && !strcmp(argv[0], "destroy")) {
        plan->op = CAP_LAN_DESTROY;
        return;
    }
    if (strcmp(argv[0], "create")) {
        fail("invalid network command");
    }

    plan->op = CAP_LAN_CREATE;
    create_options(argc - 2, argv + 2);
    finish_lan();
}

void network_interface(const char *name, const char *lan, const char *address,
                       const char *gateway)
{
    if (plan->interface_count >= CAP_INTERFACES) {
        fail("too many network interfaces");
    }
    struct cap_interface *link = &plan->interfaces[plan->interface_count++];
    if (!*name || strlen(name) >= sizeof link->name || strpbrk(name, "/:% \t\n")) {
        fail("invalid interface name");
    }
    strcpy(link->name, name);
    copy_name(link->lan, lan);
    if (address) {
        parse_cidr(address, &link->address, &link->mask, 0);
    }
    if (gateway) {
        link->gateway = network_ipv4(gateway);
    }
    if (plan->network == CAP_PARENT) {
        plan->network = CAP_SANDBOX;
    }
}

void network_route(const char *destination, const char *gateway)
{
    struct cap_route route = {.gateway = network_ipv4(gateway)};
    parse_cidr(destination, &route.destination, &route.mask, 1);
    if (route.destination & ~route.mask) {
        fail("route destination must be a network prefix");
    }
    used = (used + 3) & ~(size_t)3;
    if (used > CAP_MAX_BYTES - sizeof route) {
        fail("routing table too large");
    }
    plan = realloc(plan, used + sizeof route);
    if (!plan) {
        fail("out of memory");
    }
    struct cap_interface *link = &plan->interfaces[plan->interface_count - 1];
    if (!link->route_count) {
        link->route_offset = used;
    }
    memcpy((char *)plan + used, &route, sizeof route);
    link->route_count++;
    used += sizeof route;
}
