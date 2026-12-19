#ifndef PERSONALITY_LPR_SHEBANG_H
#define PERSONALITY_LPR_SHEBANG_H

#include <stddef.h>

enum { LPR_SHEBANG_PREFIX_BYTES = 256 };

static inline int lpr_shebang_space(unsigned char c)
{
    return c == ' ' || c == '\t';
}

static inline int lpr_parse_shebang(
    const unsigned char *prefix,
    size_t prefix_length,
    char *out_interpreter,
    size_t interpreter_capacity,
    char *out_argument,
    size_t argument_capacity)
{
    if (prefix == NULL || out_interpreter == NULL || interpreter_capacity == 0 ||
        out_argument == NULL || argument_capacity == 0 ||
        prefix_length > LPR_SHEBANG_PREFIX_BYTES)
    {
        return -22;
    }
    out_interpreter[0] = '\0';
    out_argument[0] = '\0';
    if (prefix_length < 2 || prefix[0] != '#' || prefix[1] != '!') {
        return 0;
    }

    size_t line_end = 2;
    while (line_end < prefix_length && prefix[line_end] != '\n' && prefix[line_end] != '\0') {
        ++line_end;
    }
    const int truncated = line_end == LPR_SHEBANG_PREFIX_BYTES;
    if (truncated) --line_end;
    while (line_end > 2 && lpr_shebang_space(prefix[line_end - 1u])) {
        --line_end;
    }

    size_t interpreter_start = 2;
    while (interpreter_start < line_end && lpr_shebang_space(prefix[interpreter_start])) {
        ++interpreter_start;
    }
    if (interpreter_start == line_end) {
        return -8;
    }
    size_t interpreter_end = interpreter_start;
    while (interpreter_end < line_end && !lpr_shebang_space(prefix[interpreter_end])) {
        ++interpreter_end;
    }
    if (truncated && interpreter_end == line_end && !lpr_shebang_space(prefix[line_end]))
        return -8;
    const size_t interpreter_length = interpreter_end - interpreter_start;
    if (interpreter_length + 1u > interpreter_capacity) {
        return -8;
    }
    for (size_t i = 0; i < interpreter_length; ++i) out_interpreter[i] = prefix[interpreter_start + i];
    out_interpreter[interpreter_length] = '\0';

    size_t argument_start = interpreter_end;
    while (argument_start < line_end && lpr_shebang_space(prefix[argument_start])) {
        ++argument_start;
    }
    if (argument_start < line_end) {
        const size_t argument_length = line_end - argument_start;
        if (argument_length + 1u > argument_capacity) {
            out_interpreter[0] = '\0';
            return -8;
        }
        for (size_t i = 0; i < argument_length; ++i) out_argument[i] = prefix[argument_start + i];
        out_argument[argument_length] = '\0';
    }
    return 1;
}

#endif
