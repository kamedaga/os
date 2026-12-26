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

/* 同一 Task で不変の ELF を繰り返し起動する場合だけ使う。ゼロ初期化し、
 * ELF と factory を固定して直列に使用する。FD は起動元 Task の終了まで保持する。 */
struct capsule_image_cache {
    const unsigned char *elf;
    size_t size;
    int factory;
    int readonly[2];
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
    unsigned file_port; /* 0ならFileDを使用しない。 */
    uint64_t load_bias; /* 0は固定ELF、非0は自己再配置する静的PIEのベース。 */
    const struct capsule_blob *blobs;
    size_t blob_count;
    struct pacha_initial_fd files[PACHA_BATCH - 1];
    size_t count;
    const struct capsule_placement *placement;
    struct capsule_image_cache *image_cache;
    unsigned transfer_task; /* 親の監督用 FD を別の所有者へ引き渡す場合だけ指定する。 */
};

struct capsule_task {
    int task;
};
#define CAPSULE_TASK_INIT { .task = PACHA_NO_FD }

/* 起動時に受け取った準備通知FDを消費する。初期化完了後に1回だけ呼ぶ。 */
int capsule_ready(void);
int capsule_grant(struct capsule_spec *spec, int source, unsigned dest, uint64_t rights);
/* 成功時にのみ子の監督用FDを返す。失敗時は起動前のTaskも破棄する。 */
int capsule_task_spawn(const struct capsule_spec *spec, struct capsule_task *child);
int capsule_task_inspect(const struct capsule_task *child, struct pacha_task_info *info);
int capsule_task_terminate(const struct capsule_task *child, int reason);
int capsule_task_wait(const struct capsule_task *child, uint64_t deadline, int *result);
/* 所有権を放棄する。実行中の子を停止する操作はterminateで明示する。 */
int capsule_task_close(struct capsule_task *child);

/* 親の配置を借りて子のJobと予算を作る。管理FDは子Taskに自動配布しない。 */
struct capsule {
    struct capsule_placement placement;
};
#define CAPSULE_INIT { .placement = {PACHA_NO_FD, PACHA_NO_FD} }

int capsule_create(struct capsule *env, struct capsule_placement parent, struct pacha_budget budget);
int capsule_terminate(const struct capsule *env, int reason);
int capsule_wait(const struct capsule *env, uint64_t deadline);
/* 未終了ならBUSY。子孫の管理FDを所有する側はそれぞれのdestroyも呼ぶ。 */
int capsule_destroy(struct capsule *env);

struct capsule_service {
    struct capsule_task child;
    int ready;
};
#define CAPSULE_SERVICE_INIT { .child = CAPSULE_TASK_INIT, .ready = PACHA_NO_FD }

/* 受信端は子のdestに配置し、呼出端は成功時だけ所有権を返す。 */
struct capsule_port {
    unsigned dest, capacity;
    uint64_t client_rights, server_rights;
};

int capsule_service_start(struct capsule_service *service, const struct capsule_spec *spec,
                          const struct capsule_port *ports, int *clients, size_t count);
/* readyのREADABLEとchild.taskのEXITEDを呼出側の待機集合で監視する。 */
int capsule_service_ready(struct capsule_service *service);
int capsule_service_close(struct capsule_service *service);
int capsule_service_watch(int set, const struct capsule_service *service,
                          uint64_t ready_cookie, uint64_t exit_cookie);
uint32_t capsule_runnable(uint32_t pending, uint32_t ready, const uint32_t *dependencies);
#endif
