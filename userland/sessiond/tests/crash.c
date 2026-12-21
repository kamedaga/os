#include <pacha/native.h>
#include <stdlib.h>

/* 試験用ELFだけで、Supervisorから準備通知を受けた瞬間に管理者を落とす。
 * PID 1 と未登録の子が既に動いており、sessiondの終了処理は一切走らない。 */
int64_t __wrap_pacha_sys_io_read(int fd, struct pacha_list input)
{
    (void)fd;
    (void)input;
    _Exit(71);
}
