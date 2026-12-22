#include "shell.h"

static void send_line(struct shell s, const char *line)
{
    CHECK(write(s.writer, line, strlen(line)) == (ssize_t)strlen(line));
}

int main(void)
{
    struct shell a = start("shell"), b = start("admin");
    CHECK(a.id != b.id);
    await(a, SESSION_RUNNING);
    await(b, SESSION_RUNNING);
    send_line(b, "value=beta\n");
    send_line(a, "value=alpha; echo $value:pid=$$; /bin/check --first; echo status=$?; /bin/semantics; /bin/runtime; /bin/pseudofs; /bin/unix; /bin/compat; exit 0\n");
    await(a, PACHA_CLOSED);
    await(b, SESSION_RUNNING);
    send_line(b, "echo $value:pid=$$; /bin/check --first; echo status=$?; /bin/semantics; /bin/runtime; /bin/pseudofs; /bin/unix; /bin/compat; exit 0\n");
    await(b, PACHA_CLOSED);
    CHECK(!pacha_sys_fd_close(a.writer));
    CHECK(!pacha_sys_fd_close(b.writer));
    CHECK(!capsule_ready());
    pacha_sys_wait_sleep((struct pacha_value){PACHA_FOREVER});
    return 1;
}
