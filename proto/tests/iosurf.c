/* Observation : limites IOSurface vues par le framework (méthode 13 get_limits) */
#include <stdio.h>
#include <stdint.h>
#include <stddef.h>
typedef const void *CFStringRef;
extern CFStringRef kIOSurfaceWidth, kIOSurfaceHeight, kIOSurfaceBytesPerRow, kIOSurfaceBytesPerElement,
    kIOSurfaceElementWidth, kIOSurfaceElementHeight, kIOSurfaceOffset, kIOSurfacePlaneOffset, kIOSurfaceAllocSize;
size_t IOSurfaceGetPropertyMaximum(CFStringRef), IOSurfaceGetPropertyAlignment(CFStringRef);
int main(void)
{
    setvbuf(stdout, 0, 2, 0);
    CFStringRef k[] = {kIOSurfaceWidth, kIOSurfaceHeight, kIOSurfaceBytesPerRow, kIOSurfaceBytesPerElement,
                       kIOSurfaceElementWidth, kIOSurfaceElementHeight, kIOSurfaceOffset, kIOSurfacePlaneOffset,
                       kIOSurfaceAllocSize};
    const char *n[] = {"Width", "Height", "BytesPerRow", "BytesPerElement", "ElementWidth", "ElementHeight",
                       "Offset", "PlaneOffset", "AllocSize"};
    for (int i = 0; i < 9; i++)
        printf("%-16s max %#zx align %#zx\n", n[i], IOSurfaceGetPropertyMaximum(k[i]), IOSurfaceGetPropertyAlignment(k[i]));
    printf("iosurf : ok\n");
    return 0;
}
