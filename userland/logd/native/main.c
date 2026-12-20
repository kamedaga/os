#include "start.h"

/* 最初のログ窓口。送信者にはログ全体を読む権限も電源操作権も渡さない。
 * 記録が確定したバイト数を返すため、送信側はサービスの起動も確認できる。 */
_Noreturn void _start(int endpoint)
{
    struct pacha_receive receive = {PACHA_IPC_BYTES, 0, PACHA_FOREVER};
    LOG_TEXT("logd online\n");
    for (;;) {
        struct pacha_delivery d;
        int rc = call(PACHA_SYS_IPC, PACHA_IPC_RECEIVE, endpoint, IN(receive), OUT(d));
        if (rc)
            stop(rc);
        int64_t n = log_bytes(d.message.data, d.message.size);
        if (d.reply >= 0) {
            struct pacha_message reply = {.size = 1, .data = {n < 0 ? 0 : (uint8_t)n}};
            if (call(PACHA_SYS_IPC, PACHA_IPC_REPLY, d.reply, IN(reply), EMPTY))
                close_fd(d.reply);
        }
    }
}
