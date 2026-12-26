#include "../../src/runtime.h"
#include "../../../../filed/include/filed/direct.h"
#include <stdio.h>

int __real_file_direct_call_split(struct file_direct *, const void *, size_t,
                                  kb2_fs_response_t *, void *, size_t, size_t *);

/* 実際に返信まで進んだことを観測する。通常のIPCへのフォールバックだけでは
 * Direct Queueの試験を通さない。 */
int __wrap_file_direct_call_split(struct file_direct *lane, const void *request, size_t length,
                                  kb2_fs_response_t *reply, void *data, size_t capacity, size_t *used)
{
    static int announced;
    int rc = __real_file_direct_call_split(lane, request, length, reply, data, capacity, used);
    if (!rc && !announced) {
        announced = 1;
        fprintf(stderr, "lpr: Direct Queue reply received pid=%d uid=%u\n",
                process_id(), current_credentials()->user.real);
    }
    return rc;
}
