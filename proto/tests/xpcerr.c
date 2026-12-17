#include <stdio.h>
extern const char *xpc_strerror(int);
int main(void)
{
    for (int e = 107; e <= 125; e++) printf("%d : %s\n", e, xpc_strerror(e));
    return 0;
}
