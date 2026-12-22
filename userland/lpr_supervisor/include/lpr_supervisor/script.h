#pragma once

#include <errno.h>
#include <string.h>

/* LPR が組み立てる argv と Supervisor の再検査で同じ先頭行を使う。
 * option は途中に空白があっても一つの引数として扱う。 */
struct script_line {
    char text[257];
    char *program;
    char *option;
};

static inline int parse_script(struct script_line *line, const void *bytes, size_t size)
{
    size_t limit = sizeof line->text - 1;
    size_t length = size < limit ? size : limit;
    if (length < 2 || memcmp(bytes, "#!", 2)) {
        return -ENOEXEC;
    }
    memcpy(line->text, bytes, length);
    line->text[length] = 0;

    char *begin = line->text + 2;
    char *end = begin + strcspn(begin, "\n");
    char *program = begin + strspn(begin, " \t");
    if (program >= end) {
        return -ENOEXEC;
    }
    if (end == line->text + limit && program + strcspn(program, " \t") == end) {
        return -ENOEXEC;
    }
    while (end > program && (end[-1] == ' ' || end[-1] == '\t')) {
        --end;
    }
    *end = 0;

    char *option = program + strcspn(program, " \t");
    if (*option) {
        *option++ = 0;
        option += strspn(option, " \t");
    }
    line->program = program;
    line->option = option;
    return 0;
}
