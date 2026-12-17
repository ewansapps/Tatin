/* Jetons d'extension de bac à sable : délivrés non vides, et acceptés */
#include <stdio.h>
#include <string.h>
#include <dlfcn.h>
int main(void)
{
    char *(*issue)(const char *, const char *, unsigned) = dlsym((void *)-2, "sandbox_extension_issue_file");
    long (*consume)(const char *) = dlsym((void *)-2, "sandbox_extension_consume");
    int (*release)(long) = dlsym((void *)-2, "sandbox_extension_release");
    if (!issue || !consume || !release) { printf("symboles absents\n"); return 1; }
    char *t = issue("com.apple.app-sandbox.read-write", "/Users/mac/Documents/x.rtf", 0);
    printf("jeton « %s »\n", t ? t : "(nul)");
    long h = t ? consume(t) : -1;
    printf("consommé %ld, rendu %d\n", h, release(h));
    printf("jeton : %s\n", t && strlen(t) > 8 && h >= 0 ? "ok" : "échec");
    return !(t && strlen(t) > 8 && h >= 0);
}
