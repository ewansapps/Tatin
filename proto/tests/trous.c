/* Bibliothèque chargée alors que l'espace d'adresses au-dessus du cache dyld est plein : Linux ne doit pas la placer dans
 * un trou du cache (loader/dsc.c), où dyld ne la retrouverait pas. C'était un plantage rare de WindowServer. */
extern void *dlopen(const char *, int), *dlsym(void *, const char *), *mmap(void *, unsigned long, int, int, int, long);
extern int printf(const char *, ...);
extern const void *dyld_image_header_containing_address(const void *);
static int haut(void *p) { return (unsigned long)p >= 0x7ff800000000ul && (unsigned long)p < 0x7fffffffffff; }
int main(void)
{
    void *p = 0;
    for (int k = 0; k < 8 * 64; k++) p = mmap(0, 16ul << 20, 0, 0x1002, -1, 0);
    for (int k = 0; k < 60000; k++) { p = mmap(0, 32768, 0, 0x1002, -1, 0); if (!haut(p)) break; }
    void *d = dlopen("/usr/lib/libobjc-trampolines.dylib", 2 | 4 | 0x100), *s = d ? dlsym(d, "_objc_blockTrampolineImpl") : 0;
    int ok = s && dyld_image_header_containing_address(s);
    printf("trous : %s (%p)\n", ok ? "ok" : "bibliothèque introuvable", s);
    return !ok;
}
