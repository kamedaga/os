#include <personality/linux_signal.h>
#include "console.h"
#include "guest-memory.h"

static HANDLE console_handle, settings_event;
static DWORD console_mode;

static void echo_input(HANDLE output, const wchar_t *text, DWORD size)
{
    if (output == INVALID_HANDLE_VALUE || !win7_console_output_lock()) return;
    DWORD wrote;
    WriteConsoleW(output, text, size, &wrote, NULL);
    win7_console_output_unlock();
}

static bool write_console_newline(HANDLE output, uint32_t flags)
{
    DWORD wrote;
    if (flags & WIN7_ONLCR) return WriteFile(output, "\r\n", 2, &wrote, NULL) && wrote == 2;
    CONSOLE_SCREEN_BUFFER_INFO before, after;
    if (!GetConsoleScreenBufferInfo(output, &before) ||
        !WriteFile(output, "\n", 1, &wrote, NULL) || wrote != 1 ||
        !GetConsoleScreenBufferInfo(output, &after)) return false;
    SHORT column = (flags & WIN7_ONLRET) ? 0 : before.dwCursorPosition.X;
    if (after.dwCursorPosition.X == column) return true;
    after.dwCursorPosition.X = column;
    return SetConsoleCursorPosition(output, after.dwCursorPosition) != 0;
}

int64_t win7_console_write(HANDLE output, const char *bytes, DWORD size)
{
    if (!win7_guest_memory(bytes, size, false)) return -14;
    struct win7_termios settings;
    win7_console_settings(&settings, false);
    int result = win7_console_check_write(settings.local);
    if (result) return result;
    if (!win7_console_output_lock()) return -5;
    uint32_t flags = (settings.output & WIN7_OPOST) ? settings.output : 0;
    DWORD consumed = 0;
    while (consumed < size) {
        char ch = bytes[consumed];
        if (ch == '\r' && (flags & WIN7_ONOCR)) {
            CONSOLE_SCREEN_BUFFER_INFO info;
            if (!GetConsoleScreenBufferInfo(output, &info)) break;
            if (!info.dwCursorPosition.X) {
                ++consumed;
                continue;
            }
        }
        if (ch == '\n' || (ch == '\r' && (flags & WIN7_OCRNL))) {
            uint32_t newline = ch == '\r' ? flags & ~WIN7_ONLCR : flags;
            if (!write_console_newline(output, newline)) break;
            ++consumed;
            continue;
        }
        DWORD end = consumed + 1;
        while (end < size && bytes[end] != '\n' &&
               (bytes[end] != '\r' || !(flags & (WIN7_ONOCR | WIN7_OCRNL)))) ++end;
        DWORD wrote;
        if (!WriteFile(output, bytes + consumed, end - consumed, &wrote, NULL) || !wrote) break;
        consumed += wrote;
        if (consumed != end) break;
    }
    win7_console_output_unlock();
    return consumed ? (int64_t)consumed : -5;
}

static void submit_line(const wchar_t *line, unsigned used, bool canonical, unsigned epoch)
{
    char utf8[4096];
    if (!used) {
        win7_console_submit(NULL, 0, canonical, epoch);
        return;
    }
    int count = WideCharToMultiByte(CP_UTF8, 0, line, used, utf8, sizeof(utf8), NULL, NULL);
    if (count) win7_console_submit(utf8, count, canonical, epoch);
}

static bool control_key(const struct win7_termios *settings, unsigned index, wchar_t ch)
{
    return settings->cc[index] && settings->cc[index] == ch;
}

static void echo_key(HANDLE output, wchar_t ch, const struct win7_termios *settings)
{
    if (ch == L'\n') {
        if (settings->local & (WIN7_ECHO | WIN7_ECHONL)) echo_input(output, L"\r\n", 2);
    } else if (settings->local & WIN7_ECHO) {
        if ((settings->local & WIN7_ECHOCTL) && ((ch < 32 && ch != L'\t') || ch == 127)) {
            wchar_t caret[] = {L'^', ch == 127 ? L'?' : ch + 64};
            echo_input(output, caret, 2);
        } else echo_input(output, &ch, 1);
    }
}

static DWORD WINAPI console_input(void *opaque)
{
    HANDLE input = opaque;
    HANDLE output = CreateFileW(L"CONOUT$", GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE,
                                NULL, OPEN_EXISTING, 0, NULL);
    HANDLE events[] = {settings_event, input};
    wchar_t line[1024];
    unsigned used = 0;
    struct win7_termios settings;
    unsigned epoch = win7_console_settings(&settings, true);
    for (;;) {
        DWORD event = WaitForMultipleObjects(2, events, FALSE, INFINITE);
        if (event == WAIT_FAILED) break;
        bool canonical = (settings.local & WIN7_ICANON) != 0;
        INPUT_RECORD record;
        DWORD got = 0;
        unsigned previous_epoch = epoch;
        if (event == WAIT_OBJECT_0) epoch = win7_console_settings(&settings, true);
        else if (!win7_console_read_record(input, &record, &got, &settings, &epoch)) break;
        if (epoch != previous_epoch) used = 0;
        else if (used && canonical && !(settings.local & WIN7_ICANON)) {
            submit_line(line, used, false, epoch);
            used = 0;
        }
        if (!got || record.EventType != KEY_EVENT || !record.Event.KeyEvent.bKeyDown) continue;
        canonical = (settings.local & WIN7_ICANON) != 0;
        const KEY_EVENT_RECORD *key = &record.Event.KeyEvent;
        wchar_t ch = key->uChar.UnicodeChar;
        if (!ch && (key->dwControlKeyState & (LEFT_CTRL_PRESSED | RIGHT_CTRL_PRESSED)) &&
            key->wVirtualKeyCode >= 'A' && key->wVirtualKeyCode <= 'Z')
            ch = key->wVirtualKeyCode - 'A' + 1;
        if (!ch && key->wVirtualKeyCode != VK_SPACE) continue;
        if (ch == L'\r') {
            if (settings.input & WIN7_IGNCR) continue;
            if (settings.input & WIN7_ICRNL) ch = L'\n';
        } else if (ch == L'\n' && (settings.input & WIN7_INLCR)) ch = L'\r';

        unsigned signal = control_key(&settings, WIN7_VINTR, ch) ? 2 :
                          control_key(&settings, WIN7_VQUIT, ch) ? 3 :
                          control_key(&settings, WIN7_VSUSP, ch) ? LPR_LINUX_SIGTSTP : 0;
        if ((settings.local & WIN7_ISIG) && signal) {
            echo_key(output, ch, &settings);
            if (settings.local & WIN7_ECHO) echo_input(output, L"\r\n", 2);
            if (!(settings.local & WIN7_NOFLSH)) used = 0;
            win7_console_signal(signal);
            continue;
        }
        for (unsigned repeats = key->wRepeatCount; repeats; --repeats) {
            if (canonical && control_key(&settings, WIN7_VEOF, ch)) {
                submit_line(line, used, true, epoch);
                used = 0;
            } else if (canonical && (control_key(&settings, WIN7_VERASE, ch) ||
                                     control_key(&settings, WIN7_VKILL, ch))) {
                bool kill_line = control_key(&settings, WIN7_VKILL, ch);
                unsigned erase = kill_line ? used : 1;
                while (used && erase--) {
                    wchar_t tail = line[--used];
                    if (tail >= 0xdc00 && tail <= 0xdfff && used && line[used - 1] >= 0xd800 &&
                        line[used - 1] <= 0xdbff) --used;
                    if ((settings.local & (WIN7_ECHO | WIN7_ECHOE)) == (WIN7_ECHO | WIN7_ECHOE))
                        echo_input(output, L"\b \b", 3);
                }
                if (kill_line && (settings.local & (WIN7_ECHO | WIN7_ECHOK)) ==
                                     (WIN7_ECHO | WIN7_ECHOK)) echo_input(output, L"\r\n", 2);
            } else if (canonical && (ch == L'\n' || control_key(&settings, WIN7_VEOL, ch) ||
                                     control_key(&settings, WIN7_VEOL2, ch))) {
                echo_key(output, ch, &settings);
                line[used++] = ch;
                submit_line(line, used, true, epoch);
                used = 0;
            } else if (used < sizeof(line) / sizeof(*line) - 1) {
                echo_key(output, ch, &settings);
                line[used++] = ch;
                if (!canonical && !(ch >= 0xd800 && ch <= 0xdbff)) {
                    submit_line(line, used, false, epoch);
                    used = 0;
                }
            }
        }
    }
    win7_console_submit(NULL, 0, true, epoch);
    if (output != INVALID_HANDLE_VALUE) CloseHandle(output);
    return 0;
}

bool win7_console_start(DWORD mode, HANDLE settings_changed)
{
    console_handle = GetStdHandle(STD_INPUT_HANDLE);
    console_mode = mode;
    settings_event = settings_changed;
    /* Deliver control characters to the guest terminal and keep CMD from
       seeing a duplicate Ctrl+C while its batch file is waiting for LPR. */
    if (!SetConsoleMode(console_handle, mode & ~ENABLE_PROCESSED_INPUT)) return false;
    HANDLE thread = CreateThread(NULL, 0, console_input, console_handle, 0, NULL);
    if (!thread) {
        win7_console_stop();
        return false;
    }
    CloseHandle(thread);
    return true;
}

void win7_console_stop(void)
{
    SetConsoleMode(console_handle, console_mode);
}
