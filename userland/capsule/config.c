#include "cli.h"
#include <yaml.h>

static yaml_document_t document;

static const char *scalar(yaml_node_t *n)
{
    if (!n || n->type != YAML_SCALAR_NODE ||
        strlen((char *)n->data.scalar.value) != n->data.scalar.length) fail("expected a scalar");
    return (char *)n->data.scalar.value;
}

#define EACH(pair, node) for (yaml_node_pair_t *pair = mapping(node); pair < (node)->data.mapping.pairs.top; ++pair)
#define NODE(id) yaml_document_get_node(&document, (id))

static yaml_node_pair_t *mapping(yaml_node_t *n)
{
    if (!n || n->type != YAML_MAPPING_NODE) fail("expected a mapping");
    return n->data.mapping.pairs.start;
}

static yaml_node_t *get(yaml_node_t *n, const char *key)
{
    EACH(pair, n)
        if (!strcmp(scalar(NODE(pair->key)), key)) return NODE(pair->value);
    return NULL;
}

static int allowed(const char *keys, const char *key)
{
    while (*keys) {
        size_t len = strcspn(keys, " ");
        if (strlen(key) == len && !memcmp(key, keys, len)) return 1;
        keys += len;
        if (*keys) ++keys;
    }
    return 0;
}

static void validate(yaml_node_t *n, const char *keys)
{
    EACH(pair, n) {
        const char *key = scalar(NODE(pair->key));
        if (keys && !allowed(keys, key)) fail("unknown YAML key");
        for (yaml_node_pair_t *q = mapping(n); q < pair; ++q)
            if (!strcmp(key, scalar(NODE(q->key)))) fail("duplicate YAML key");
    }
}

static uint64_t amount(yaml_node_t *n, int units)
{
    const char *value = scalar(n);
    char *end;
    errno = 0;
    uint64_t v = strtoull(value, &end, 10);
    if (!v || errno || *value == '-' || v > UINT32_MAX) fail("invalid limit");
    if (!*end) return v;
    if (units && !strcmp(end, "MiB")) return v << 20;
    if (units && !strcmp(end, "GiB")) return v << 30;
    fail("invalid unit");
}

static void path_name(char *out, const char *path)
{
    if (*path != '/' || strlen(path) >= FS_NAME || strstr(path, "//"))
        fail("expected an absolute mount path");
    for (const char *s = path + 1; *s; ) {
        size_t len = strcspn(s, "/");
        if ((len == 1 && *s == '.') || (len == 2 && !memcmp(s, "..", 2)))
            fail("invalid mount component");
        s += len;
        if (*s && !*++s) fail("trailing slash in mount path");
    }
    strcpy(out, path);
}

static void mount_rule(struct fs_mount_rule *rule, yaml_node_t *node)
{
    validate(node, "bind tmpfs overlay read_only size");
    yaml_node_t *bind = get(node, "bind"), *tmp = get(node, "tmpfs"), *overlay = get(node, "overlay");
    if (!!bind + !!tmp + !!overlay != 1) fail("choose one mount type");
    rule->kind = bind ? FS_BIND : tmp ? FS_TMPFS : FS_OVERLAY;
    if (tmp) {
        if (strcmp(scalar(tmp), "true")) fail("expected tmpfs: true");
    } else path_name(rule->source, scalar(bind ? bind : overlay));
    if (get(node, "read_only")) {
        if (strcmp(scalar(get(node, "read_only")), "true")) fail("expected read_only: true");
        rule->readonly = 1;
    }
    if (get(node, "size")) {
        uint64_t bytes = amount(get(node, "size"), 1);
        if (bind || bytes % (1 << 20) || bytes >> 20 > UINT32_MAX) fail("invalid mount size");
        rule->mib = bytes >> 20;
    }
}

static void file_policy(yaml_node_t *policy)
{
    struct fs_layout *layout = &plan->layout;
    validate(policy, "root mounts read_only");
    yaml_node_t *root = get(policy, "root"), *mounts = get(policy, "mounts");
    if (root && get(policy, "read_only")) fail("set read_only on the root mount");
    if (root) mount_rule(&layout->root, root);
    else {
        if (!get(policy, "read_only") || strcmp(scalar(get(policy, "read_only")), "true"))
            fail("expected read_only: true");
        layout->root.kind = FS_BIND;
        strcpy(layout->root.source, "/");
        layout->root.readonly = 1;
    }
    if (!mounts) return;
    validate(mounts, NULL);
    EACH(pair, mounts) {
        if (layout->count == FS_MOUNTS) fail("too many mounts");
        struct fs_mount_rule *rule = &layout->mounts[layout->count++];
        path_name(rule->target, scalar(NODE(pair->key)));
        if (!strcmp(rule->target, "/")) fail("use root for /");
        mount_rule(rule, NODE(pair->value));
    }
}

static void standard(const char *name, yaml_node_t *n)
{
    int files = !strcmp(name, "filed");
    unsigned *mode = files ? &plan->files : &plan->terminal;
    if (n->type == YAML_SCALAR_NODE) {
        const char *v = scalar(n);
        if (!strcmp(v, "direct")) *mode = CAP_DIRECT;
        else if (!strcmp(v, "none")) *mode = CAP_NONE;
        else fail("missing sandbox policy");
        return;
    }
    validate(n, "mode policy");
    if (strcmp(scalar(get(n, "mode")), "sandbox")) fail("invalid sandbox mode");
    yaml_node_t *policy = get(n, "policy");
    if (files) file_policy(policy);
    else {
        validate(policy, "max_ptys");
        plan->ptys = amount(get(policy, "max_ptys"), 0);
    }
    *mode = CAP_SANDBOX;
}

static void custom(const char *name, yaml_node_t *n)
{
    validate(n, "image inputs");
    struct cap_image *image = add_service(name, scalar(get(n, "image")));
    yaml_node_t *inputs = get(n, "inputs");
    if (inputs) {
        validate(inputs, NULL);
        EACH(pair, inputs) {
            uint64_t fd = amount(NODE(pair->key), 0);
            if (fd < 6 || fd >= 6 + CAP_INPUTS) fail("invalid input descriptor");
            if (*image->inputs[fd - 6]) fail("duplicate input descriptor");
            copy_name(image->inputs[fd - 6], scalar(NODE(pair->value)));
        }
    }
}

/* NIC ごとに TCP と UDP を一つずつ指定できる。ポート省略時は
 * 同じ LAN の外に向かう、そのプロトコルの着信をすべて受ける。 */
static void redirects(yaml_node_t *rules, struct cap_interface *link)
{
    validate(rules, NULL);
    EACH(pair, rules) {
        const char *key = scalar(NODE(pair->key));
        struct kobox_redirect *rule;
        if (!strncmp(key, "tcp", 3)) {
            rule = &link->tcp;
        } else if (!strncmp(key, "udp", 3)) {
            rule = &link->udp;
        } else {
            fail("expected tcp or udp for redirect");
        }
        if (rule->to) {
            fail("duplicate redirect protocol");
        }
        if (key[3] == ':') {
            rule->from = network_port(key + 4);
        } else if (key[3]) {
            fail("expected a redirect protocol and optional port");
        }
        rule->to = network_port(scalar(NODE(pair->value)));
    }
}

static void network_config(yaml_node_t *network)
{
    validate(network, "interfaces provide dns");
    yaml_node_t *provide = get(network, "provide");
    if (provide) {
        if (get(network, "interfaces") || get(network, "dns") || plan->provide[0]) {
            fail("provider cannot specify another network");
        }
        copy_name(plan->provide, scalar(provide));
        return;
    }
    if (get(network, "dns")) {
        plan->resolver = network_ipv4(scalar(get(network, "dns")));
    }
    yaml_node_t *interfaces = get(network, "interfaces");
    validate(interfaces, NULL);
    if (mapping(interfaces) == interfaces->data.mapping.pairs.top) {
        fail("expected at least one network interface");
    }
    EACH(pair, interfaces) {
        const char *name = scalar(NODE(pair->key));
        yaml_node_t *entry = NODE(pair->value);
        validate(entry, "connect address gateway mtu routes redirect");
        yaml_node_t *address = get(entry, "address");
        yaml_node_t *gateway = get(entry, "gateway");
        network_interface(name, scalar(get(entry, "connect")),
                          address ? scalar(address) : NULL,
                          gateway ? scalar(gateway) : NULL);
        struct cap_interface *link = &plan->interfaces[plan->interface_count - 1];
        yaml_node_t *mtu = get(entry, "mtu");
        if (mtu) {
            link->mtu = amount(mtu, 0);
            if (link->mtu < 1280 || link->mtu > 1500) {
                fail("expected an MTU between 1280 and 1500");
            }
        }
        yaml_node_t *redirect = get(entry, "redirect");
        if (redirect) {
            redirects(redirect, link);
        }
        yaml_node_t *routes = get(entry, "routes");
        if (routes) {
            validate(routes, NULL);
            EACH(route, routes) {
                network_route(scalar(NODE(route->key)), scalar(NODE(route->value)));
            }
        }
    }
}

static void outlet_config(yaml_node_t *root)
{
    struct kobox_uplink *config = &plan->outlet;
    const char *kind = scalar(get(root, "type"));
    if (!strcmp(kind, "wireguard")) {
        validate(root, "type address dns endpoint peer_public_key private_key_file keepalive");
        config->kind = KN_WIREGUARD;
    } else if (!strcmp(kind, "tun") || !strcmp(kind, "tap")) {
        validate(root, "type address dns gateway");
        config->kind = !strcmp(kind, "tun") ? KN_TUN : KN_TAP;
    } else {
        fail("expected wireguard, tun or tap");
    }
    uplink_address(scalar(get(root, "address")));
    if (get(root, "dns")) {
        config->dns = network_ipv4(scalar(get(root, "dns")));
    }
    if (get(root, "gateway")) {
        config->gateway = network_ipv4(scalar(get(root, "gateway")));
    }
    if (config->kind == KN_TAP && !config->gateway) {
        fail("TAP requires a gateway");
    }
    if (config->kind == KN_WIREGUARD) {
        if (get(root, "keepalive")) {
            uint64_t seconds = amount(get(root, "keepalive"), 0);
            if (seconds > UINT16_MAX) {
                fail("invalid keepalive interval");
            }
            config->keepalive = seconds;
        }
        wireguard_peer(scalar(get(root, "endpoint")),
                       scalar(get(root, "peer_public_key")),
                       scalar(get(root, "private_key_file")));
    }
}

static void lan_config(yaml_node_t *root)
{
    validate(root, "subnet internet uplink dns allow deny publish");
    if (get(root, "internet") && get(root, "uplink")) {
        fail("choose one uplink");
    }
    EACH(pair, root) {
        const char *key = scalar(NODE(pair->key));
        yaml_node_t *value = NODE(pair->value);
        if (!strcmp(key, "internet")) {
            const char *enabled = scalar(value);
            if (strcmp(enabled, "true") && strcmp(enabled, "false")) {
                fail("expected internet: true or false");
            }
            if (!strcmp(enabled, "true")) {
                network_option("uplink", "physical");
            }
            continue;
        }
        if (!strcmp(key, "subnet") || !strcmp(key, "dns") || !strcmp(key, "uplink")) {
            network_option(key, scalar(value));
            continue;
        }
        unsigned kind = KN_PUBLISH;
        if (!strcmp(key, "allow")) {
            kind = KN_ALLOW;
        } else if (!strcmp(key, "deny")) {
            kind = KN_DENY;
        }
        if (value->type != YAML_SEQUENCE_NODE ||
            value->data.sequence.items.start == value->data.sequence.items.top) {
            fail("expected a nonempty list of network rules");
        }
        for (yaml_node_item_t *item = value->data.sequence.items.start;
             item < value->data.sequence.items.top; ++item) {
            network_rule(kind, scalar(NODE(*item)));
        }
    }
}

static void capsule_config(yaml_node_t *root)
{
    validate(root, "name parent resources services network exec");
    if (get(root, "name")) copy_name(plan->name, scalar(get(root, "name")));
    if (get(root, "parent")) copy_name(plan->parent, scalar(get(root, "parent")));
    if (get(root, "exec")) {
        const char *cmd = scalar(get(root, "exec"));
        if (strlen(cmd) >= sizeof plan->program) fail("program path too long");
        strcpy(plan->program, cmd);
        plan->arguments[0] = 0;
    }
    yaml_node_t *resources = get(root, "resources");
    if (resources) {
        validate(resources, "memory kernel");
        if (get(resources, "memory")) plan->pages = (amount(get(resources, "memory"), 1) + 4095) / 4096;
        if (get(resources, "kernel")) plan->bytes = amount(get(resources, "kernel"), 1);
    }
    yaml_node_t *services = get(root, "services");
    if (services) {
        validate(services, NULL);
        EACH(pair, services) {
            const char *name = scalar(NODE(pair->key));
            yaml_node_t *n = NODE(pair->value);
            if (!strcmp(name, "netd")) {
                const char *value = scalar(n);
                if (!strcmp(value, "sandbox")) {
                    plan->network = CAP_SANDBOX;
                } else if (!strcmp(value, "none")) {
                    plan->network = CAP_NONE;
                } else if (!strcmp(value, "direct")) {
                    plan->network = CAP_DIRECT;
                } else {
                    fail("invalid netd mode");
                }
                continue;
            }
            if (!strcmp(name, "filed") || !strcmp(name, "termd")) standard(name, n);
            else custom(name, n);
        }
    }
    yaml_node_t *network = get(root, "network");
    if (network) {
        network_config(network);
    }
}

static yaml_node_t *read_document(const char *path)
{
    FILE *f = fopen(path, "rb");
    if (!f) fail("cannot open YAML");
    yaml_parser_t parser;
    if (!yaml_parser_initialize(&parser)) fail("parser initialization failed");
    yaml_parser_set_input_file(&parser, f);
    if (!yaml_parser_load(&parser, &document)) fail("invalid YAML");
    yaml_document_t next;
    if (!yaml_parser_load(&parser, &next) || yaml_document_get_root_node(&next)) {
        fail("expected a single document");
    }
    yaml_document_delete(&next);
    yaml_parser_delete(&parser);
    fclose(f);
    return yaml_document_get_root_node(&document);
}

void load_config(const char *path)
{
    yaml_node_t *root = read_document(path);
    if (plan->op == CAP_EXIT_CREATE) {
        outlet_config(root);
    } else if (plan->op == CAP_LAN_CREATE) {
        lan_config(root);
    } else {
        capsule_config(root);
    }
    yaml_document_delete(&document);
}

/* 個別コマンドと同じ読込処理を使う。実行中の YAML 解釈エラーを
 * 避けるため、全要素の検査が終わるまで sessiond には送らない。 */
static void section(yaml_node_t *root, const char *field, unsigned op)
{
    yaml_node_t *items = get(root, field);
    if (!items) {
        return;
    }
    validate(items, NULL);
    EACH(pair, items) {
        yaml_node_t *node = NODE(pair->value);
        new_plan(op);
        copy_name(plan->name, scalar(NODE(pair->key)));
        switch (op) {
        case CAP_EXIT_CREATE:
            outlet_config(node);
            break;
        case CAP_LAN_CREATE:
            lan_config(node);
            finish_lan();
            break;
        case CAP_CREATE:
            if (get(node, "name") || get(node, "exec")) {
                fail("network up uses named capsules without exec");
            }
            plan->network = CAP_SANDBOX;
            capsule_config(node);
            finish_capsule();
            break;
        }
        queue_plan();
    }
}

void load_topology(const char *path)
{
    yaml_node_t *root = read_document(path);
    validate(root, "uplinks networks capsules");
    section(root, "uplinks", CAP_EXIT_CREATE);
    section(root, "networks", CAP_LAN_CREATE);
    section(root, "capsules", CAP_CREATE);
    yaml_document_delete(&document);
}
