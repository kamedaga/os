#pragma once
#include "../../filed/include/filed/credentials.h"
#include <stdint.h>
#include "../../../kobox2/linux-sandbox/kobox/boot/fs_layout.h"
#include "../../../kobox2/linux-sandbox/kobox/boot/net_gateway.h"

/* ポインタやネイティブFD番号を要求に含めない。ELFはplan直後の領域に置く。 */
enum { CAP_CONTROL = 9, CAP_COMMAND = 0x50414348, CAP_SERVICES = 8, CAP_INPUTS = 4,
       CAP_NAME = 32, CAP_MAX_BYTES = 16 << 20 };
/* まだ起動せず、FileDのない環境に渡す実行イメージを要求する。 */
enum { CAP_NEED_PROGRAM = 0x10000 };
enum cap_operation { CAP_RUN = 1, CAP_CREATE, CAP_EXEC, CAP_LIST, CAP_TREE, CAP_INSPECT,
                     CAP_STOP, CAP_DESTROY, CAP_LAN_CREATE, CAP_LAN_DESTROY, CAP_LAN_LIST,
                     CAP_EXIT_CREATE, CAP_EXIT_LIST, CAP_EXIT_DESTROY,
                     CAP_NETWORK_TREE, CAP_NETWORK_DOWN };
enum cap_access { CAP_NONE, CAP_DIRECT, CAP_SANDBOX, CAP_PARENT };
struct cap_image {
    char name[CAP_NAME], inputs[CAP_INPUTS][CAP_NAME];
    uint32_t offset, size;
};
enum { CAP_INTERFACES = 8 };
struct cap_route {
    uint32_t destination, mask, gateway;
};

struct cap_interface {
    char lan[CAP_NAME];
    char name[16];
    uint32_t address, mask, gateway, mtu;
    struct kobox_redirect tcp, udp;
    /* 可変長の経路表は実行イメージと同様に plan の後ろへ詰める。 */
    uint32_t route_offset, route_count;
};

struct cap_uplink {
    char name[CAP_NAME];
    uint32_t dns, count;
    struct kobox_ip_rule rules[KN_MAX_RULES];
};

/* 同じ YAML を再実行しても、前回作った資源をロールバックしない。 */
struct cap_group {
    char name[CAP_NAME];
    uint64_t instance;
};

struct cap_plan {
    uint32_t op, files, terminal, network, ptys, verbose;
    /* CLI が指定するのは Linux の FD 番号。委譲票は LPR が用意する。 */
    uint32_t guest_fd;
    struct file_ticket ticket;
    uint32_t program_offset, program_size, loader_size;
    uint64_t pages, bytes;
    char name[CAP_NAME], parent[CAP_NAME], program[256], arguments[1024];
    struct fs_layout layout;
    struct cap_image images[CAP_SERVICES];
    uint32_t detached, interface_count;
    struct cap_interface interfaces[CAP_INTERFACES];
    struct cap_uplink uplink;
    char provide[CAP_NAME];
    uint32_t resolver;
    struct cap_group group;
    struct kobox_uplink outlet;
    char output[8192];
};
/* 補助グループ数は Supervisor が確定する。資格情報は設定とは別の読取専用 FD。 */
struct cap_command {
    uint32_t op, size, groups;
    uint32_t plain; /* 呼出元が端末を使わない場合はパイプで接続する。 */
    /* 親 sessiond から子の照会専用端へ送る CAP_TREE でだけ有効。 */
    uint32_t query_uid;
};
struct cap_answer { int32_t status; uint32_t op; uint64_t id; };
