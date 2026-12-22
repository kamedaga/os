#include "../src/reader.h"
#include <assert.h>
#include <errno.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>

struct tracking { unsigned sequence, closed, unregistered; };
static enum { SUCCESS, MISSING, EOF_EARLY, CORRUPT, CLOSE_ERROR, UNREGISTER_ERROR, START_ERROR } scenario;
static unsigned char payload[3011];

static int exchange(void *context, const void *wire, size_t n, kb2_fs_response_t *reply,
                    void *data, size_t capacity, size_t *used)
{
    struct tracking *o = context;
    const uint8_t *bytes = wire;
    assert(!o->unregistered);
    kb2_fs_request_t q;
    assert(!kb2_fs_request_decode(wire, n, n, &q));
    assert(!o->closed || q.opcode == KB2_FILESYSTEM_OP_CLIENT_UNREGISTER);
    assert(q.generation == 1 && q.sequence == ++o->sequence);
    *reply = (kb2_fs_response_t){.sequence = q.sequence, .generation = 1, .opcode = q.opcode};
    switch (q.opcode) {
    case KB2_FILESYSTEM_OP_HELLO:
        assert(q.sequence == 1);
        if (scenario == START_ERROR) return -ENODEV;
        break;
    case KB2_FILESYSTEM_OP_CLIENT_REGISTER:
        assert(q.sequence == 2 && q.client == 1 && q.data.length == KB2_FILESYSTEM_CREDENTIALS_SIZE);
        break;
    case KB2_FILESYSTEM_OP_EXEC_OPEN:
        assert(q.sequence == 3 && !strcmp((const char *)bytes + q.path.offset, "/sbin/root.elf"));
        if (scenario == MISSING) reply->result = -ENOENT;
        else reply->handle = 77;
        break;
    case KB2_FILESYSTEM_OP_STATX:
        assert(q.handle == 77 && capacity == KB2_FILESYSTEM_STATX_SIZE);
        memset(data, 0, capacity);
        memcpy((unsigned char *)data + KB2_FILESYSTEM_STATX_SIZE_OFFSET, &(uint64_t){sizeof payload}, 8);
        reply->data_length = capacity;
        break;
    case KB2_FILESYSTEM_OP_PREAD: {
        assert(q.handle == 77 && q.length == capacity && q.offset >= 0);
        assert(q.length + n + KB2_FILESYSTEM_RESPONSE_SIZE <= 1024);
        size_t chunk = capacity < 111 ? capacity : 111;
        if (scenario == EOF_EARLY) chunk = 0;
        if (scenario == CORRUPT) ++reply->sequence;
        memcpy(data, payload + q.offset, chunk);
        reply->result = reply->data_length = chunk;
        break;
    }
    case KB2_FILESYSTEM_OP_CLOSE:
        assert(q.handle == 77);
        ++o->closed;
        if (scenario == CLOSE_ERROR) reply->result = -EIO;
        break;
    case KB2_FILESYSTEM_OP_CLIENT_UNREGISTER:
        assert(q.client == 1 && o->closed);
        ++o->unregistered;
        if (scenario == UNREGISTER_ERROR) reply->result = -EBUSY;
        break;
    default: abort();
    }
    *used = KB2_FILESYSTEM_RESPONSE_SIZE + reply->data_length;
    return 0;
}

int main(void)
{
    int expected[] = {0, -ENOENT, -EIO, -EPROTO, -EIO, -EBUSY, -ENODEV};
    for (size_t i = 0; i < sizeof payload; ++i) payload[i] = i;
    for (scenario = SUCCESS; scenario <= START_ERROR; ++scenario) {
        unsigned char *image = NULL;
        size_t size = 0;
        struct tracking owner = {0};
        struct ph_vfs reader = {.context = &owner, .generation = 1, .arena = 1024, .call = exchange};
        int result = read_root_file(&reader, &image, &size);
        assert(result == expected[scenario]);
        assert(owner.unregistered == (scenario == SUCCESS || scenario == UNREGISTER_ERROR));
        assert(owner.closed == (scenario != MISSING && scenario != START_ERROR));
        if (scenario == SUCCESS) assert(size == sizeof payload && !memcmp(payload, image, size));
        else assert(!image && !size);
        free(image);
    }
    puts("PASS rootfs exec reader, short replies, read errors and close");
}
