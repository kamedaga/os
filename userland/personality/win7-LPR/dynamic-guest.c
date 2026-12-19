#include <unistd.h>

extern int shared_value(void);

int main(void)
{
    if (shared_value() != 42 || shared_value() != 43) return 1;
    static const char message[] = "dynamic ELF and shared TLS passed\n";
    return write(1, message, sizeof(message) - 1) == sizeof(message) - 1 ? 0 : 2;
}
