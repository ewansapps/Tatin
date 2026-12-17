/* Pièces jointes groupées d'une IOSurface (mode alpha, matrice YCbCr…) : écrites par
 * l'appel noyau, relues par IOSurfaceGetBulkAttachments dans la page partagée (+0x34).
 * Sans elles, une image HEIC à alpha non prémultiplié (nuages de Météo) est dessinée
 * comme si elle l'était : des carrés blancs. */
typedef unsigned long size_t; typedef unsigned int u32; typedef unsigned char u8;
extern void *dlopen(const char *, int), *dlsym(void *, const char *); extern int printf(const char *, ...);
#define F(t, n) t (*n)() = (t (*)())dlsym(h, #n)
int main(void)
{
    dlopen("/System/Library/Frameworks/IOSurface.framework/IOSurface", 2); dlopen("/System/Library/Frameworks/CoreFoundation.framework/CoreFoundation", 2);
    void *h = (void *)-2;
    F(void *, CFDictionaryCreate); F(void *, CFNumberCreate); F(void *, IOSurfaceCreate);
    F(int, IOSurfaceGetBulkAttachments); F(int, IOSurfaceSetBulkAttachments2);
    void *kc = dlsym(h, "kCFTypeDictionaryKeyCallBacks"), *vc = dlsym(h, "kCFTypeDictionaryValueCallBacks");
    int n[] = {64, 64, 4}; void *N[3]; for (int i = 0; i < 3; i++) N[i] = CFNumberCreate(0L, 9L, &n[i]);
    void *k[] = {*(void **)dlsym(h, "kIOSurfaceWidth"), *(void **)dlsym(h, "kIOSurfaceHeight"), *(void **)dlsym(h, "kIOSurfaceBytesPerElement")};
    void *s = IOSurfaceCreate(CFDictionaryCreate(0L, k, N, 3L, kc, vc));
    u8 b[160] = {0};
    size_t len = 132;
    int r1 = IOSurfaceGetBulkAttachments(s, b, &len);
    b[100] = 1; /* mode alpha : droit (non prémultiplié) */
    int r2 = IOSurfaceSetBulkAttachments2(s, b, 132L, 0x4000L);
    for (int i = 0; i < 160; i++) b[i] = 0;
    len = 132;
    int r3 = IOSurfaceGetBulkAttachments(s, b, &len);
    printf("lecture %d, écriture %d, relecture %d : mode alpha %d\n", r1, r2, r3, b[100]);
    if (!r1 && !r2 && !r3 && b[100] == 1) printf("surfacebulk : ok\n");
    return 0;
}
