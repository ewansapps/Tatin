/* IOSurface à plans ('420f') : accesseurs par plan (aussi pour observer le résultat du noyau, OPENMAC_IOSURF_SURCHARGE). */
typedef unsigned long size_t; typedef unsigned int u32;
extern void *dlopen(const char *, int), *dlsym(void *, const char *); extern int printf(const char *, ...);
#define F(t, n) t (*n)() = (t (*)())dlsym(h, #n)
int main(void)
{
    void *h = dlopen("/System/Library/Frameworks/IOSurface.framework/IOSurface", 2); dlopen("/System/Library/Frameworks/CoreFoundation.framework/CoreFoundation", 2);
    h = (void *)-2; /* RTLD_DEFAULT */
    F(void *, CFDictionaryCreate); F(void *, CFNumberCreate); F(void *, CFArrayCreate); F(void *, IOSurfaceCreate);
    void *kc = dlsym(h, "kCFTypeDictionaryKeyCallBacks"), *vc = dlsym(h, "kCFTypeDictionaryValueCallBacks"), *ac = dlsym(h, "kCFTypeArrayCallBacks");
#define K(n) (*(void **)dlsym(h, "kIOSurface" n))
    int n[] = {128, 64, 32, 1, 2, 0x34323066, 256};
    void *N[7]; for (int i = 0; i < 7; i++) N[i] = CFNumberCreate(0L, 9L, &n[i]);
    void *k1[] = {K("PlaneWidth"), K("PlaneHeight"), K("PlaneBytesPerElement"), K("PlaneBytesPerRow")};
    void *a[] = {N[0], N[1], N[3], N[6]}, *b[] = {N[1], N[2], N[4], N[6]};
    void *pl[] = {CFDictionaryCreate(0L, k1, a, 4L, kc, vc), CFDictionaryCreate(0L, k1, b, 4L, kc, vc)};
    void *k2[] = {K("Width"), K("Height"), K("PixelFormat"), K("PlaneInfo")}, *v2[] = {N[0], N[1], N[5], CFArrayCreate(0L, pl, 2L, ac)};
    void *s = IOSurfaceCreate(CFDictionaryCreate(0L, k2, v2, 4L, kc, vc));
    if (!s) { printf("IOSurfaceCreate : échec\n"); return 1; }
    const char *f[] = {"WidthOfPlane", "HeightOfPlane", "BytesPerRowOfPlane", "BytesPerElementOfPlane", "ElementWidthOfPlane", "ElementHeightOfPlane", "OffsetOfPlane", "SizeOfPlane", "BaseAddressOfPlane", "NumberOfComponentsOfPlane"};
    char nom[80]; size_t ok = 0, base = 0;
    size_t (*pc)() = (size_t (*)())dlsym(h, "IOSurfaceGetPlaneCount"), (*ga)() = (size_t (*)())dlsym(h, "IOSurfaceGetBaseAddress");
    base = ga(s); printf("plans %lu base %#lx\n", pc(s), base);
    for (int i = 0; i < 10; i++) {
        const char *p = "IOSurfaceGet"; int j = 0; while (*p) nom[j++] = *p++; p = f[i]; while (*p) nom[j++] = *p++; nom[j] = 0;
        size_t (*g)() = (size_t (*)())dlsym(h, nom);
        if (!g) { printf("%s absent\n", nom); continue; }
        size_t x = g(s, 0L), y = g(s, 1L), z = pc(s) > 2 ? g(s, 2L) : 0;
        printf("%-26s %#lx %#lx %#lx\n", f[i], x, y, z);
        if (i == 0) ok += x == 128 && y == 64;
        if (i == 2) ok += x == 256 && y == 256;
        if (i == 8) ok += y - x == 256 * 64;
    }
    if (ok == 3) printf("surfaceplans : ok\n");
    return 0;
}
