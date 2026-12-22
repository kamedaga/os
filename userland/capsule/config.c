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

void load_config(const char *path)
{
    FILE *f = fopen(path, "rb");
    if (!f) fail("cannot open YAML");
    yaml_parser_t parser;
    if (!yaml_parser_initialize(&parser)) fail("parser initialization failed");
    yaml_parser_set_input_file(&parser, f);
    if (!yaml_parser_load(&parser, &document)) fail("invalid YAML");
    yaml_node_t *root = yaml_document_get_root_node(&document);
    validate(root, "name parent resources services exec");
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
            if (!strcmp(name, "filed") || !strcmp(name, "termd")) standard(name, n);
            else custom(name, n);
        }
    }
    yaml_document_delete(&document);
    if (!yaml_parser_load(&parser, &document) || yaml_document_get_root_node(&document))
        fail("expected a single document");
    yaml_document_delete(&document);
    yaml_parser_delete(&parser);
    fclose(f);
}
