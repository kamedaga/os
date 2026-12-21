#ifndef PACHA_NATIVE_CAPSULE_H
#define PACHA_NATIVE_CAPSULE_H
#include <pacha/native.h>

/* 起動時だけ借用し、子には読取り専用の独立コピーを配置する。 */
struct capsule_blob {
    uint64_t address;
    const void *data;
    size_t size;
};

/* 所属と課金先は独立。省略時はいずれも呼出元を継承する。 */
struct capsule_placement {
    int job, factory;
};

/* ELF・名前・初期FDはspawnの間だけ借用する。親のFDは消費しない。
 * 子の自己TaskはFD 3に自動設定する。標準入出力を含め他は明示的に渡す。 */
struct capsule_spec {
    const unsigned char *elf;
    size_t size;
    const char *name;
    unsigned cpu;
    unsigned inherit_affinity; /* 子を監督する場合は親の許可CPU集合を継承する。 */
    uint64_t self_rights;
    uint64_t load_bias; /* 0は固定ELF、非0は自己再配置する静的PIEのベース。 */
    const struct capsule_blob *blobs;
    size_t blob_count;
    struct pacha_initial_fd files[PACHA_BATCH - 1];
    size_t count;
    const struct capsule_placement *placement;
};

struct capsule {
    int task;
};
#define CAPSULE_INIT { .task = PACHA_NO_FD }

/* 起動時に受け取った準備通知FDを消費する。初期化完了後に1回だけ呼ぶ。 */
int capsule_ready(void);
int capsule_grant(struct capsule_spec *spec, int source, unsigned dest, uint64_t rights);
/* 成功時にのみ子の監督用FDを返す。失敗時は起動前のTaskも破棄する。 */
int capsule_spawn(const struct capsule_spec *spec, struct capsule *child);
int capsule_inspect(const struct capsule *child, struct pacha_task_info *info);
int capsule_terminate(const struct capsule *child, int reason);
int capsule_wait(const struct capsule *child, uint64_t deadline, int *result);
/* 所有権を放棄する。実行中の子を停止する操作はterminateで明示する。 */
int capsule_close(struct capsule *child);
#endif
