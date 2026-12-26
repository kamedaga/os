/* SPDX-License-Identifier: MIT */
#pragma once
#include <stdint.h>

/* Linux x86-64 arguments that always hold pointers or NULL, bit i for argument i.
 * Each runtime checks conditional arguments and nested pointers separately. */
#define P(...) (0 __VA_OPT__(| lpr_isolation_bits(__VA_ARGS__)))
#define lpr_isolation_bits(...) LPR_ISOLATION_BITS_N(__VA_ARGS__, 6, 5, 4, 3, 2, 1)(__VA_ARGS__)
#define LPR_ISOLATION_BITS_N(_1, _2, _3, _4, _5, _6, n, ...) LPR_ISOLATION_BITS_##n
#define LPR_ISOLATION_BITS_1(a) (1u << (a))
#define LPR_ISOLATION_BITS_2(a, b) (1u << (a) | 1u << (b))
#define LPR_ISOLATION_BITS_3(a, b, c) (1u << (a) | 1u << (b) | 1u << (c))
#define LPR_ISOLATION_BITS_4(a, b, c, d) (1u << (a) | 1u << (b) | 1u << (c) | 1u << (d))
#define LPR_ISOLATION_BITS_5(a, b, c, d, e) \
    (1u << (a) | 1u << (b) | 1u << (c) | 1u << (d) | 1u << (e))
static const uint8_t pointer_args[440] = {
    [0] = P(1), [1] = P(1), [2] = P(0), [4] = P(0, 1), [5] = P(1), [6] = P(0, 1),
    [7] = P(0), [13] = P(1, 2), [14] = P(1, 2), [17] = P(1), [18] = P(1),
    [19] = P(1), [20] = P(1), [21] = P(0), [22] = P(0), [23] = P(1, 2, 3, 4),
    [35] = P(0, 1), [36] = P(1), [38] = P(1, 2), [42] = P(1), [43] = P(1, 2),
    [44] = P(1, 4), [45] = P(1, 4, 5), [46] = P(1), [47] = P(1), [49] = P(1),
    [51] = P(1, 2), [52] = P(1, 2), [53] = P(3), [54] = P(3), [55] = P(3, 4),
    [59] = P(0, 1, 2), [61] = P(1, 3), [63] = P(0), [79] = P(0), [80] = P(0),
    [82] = P(0, 1), [83] = P(0), [84] = P(0), [85] = P(0), [86] = P(0, 1), [87] = P(0),
    [88] = P(0, 1), [89] = P(0, 1), [90] = P(0), [92] = P(0), [94] = P(0),
    [96] = P(0, 1), [97] = P(1), [98] = P(1), [115] = P(1), [116] = P(1), [118] = P(0, 1, 2),
    [120] = P(0, 1, 2), [125] = P(0, 1), [126] = P(0, 1), [127] = P(0),
    [128] = P(0, 1, 2), [130] = P(0), [131] = P(0, 1), [137] = P(0, 1),
    [138] = P(1), [142] = P(1), [143] = P(1), [144] = P(2), [160] = P(1),
    [165] = P(0, 1, 2, 4), [188] = P(0, 1, 2), [189] = P(0, 1, 2), [190] = P(1, 2),
    [191] = P(0, 1, 2), [192] = P(0, 1, 2), [193] = P(1, 2), [194] = P(0, 1),
    [195] = P(0, 1), [196] = P(1), [197] = P(0, 1), [198] = P(0, 1), [199] = P(1),
    [201] = P(0), [202] = P(0), [204] = P(2), [217] = P(1), [218] = P(0),
    [228] = P(1), [229] = P(1), [230] = P(2, 3), [232] = P(1), [233] = P(3),
    [247] = P(2, 4), [254] = P(1), [257] = P(1), [258] = P(1), [259] = P(1),
    [260] = P(1), [262] = P(1, 2), [263] = P(1), [264] = P(1, 3), [265] = P(1, 3),
    [266] = P(0, 2), [267] = P(1, 2), [268] = P(1), [269] = P(1),
    [270] = P(1, 2, 3, 4, 5), [271] = P(0, 2, 3), [280] = P(1, 2), [281] = P(1, 4),
    [286] = P(2, 3), [287] = P(1), [288] = P(1, 2), [289] = P(1), [293] = P(0),
    [299] = P(1, 4), [302] = P(2, 3), [307] = P(1), [318] = P(0), [319] = P(0),
    [332] = P(1, 4), [439] = P(1),
};
#undef P
#undef lpr_isolation_bits
#undef LPR_ISOLATION_BITS_N
#undef LPR_ISOLATION_BITS_1
#undef LPR_ISOLATION_BITS_2
#undef LPR_ISOLATION_BITS_3
#undef LPR_ISOLATION_BITS_4
#undef LPR_ISOLATION_BITS_5
