/* Compteur d'utilisation d'une IOSurface (IsInUse : les réserves de tampons vidéo ne recyclent que les surfaces libres). */
typedef unsigned long size_t; typedef unsigned int u32;
extern void *dlopen(const char *, int), *dlsym(void *, const char *); extern int printf(const char *, ...); extern char *getenv(const char *);
#define F(t, n) t (*n)() = (t (*)())dlsym(h, #n)
int main(void)
{
    dlopen("/System/Library/Frameworks/IOSurface.framework/IOSurface", 2); dlopen("/System/Library/Frameworks/CoreFoundation.framework/CoreFoundation", 2);
    void *h = (void *)-2;
    F(void *, CFDictionaryCreate); F(void *, CFNumberCreate); F(void *, IOSurfaceCreate); F(void *, IOSurfaceGetBaseAddress); F(void *, IOSurfaceLookup); F(u32, IOSurfaceGetID);
    F(int, IOSurfaceIsInUse); F(int, IOSurfaceGetUseCount); F(void, IOSurfaceIncrementUseCount); F(void, IOSurfaceDecrementUseCount);
    void *kc = dlsym(h, "kCFTypeDictionaryKeyCallBacks"), *vc = dlsym(h, "kCFTypeDictionaryValueCallBacks");
    int n[] = {64, 64, 4}; void *N[3]; for (int i = 0; i < 3; i++) N[i] = CFNumberCreate(0L, 9L, &n[i]);
    void *k[] = {*(void **)dlsym(h, "kIOSurfaceWidth"), *(void **)dlsym(h, "kIOSurfaceHeight"), *(void **)dlsym(h, "kIOSurfaceBytesPerElement")};
    void *s = IOSurfaceCreate(CFDictionaryCreate(0L, k, N, 3L, kc, vc));
    if (getenv("PAGE_MOTIF")) { /* page partagée juste avant les pixels */
        u32 *p = (u32 *)((char *)IOSurfaceGetBaseAddress(s) - 4096);
        for (int i = 0; i < 1024; i++) {
            u32 v = p[i]; int u = IOSurfaceIsInUse(s); p[i] = 1;
            if (IOSurfaceIsInUse(s) != u) printf("compteur lu à +%#x\n", i * 4);
            p[i] = v;
        }
        return 0;
    }
    int a = IOSurfaceIsInUse(s);
    printf("-- +1\n"); IOSurfaceIncrementUseCount(s); int b = IOSurfaceIsInUse(s), c = IOSurfaceGetUseCount(s);
    printf("-- -1\n"); IOSurfaceDecrementUseCount(s); int d = IOSurfaceIsInUse(s);
    printf("usage %d, %d (compte %d), %d\n", a, b, c, d);
    if (!a && b && !d) printf("surfaceusage : ok\n");
    return 0;
}
