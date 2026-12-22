#include <pacha/capsule.h>
#include "../../filed/include/filed/session.h"
#include "../../filed/include/filed/direct.h"
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#define CHECK(x)                                                                                   \
    do {                                                                                           \
        if (!(x)) {                                                                                \
            fprintf(stderr, "probe: failed at %d (errno %d)\n", __LINE__, errno);                  \
            return 1;                                                                              \
        }                                                                                          \
    } while (0)

static int direct_read(uint64_t handle)
{
    struct file_direct lane;
    int rc = file_direct_open(5, &lane);
    CHECK(!rc);
    kb2_fs_request_t request = {
        .opcode = KB2_FILESYSTEM_OP_PREAD,
        .client = lane.binding.client,
        .credential_generation = lane.binding.credential,
        .generation = lane.binding.config.generation,
        .sequence = 1,
        .handle = handle,
        .length = 6,
    };
    unsigned char input[KB2_FILESYSTEM_REQUEST_SIZE], output[KB2_FILESYSTEM_RESPONSE_SIZE + 6];
    CHECK(!kb2_fs_request_encode(input, sizeof input, sizeof input, &request));
    size_t used;
    CHECK(!file_direct_call(&lane, input, sizeof input, output, sizeof output, &used));
    kb2_fs_response_t reply;
    CHECK(!kb2_fs_response_decode(output, used, &reply));
    CHECK(reply.result == 6 && !memcmp(output + KB2_FILESYSTEM_RESPONSE_SIZE, "native", 6));
    CHECK(!file_direct_close(&lane));
    return 0;
}

static int session_test(void)
{
    struct open_file session;
    CHECK(!file_session(5, &session));
    kb2_fs_response_t reply;
    /* 送信側が管理者の番号を指定しても、受付端に対応する権限だけで処理する。 */
    kb2_fs_request_t q = {.generation = 5,
                          .sequence = 11,
                          .client = 1,
                          .capabilities = UINT64_MAX,
                          .opcode = KB2_FILESYSTEM_OP_CLIENT_CREDENTIALS};
    CHECK(file_exchange(&session, &q, NULL, 0, &reply) == -EPERM);
    q.opcode = KB2_FILESYSTEM_OP_CLIENT_UNREGISTER;
    CHECK(file_exchange(&session, &q, NULL, 0, &reply) == -EPERM);
    q.opcode = KB2_FILESYSTEM_OP_OPENAT2;
    q.flags = O_DIRECTORY;
    q.path = (kb2_fs_span_t){KB2_FILESYSTEM_REQUEST_SIZE, 2};
    CHECK(file_exchange(&session, &q, "/x", 2, &reply) == -EINVAL);
    CHECK(!file_exchange(&session, &q, "/", 2, &reply));
    uint64_t dir = reply.handle;
    q.handle = dir;
    q.flags = O_RDONLY;
    q.path.length = sizeof "native-test";
    CHECK(!file_exchange(&session, &q, "native-test", q.path.length, &reply));
    uint64_t file = reply.handle;
    CHECK(!direct_read(file));
    CHECK(!direct_read(file));
    fprintf(stderr, "probe: FileD direct queue passed\n");
    q = (kb2_fs_request_t){
        .generation = 5, .sequence = 12, .handle = file, .opcode = KB2_FILESYSTEM_OP_DUP};
    CHECK(!file_exchange(&session, &q, NULL, 0, &reply));
    uint64_t duplicate = reply.handle;
    CHECK(duplicate && duplicate != file);
    q.opcode = KB2_FILESYSTEM_OP_READ;
    q.handle = duplicate;
    q.length = 6;
    CHECK(!file_exchange(&session, &q, NULL, 0, &reply));
    CHECK(reply.data_length == 6 &&
          !memcmp(session.window + KB2_FILESYSTEM_RESPONSE_SIZE, "native", 6));
    q.opcode = KB2_FILESYSTEM_OP_CLOSE;
    q.length = 0;
    CHECK(!file_exchange(&session, &q, NULL, 0, &reply));
    q.handle = file;
    CHECK(!file_exchange(&session, &q, NULL, 0, &reply));
    q.handle = dir;
    CHECK(!file_exchange(&session, &q, NULL, 0, &reply));
    CHECK(!file_close(&session));
    fprintf(stderr, "probe: FileD session passed\n");
    return 0;
}

int main(void)
{
    /* 一般の呼出端から別のクライアントや管理用の実行ハンドルは作れない。 */
    CHECK(file_register(5, 1) == -EPERM);
    /* 専用キューでも登録時に許可していないディレクトリ列挙はできない。 */
    DIR *dir = opendir("/");
    CHECK(dir);
    errno = 0;
    CHECK(!readdir(dir) && errno == EACCES);
    CHECK(!closedir(dir));
    struct open_file denied;
    CHECK(file_open(5, "/sbin/root.elf", 0, 0, 1, &denied) == -EPERM);
    fprintf(stderr, "probe: FileD client isolation passed\n");
    struct stat st;
    CHECK(open("/missing", O_RDONLY) == -1 && errno == ENOENT);
    const char *path = "/native-test";
    int fd = open(path, O_CREAT | O_RDWR | O_TRUNC, 0600);
    CHECK(fd >= 0);
    char buf[32], text[] = "native FileD";
    CHECK(write(fd, text, sizeof text) == sizeof text);
    CHECK(fstat(fd, &st) == 0 && st.st_size == sizeof text && S_ISREG(st.st_mode));
    CHECK(lseek(fd, 0, SEEK_SET) == 0);
    CHECK(read(fd, buf, sizeof buf) == sizeof text && !memcmp(buf, text, sizeof text));
    CHECK(close(fd) == 0);
    CHECK(!stat(path, &st) && st.st_size == sizeof text);
    fd = open(path, O_RDONLY);
    CHECK(fd >= 0);
    CHECK(write(fd, text, 1) == -1 && errno == EBADF);
    char *view = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE, fd, 0);
    CHECK(view != MAP_FAILED && !memcmp(view, text, sizeof text));
    view[0] = 'x';
    char *second = mmap(NULL, 4096, PROT_READ, MAP_PRIVATE, fd, 0);
    CHECK(second != MAP_FAILED && second[0] == text[0] && second[4095] == 0);
    CHECK(!munmap(second, 4096));
    CHECK(pread(fd, buf, 1, 0) == 1 && buf[0] == text[0]);
    CHECK(close(fd) == 0 && view[0] == 'x');
    CHECK(munmap(view, 4096) == 0);
    CHECK(!session_test());
    fd = open(path, O_RDONLY);
    CHECK(fd >= 0);
    int copy = dup(fd);
    CHECK(copy >= 0);
    CHECK(read(fd, buf, 1) == 1 && buf[0] == 'n');
    CHECK(!close(fd));
    CHECK(read(copy, buf, 1) == 1 && buf[0] == 'a');
    CHECK(!close(copy));
    struct open_file original;
    CHECK(!file_open(5, path, O_RDONLY, 0, 0, &original));
    CHECK(!file_send(&original, 6));
    CHECK(!file_close(&original));
    struct ipc_inbox box = IPC_INBOX_INIT;
    struct pacha_message sync;
    ipc_message(&sync, NULL, 0);
    CHECK(!ipc_call(6, &sync, (struct pacha_receive){0, 0, PACHA_FOREVER}, &box));
    ipc_release(&box);
    /* 大きな私有写像はFDを閉じた後に初めて触る。 */
    fd = open("/sbin/probe.elf", O_RDONLY);
    CHECK(fd >= 0 && !fstat(fd, &st) && st.st_size >= 65536);
    char expected;
    CHECK(pread(fd, &expected, 1, 61440) == 1);
    char *large = mmap(NULL, 65536, PROT_READ | PROT_WRITE, MAP_PRIVATE, fd, 0);
    CHECK(large != MAP_FAILED);
    CHECK(!close(fd));
    CHECK(large[61440] == expected);
    large[0] = 'x';
    CHECK(!munmap(large, 65536));
    fprintf(stderr, "probe: FileD private mapping passed\n");
    fd = open(path, O_RDWR);
    CHECK(fd >= 0);
    char *shared = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    CHECK(shared != MAP_FAILED);
    CHECK(shared[0] == 'n');
    shared[0] = 'N';
    CHECK(pread(fd, buf, 1, 0) == 1 && buf[0] == 'N');
    shared[0] = 'n';
    CHECK(!munmap(shared, 4096));
    CHECK(!close(fd));
    /* 中央を先に解除しても残りの写像は元の同期先を保持する。 */
    fd = open(path, O_RDWR);
    CHECK(fd >= 0 && !ftruncate(fd, 3 * 4096));
    shared = mmap(NULL, 3 * 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    CHECK(shared != MAP_FAILED && !close(fd));
    CHECK(!munmap(shared + 4096, 4096));
    CHECK(msync(shared + 1, 1, MS_SYNC) == -1 && errno == EINVAL);
    CHECK(msync(shared, 4096, MS_SYNC | MS_ASYNC) == -1 && errno == EINVAL);
    shared[8192] = 'z';
    CHECK(!msync(shared + 8192, 1, MS_SYNC));
    CHECK(mmap(shared, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED,
               -1, 0) == shared);
    CHECK(!shared[0]);
    CHECK(!munmap(shared, 4096) && !munmap(shared + 8192, 4096));
    fd = open(path, O_RDONLY);
    CHECK(fd >= 0 && pread(fd, buf, 1, 8192) == 1 && buf[0] == 'z');
    CHECK(!close(fd));
    fprintf(stderr, "probe: FileD shared mapping passed\n");
    /* バッチ境界を二度越え、同じFD番号を再利用した後も別々の読み取り位置を保つ。 */
    int files[40];
    for (int i = 0; i < 40; ++i) {
        files[i] = open(path, O_RDONLY);
        CHECK(files[i] >= 0);
    }
    for (int i = 0; i < 40; i += 2) {
        CHECK(!close(files[i]));
        files[i] = open(path, O_RDONLY);
        CHECK(files[i] >= 0);
    }
    for (int i = 39; i >= 0; --i) {
        CHECK(read(files[i], buf, 1) == 1 && buf[0] == text[0]);
        CHECK(!close(files[i]));
    }
    fprintf(stderr, "probe: 40 concurrent files passed\n");
    /* closeせずに終了し、FileDが相手の消滅で回収できることも試す。 */
    CHECK(open(path, O_RDONLY) >= 0);
    fprintf(stderr, "probe: native FileD I/O passed\n");
    CHECK(!capsule_ready());
    pacha_sys_wait_sleep((struct pacha_value){PACHA_FOREVER});
    return 0;
}
