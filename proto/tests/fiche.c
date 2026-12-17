/* Fiche LaunchServices d'une application : fiche IDENTIFIANT */
#include <stdio.h>
#include <dlfcn.h>
typedef void *id;
int main(int argc, char **argv)
{
    void *all = (void *)-2;
    dlopen("/System/Library/Frameworks/CoreServices.framework/CoreServices", 1);
    id (*cls)(const char *) = dlsym(all, "objc_getClass");
    void *(*sel)(const char *) = dlsym(all, "sel_registerName");
    void *ms = dlsym(all, "objc_msgSend");
    id (*str)(void *, const char *, unsigned) = dlsym(all, "CFStringCreateWithCString");
    void (*show)(id) = dlsym(all, "CFShow");
    id err = 0, r = ((id (*)(id, void *))ms)(cls("LSApplicationRecord"), sel("alloc"));
    r = ((id (*)(id, void *, id, char, id *))ms)(r, sel("initWithBundleIdentifier:allowPlaceholder:error:"),
                                                 str(0, argc > 1 ? argv[1] : "com.apple.Notes", 0x08000100), 0, &err);
    if (!r) { printf("absente\n"); if (err) show(err); return 1; }
    static const char *const q[] = {"isLaunchProhibited", "isLaunchDisabled"};
    for (int i = 0; i < 2; i++) printf("%s = %d\n", q[i], ((char (*)(id, void *))ms)(r, sel(q[i])));
    id v = ((id (*)(id, void *))ms)(r, sel("minimumSystemVersion"));
    if (v) show(v);
    return 0;
}
