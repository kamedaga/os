#include <stddef.h>

/* 初期スタックの構造体初期化でコンパイラが呼ぶ。ここではまだlibcを使えない。 */
void *memset(void *p, int value, size_t length)
{
    unsigned char *dest = p;
    for (size_t i = 0; i < length; ++i) dest[i] = (unsigned char)value;
    return p;
}
