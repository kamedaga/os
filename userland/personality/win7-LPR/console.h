#ifndef WIN7_LPR_CONSOLE_H
#define WIN7_LPR_CONSOLE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <windows.h>

struct win7_termios {
    uint32_t input, output, control, local;
    unsigned char line, cc[19];
};
_Static_assert(sizeof(struct win7_termios) == 36, "Linux x86-64 TCGETS layout");

enum { WIN7_ISIG = 1, WIN7_ICANON = 2, WIN7_ECHO = 8, WIN7_ECHOE = 16,
       WIN7_ECHOK = 32, WIN7_ECHONL = 64, WIN7_NOFLSH = 128, WIN7_TOSTOP = 256, WIN7_ECHOCTL = 512 };
enum { WIN7_OPOST = 1, WIN7_ONLCR = 4, WIN7_OCRNL = 8, WIN7_ONOCR = 16, WIN7_ONLRET = 32 };
enum { WIN7_INLCR = 64, WIN7_IGNCR = 128, WIN7_ICRNL = 256 };
enum { WIN7_VINTR, WIN7_VQUIT, WIN7_VERASE, WIN7_VKILL, WIN7_VEOF, WIN7_VTIME, WIN7_VMIN,
       WIN7_VSUSP = 10, WIN7_VEOL, WIN7_VEOL2 = 16 };

bool win7_console_start(DWORD mode, HANDLE settings_changed);
void win7_console_stop(void);
bool win7_console_output_lock(void);
void win7_console_output_unlock(void);
int win7_console_check_write(uint32_t local);
int64_t win7_console_write(HANDLE output, const char *bytes, DWORD size);

unsigned win7_console_settings(struct win7_termios *settings, bool acknowledge);
bool win7_console_read_record(HANDLE input, INPUT_RECORD *record, DWORD *count,
                              struct win7_termios *settings, unsigned *epoch);
int win7_console_set_settings(const struct win7_termios *settings, bool flush);
void win7_console_submit(const char *bytes, size_t size, bool canonical, unsigned epoch);
void win7_console_signal(unsigned signal);

#endif
