/* Liste un dossier par CFURLEnumerator : enumere CHEMIN [options] */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
typedef const void *ref;
ref CFURLCreateFromFileSystemRepresentation(ref, const char *, long, unsigned char);
ref CFURLEnumeratorCreateForDirectoryURL(ref, ref url, unsigned long opt, ref keys);
long CFURLEnumeratorGetNextURL(ref, ref *url, ref *err);
void CFShow(ref);
ref CFURLCreateFileReferenceURL(ref, ref, ref *);
int main(int argc, char **argv)
{
    setvbuf(stdout, NULL, _IONBF, 0);
    const char *p = argc > 1 ? argv[1] : "/Users";
    ref u = CFURLCreateFromFileSystemRepresentation(0, p, (long)strlen(p), 1), err = 0;
    if (argc > 3) { u = CFURLCreateFileReferenceURL(0, u, &err); printf("référence %d\n", u != 0); if (err) CFShow(err); }
    ref e = CFURLEnumeratorCreateForDirectoryURL(0, u, argc > 2 ? strtoul(argv[2], 0, 0) : 0, 0);
    long r, n = 0;
    ref x;
    while ((r = CFURLEnumeratorGetNextURL(e, &x, &err)) != 2 && n++ < 50) {
        printf("%ld : ", r);
        fflush(stdout);
        CFShow(r == 1 ? x : err);
    }
    printf("fin : %ld éléments\n", n);
    return 0;
}
