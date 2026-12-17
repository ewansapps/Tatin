/* Premier test : n'utilise que libSystem (printf via libc d'Apple). */
#include <stdio.h>
#include <unistd.h>

int main(int argc, char **argv)
{
    printf("Bonjour depuis macOS ! (pid %d, %d argument(s))\n", getpid(), argc);
    for (int i = 0; i < argc; i++)
        printf("  argv[%d] = %s\n", i, argv[i]);
    return 0;
}
