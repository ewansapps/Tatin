/* IOSurface : création, verrou, écriture, recherche par identifiant. */
#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include <stddef.h>
#include <stdlib.h>
typedef const void *CFTypeRef, *CFStringRef, *CFDictionaryRef, *CFNumberRef, *CFAllocatorRef;
typedef struct __IOSurface *IOSurfaceRef;
typedef struct { long v; void *a, *b, *c, *d, *e; } CFDictCB;
extern const CFDictCB kCFTypeDictionaryKeyCallBacks, kCFTypeDictionaryValueCallBacks;
extern CFStringRef kIOSurfaceWidth, kIOSurfaceHeight, kIOSurfaceBytesPerElement, kIOSurfacePixelFormat;
CFDictionaryRef CFDictionaryCreate(CFAllocatorRef, const void **, const void **, long, const void *, const void *);
CFNumberRef CFNumberCreate(CFAllocatorRef, long, const void *);
IOSurfaceRef IOSurfaceCreate(CFDictionaryRef);
IOSurfaceRef IOSurfaceLookup(uint32_t);
uint32_t IOSurfaceGetID(IOSurfaceRef), IOSurfaceGetSeed(IOSurfaceRef), IOSurfaceGetPixelFormat(IOSurfaceRef);
size_t IOSurfaceGetWidth(IOSurfaceRef), IOSurfaceGetHeight(IOSurfaceRef), IOSurfaceGetBytesPerRow(IOSurfaceRef),
    IOSurfaceGetAllocSize(IOSurfaceRef), IOSurfaceGetBytesPerElement(IOSurfaceRef),
    IOSurfaceGetElementWidth(IOSurfaceRef), IOSurfaceGetElementHeight(IOSurfaceRef), IOSurfaceGetPlaneCount(IOSurfaceRef);
void *IOSurfaceGetBaseAddress(IOSurfaceRef);
int IOSurfaceLock(IOSurfaceRef, uint32_t, uint32_t *), IOSurfaceUnlock(IOSurfaceRef, uint32_t, uint32_t *);

static CFNumberRef num(int v) { return CFNumberCreate(NULL, 9 /* kCFNumberIntType */, &v); }

int main(void)
{
    setvbuf(stdout, 0, 2, 0);
    const void *k[] = {kIOSurfaceWidth, kIOSurfaceHeight, kIOSurfaceBytesPerElement, kIOSurfacePixelFormat};
    const void *v[] = {num(100), num(30), num(4), num(0x42475241 /* 'BGRA' */)};
    CFDictionaryRef d = CFDictionaryCreate(NULL, k, v, 4, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    IOSurfaceRef s = IOSurfaceCreate(d);
    if (!s) { printf("IOSurfaceCreate : échec\n"); return 1; }
    printf("id %u, %zux%zu, %zu o/pixel, format %#x, pas %zu, taille %zu, adresse %p\n",
           IOSurfaceGetID(s), IOSurfaceGetWidth(s), IOSurfaceGetHeight(s), IOSurfaceGetBytesPerElement(s),
           IOSurfaceGetPixelFormat(s), IOSurfaceGetBytesPerRow(s), IOSurfaceGetAllocSize(s),
           IOSurfaceGetBaseAddress(s));
    printf("élément %zux%zu, plans %zu\n", IOSurfaceGetElementWidth(s), IOSurfaceGetElementHeight(s), IOSurfaceGetPlaneCount(s));
    if (getenv("SURFACE_GRAINE")) printf("graine %u\n", IOSurfaceGetSeed(s));
    if (getenv("SURFACE_INFOS")) return 0;
    uint32_t seed = 0;
    int kr = IOSurfaceLock(s, 0, &seed);
    printf("verrou : %#x, graine %u\n", kr, seed);
    uint8_t *px = IOSurfaceGetBaseAddress(s);
    if (!px) return 1;
    memset(px, 0x5a, IOSurfaceGetBytesPerRow(s) * 30);
    kr = IOSurfaceUnlock(s, 0, &seed);
    printf("déverrou : %#x, graine %u\n", kr, seed);
    IOSurfaceRef t = IOSurfaceLookup(IOSurfaceGetID(s));
    printf("recherche : %p (%s)\n", (void *)t, t && ((uint8_t *)IOSurfaceGetBaseAddress(t))[17] == 0x5a ? "même contenu" : "?");
    if (IOSurfaceGetWidth(s) == 100 && IOSurfaceGetBytesPerRow(s) >= 400 && t) printf("surface : ok\n");
    return 0;
}
