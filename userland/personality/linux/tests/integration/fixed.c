#include <unistd.h>

/* 二度目も同じ固定番地を要求する。 */
int main(int argc, char **argv)
{
    (void)argv;
    if (argc == 1) {
        execl("/bin/fixed", "fixed", "again", NULL);
        return 1;
    }
    return argc == 2 ? 0 : 2;
}
