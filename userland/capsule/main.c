#define _GNU_SOURCE
#include "cli.h"
#include <unistd.h>
#include <sys/syscall.h>

struct cap_plan *plan;
size_t used;

_Noreturn void fail(const char *text)
{
    fprintf(stderr, "capsule: %s\n", text);
    exit(2);
}

void copy_name(char *dst, const char *name)
{
    if (!*name || strlen(name) >= CAP_NAME) fail("invalid name");
    strcpy(dst, name);
}

static unsigned access_mode(const char *mode)
{
    if (!strcmp(mode, "direct")) return CAP_DIRECT;
    if (!strcmp(mode, "none")) return CAP_NONE;
    fail("expected direct or none; use YAML for sandbox policies");
}

static void command(int argc, char **argv)
{
    if (strlen(argv[0]) >= sizeof plan->program) fail("program path too long");
    strcpy(plan->program, argv[0]);
    memset(plan->arguments, 0, sizeof plan->arguments);
    size_t pos = 0;
    for (int i = 1; i < argc; ++i) {
        size_t len = strlen(argv[i]) + 1;
        if (len == 1 || len >= sizeof plan->arguments - pos) fail("invalid arguments");
        memcpy(plan->arguments + pos, argv[i], len);
        pos += len;
    }
}

static void pass_fd(const char *number)
{
    char *end;
    long fd = strtol(number, &end, 10);
    if (*end || fd < 3 || fd > INT32_MAX || plan->guest_fd || plan->op == CAP_CREATE) {
        fail("expected one open file descriptor >= 3 for run or exec");
    }
    plan->guest_fd = fd;
}

void finish_capsule(void)
{
    if (plan->provide[0]) {
        if (plan->interface_count || plan->resolver ||
            (plan->network != CAP_PARENT && plan->network != CAP_SANDBOX)) {
            fail("provider cannot specify another network");
        }
        plan->network = CAP_SANDBOX;
    }
    if (plan->interface_count && plan->network != CAP_SANDBOX) {
        fail("interfaces require sandbox netd");
    }
    if (plan->resolver && !plan->interface_count) {
        fail("DNS requires a network interface");
    }
    if (!plan->parent[0]) {
        if (plan->files == CAP_PARENT) plan->files = CAP_DIRECT;
        if (plan->terminal == CAP_PARENT) plan->terminal = CAP_DIRECT;
    }
}

void new_plan(unsigned operation)
{
    used = sizeof *plan;
    plan = calloc(1, used);
    if (!plan) {
        fail("out of memory");
    }
    plan->op = operation;
    plan->files = CAP_PARENT;
    plan->terminal = CAP_PARENT;
    plan->network = CAP_PARENT;
    strcpy(plan->program, "/bin/sh");
    strcpy(plan->arguments, "-i");
}

static void parse(int argc, char **argv)
{
    if (argc > 1 && !strcmp(argv[1], "uplink")) {
        uplink_command(argc - 2, argv + 2);
        return;
    }
    if (argc > 1 && !strcmp(argv[1], "network")) {
        network_command(argc - 2, argv + 2);
        return;
    }
    static const char *ops[] = {NULL, "run", "create", "exec", "list", "tree", "inspect", "stop", "destroy"};
    for (unsigned i = 1; i <= CAP_DESTROY; ++i)
        if (argc > 1 && !strcmp(ops[i], argv[1])) plan->op = i;
    if (!plan->op) fail("expected run, create, exec, list, tree, inspect, stop or destroy");
    int i = 2;
    if (plan->op == CAP_LIST || plan->op == CAP_TREE) {
        if (plan->op == CAP_TREE && argc == 3 && !strcmp(argv[2], "-v")) plan->verbose = 1;
        else if (argc != 2) fail("unexpected arguments");
        return;
    }
    if (plan->op >= CAP_INSPECT) {
        if (argc != 3) fail("expected a capsule name");
        copy_name(plan->name, argv[2]);
        return;
    }
    snprintf(plan->name, CAP_NAME, "run-%d", getpid());
    if (plan->op == CAP_EXEC) {
        if (i < argc && !strcmp(argv[i], "--detach")) {
            plan->detached = 1;
            ++i;
        }
        if (i < argc && !strncmp(argv[i], "--fd=", 5)) {
            pass_fd(argv[i++] + 5);
        }
        if (i == argc) fail("missing target");
        copy_name(plan->parent, argv[i++]);
        if (plan->detached && i == argc) {
            fail("expected a background command");
        }
    } else {
        const char *network = NULL;
        const char *lan = NULL, *address = NULL, *gateway = NULL;
        const char *file = NULL, *files = NULL, *terminal = NULL, *parent = NULL;
        for (; i < argc; ++i) {
            char *arg = argv[i];
            if (!strcmp(arg, "-c") && i + 1 < argc && !file) file = argv[++i];
            else if (!strncmp(arg, "--fd=", 5)) pass_fd(arg + 5);
            else if (!strncmp(arg, "--parent=", 9)) parent = arg + 9;
            else if (!strncmp(arg, "--filed=", 8)) files = arg + 8;
            else if (!strncmp(arg, "--termd=", 8)) terminal = arg + 8;
            else if (!strncmp(arg, "--provide=", 10)) copy_name(plan->provide, arg + 10);
            else if (!strncmp(arg, "--lan=", 6)) lan = arg + 6;
            else if (!strncmp(arg, "--address=", 10)) address = arg + 10;
            else if (!strncmp(arg, "--gateway=", 10)) gateway = arg + 10;
            else if (!strncmp(arg, "--netd=", 7)) network = arg + 7;
            else if (!strcmp(arg, "--")) { ++i; break; }
            else if (!strncmp(arg, "--", 2) && strstr(arg, "=/")) {
                const char *separator = strchr(arg, '=');
                size_t length = separator - (arg + 2);
                if (!length || length >= CAP_NAME || separator[1] != '/') fail("invalid service");
                char name[CAP_NAME] = {0};
                memcpy(name, arg + 2, length);
                add_service(name, separator + 1);
            } else if (*arg == '-') fail("unknown option");
            else break;
        }
        if (file) load_config(file);
        if (parent) copy_name(plan->parent, parent);
        if (files) plan->files = access_mode(files);
        if (terminal) {
            plan->terminal = access_mode(terminal);
            plan->ptys = 0;
        }
        if (network) {
            plan->network = !strcmp(network, "sandbox") ? CAP_SANDBOX : access_mode(network);
        }
        if (plan->provide[0] && lan) {
            fail("provider cannot specify another network");
        }
        if (lan) {
            network_interface("eth0", lan, address, gateway);
        } else if (address || gateway) {
            fail("expected --lan with --address or --gateway");
        }
        finish_capsule();
        if (plan->op == CAP_CREATE) {
            if (i < argc) copy_name(plan->name, argv[i++]);
            else if (!file) fail("missing name");
            if (i != argc) fail("unexpected arguments");
            return;
        }
    }
    if (i < argc) command(argc - i, argv + i);
}

/* 深さ付きの行を受け取り、同じ深さに次の兄弟がある場合だけ縦線を残す。 */
static void print_tree(char *rows)
{
    unsigned char vertical[sizeof plan->output] = {0};
    for (char *row = strtok(rows, "\n"); row; row = strtok(NULL, "\n")) {
        size_t depth = strspn(row, " ");
        if (!depth) {
            printf("● %s\n", row);
            continue;
        }
        char *next = row + strlen(row) + 1;
        while (next < rows + sizeof plan->output && *next && strspn(next, " ") > depth) {
            char *end = strchr(next, '\n');
            if (!end) break;
            next = end + 1;
        }
        vertical[depth] = next < rows + sizeof plan->output && strspn(next, " ") == depth;
        for (size_t i = 1; i < depth; ++i) fputs(vertical[i] ? "│   " : "    ", stdout);
        printf("%s ● %s\n", vertical[depth] ? "├──" : "└──", row + depth);
    }
}

int main(int argc, char **argv)
{
    if (argc == 2 && !strcmp(argv[1], "--help")) {
        puts("capsule run [options] [/program args...]\n"
             "capsule create [options] NAME\n"
             "capsule exec [--detach] [--fd=N] NAME [/program args...]\n"
             "capsule list | tree [-v] | inspect NAME | stop NAME | destroy NAME\n"
             "capsule uplink create NAME -c FILE.yaml | uplink list | uplink destroy NAME\n"
             "capsule create --provide=UPLINK NAME\n"
             "capsule network up NAME -c FILE.yaml | network down NAME | network tree\n"
             "capsule network create NAME -c FILE.yaml\n"
             "capsule network create NAME [CIDR] [--internet|--uplink=NAME [--dns=IPv4|none]\n"
             "         [--allow=[tcp:|udp:]CIDR[:PORT]] [--deny=[tcp:|udp:]CIDR[:PORT]]\n"
             "         [--publish=tcp|udp:PORT:IPv4:PORT]]\n"
             "capsule network list | capsule network destroy NAME\n"
             "Options: -c FILE.yaml --parent=NAME --filed=direct|none --termd=direct|none\n"
             "         --netd=direct|sandbox|none\n"
             "         --lan=NAME [--address=IPv4/PREFIX] [--gateway=IPv4]\n"
             "         --NAME=/path/to/service.elf --fd=N (run only)\n"
             "Use YAML for sandbox policies and service inputs.");
        return 0;
    }
    if (argc > 2 && !strcmp(argv[1], "network") && !strcmp(argv[2], "up")) {
        if (argc != 6 || strcmp(argv[4], "-c")) {
            fail("expected network up NAME -c FILE.yaml");
        }
        return topology_up(argv[3], argv[5]);
    }
    new_plan(0);
    parse(argc, argv);
    /* 実行先にFileDがあれば、そちらの名前空間でプログラムを開く。 */
    if (plan->op == CAP_RUN && plan->files == CAP_NONE) pack_program();
    long rc = syscall(SYS_prctl, CAP_COMMAND, plan, used, 0, 0);
    if (rc == CAP_NEED_PROGRAM) {
        pack_program();
        rc = syscall(SYS_prctl, CAP_COMMAND, plan, used, 0, 0);
    }
    kobox_clear_key(&plan->outlet);
    if (rc < 0) fail(strerror(errno));
    if (plan->op == CAP_TREE || plan->op == CAP_NETWORK_TREE) print_tree(plan->output);
    else if (*plan->output) fputs(plan->output, stdout);
    free(plan);
    return rc;
}
