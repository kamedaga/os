#pragma once
#include "jobs.h"
#include "../../../kobox2/linux-sandbox/kobox/boot/pty_service.h"

/* Supervisor 内の devpts 番号を termd の端点に対応付ける。
 * master/slave の読み書きや行規律は kobox2 が処理する。 */
struct terminal {
    struct terminal *next;
    struct tty_file *files;
    int number;
    int master, slave, notifications;
    uint64_t master_event, signal_event;
    int sid, foreground;
    unsigned uid, gid, mode;
    char label[FILE_CONTEXT_BYTES];
    unsigned slave_opens;
    bool external_master;
    bool locked, last_slave_closed;
};

struct tty_file {
    struct tty_file *next;
    struct terminal *tty;
    uint64_t key[2];
    int lease;
    uint64_t close_event;
    int access;
    bool master;
};

/* PID/TID やタイマーと独立したイベント番号。番号を使い回さないことで
 * 同一バッチ内に残った閉鎖済み端末の通知を識別する。 */
#define TTY_EVENT (UINT64_C(1) << 61)

struct capsule_spec;
int grant_stdio(struct capsule_spec *, bool terminal, bool linux_input);

int pty_initial(struct jobs *, const struct file_credentials *);
struct terminal *pty_controlling(struct jobs *, int sid);
bool pty_has_master(const struct terminal *);
struct tty_file *pty_file(struct jobs *, const uint64_t key[2]);
struct terminal *pty_path(struct jobs *, int sid, int number);
int pty_next(struct jobs *, int start);
int pty_open(struct jobs *, const struct file_credentials *, int sid,
             const struct lprs_tty *, struct lprs_response *, struct pacha_message *);
void pty_event(struct jobs *, uint64_t cookie);
void tty_signal_group(struct jobs *, const struct terminal *, int signal);
void tty_changed(struct jobs *);
void tty_hangup(struct jobs *, struct terminal *);

int terminal_stops_output(const struct terminal *);
int terminal_bind(struct terminal *);
int terminal_access(const struct terminal *, const struct file_credentials *, const char *);
int terminal_metadata(struct terminal *, const struct file_credentials *,
                      const struct lprs_tty *, struct lprs_response *);
int terminal_request(struct tty_file *, const struct file_credentials *,
                     const struct lprs_tty_io *, struct term_reply *);
int terminal_label(struct terminal *, const struct file_credentials *,
                   bool set, const struct pacha_message *);
