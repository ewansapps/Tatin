/* Observation : ce que le framework GPUWrangler lit dans la réponse
 * d'AppleGPUWrangler (OPENMAC_GPUW_MOTIF pour un motif reconnaissable). */
#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
typedef void *G;
G GPUWranglerOpen(void *, void *, void *);
void GPUWranglerForEachGPU(G, void *);
uint64_t GPUWranglerGPUGetID(G), GPUWranglerGPUGetPCIVendorID(G), GPUWranglerGPUGetPCIDeviceID(G),
    GPUWranglerGPUGetAsicSubSystemID(G), _GPUWranglerGPUGetFlags(G), GPUWranglerGPUGetRegistryEntryID(G),
    GPUWranglerGPUGetFramebufferCount(G), GPUWranglerGPUGetFramebufferRegistryEntryID(G, uint32_t),
    GPUWranglerGPUGetFramebufferAccelIndex(G, uint32_t), GPUWranglerGPUIsDiscrete(G), GPUWranglerGPUIsIntegrated(G),
    GPUWranglerGPUIsRemovable(G);
int GPUWranglerGPUGetAttribute(G, uint32_t, uint64_t *);
void *_GPUWranglerGPUGetKernGPU(G);
static int n;
static void visit(void *ctx, G g)
{
    printf("ctx %p gpu %p\n", ctx, g);
    for (uint32_t at = 0; at < 0x40; at++) {
        uint64_t v = 0x5a5a;
        int r = GPUWranglerGPUGetAttribute(g, at, &v);
        if (getenv("GPUW_ATTRS")) printf("  attribut %#x -> %d, %#llx\n", at, r, (unsigned long long)v);
    }
    if ((uintptr_t)g < 0x10000) return;
    n++;
    printf("gpu id %#llx vendor %#llx device %#llx subsys %#llx flags %#llx regid %#llx fbcount %#llx\n",
           GPUWranglerGPUGetID(g), GPUWranglerGPUGetPCIVendorID(g), GPUWranglerGPUGetPCIDeviceID(g),
           GPUWranglerGPUGetAsicSubSystemID(g), _GPUWranglerGPUGetFlags(g), GPUWranglerGPUGetRegistryEntryID(g),
           GPUWranglerGPUGetFramebufferCount(g));
    printf("  discret %llu intégré %llu amovible %llu fb0 regid %#llx accel %#llx fb1 regid %#llx\n",
           GPUWranglerGPUIsDiscrete(g), GPUWranglerGPUIsIntegrated(g), GPUWranglerGPUIsRemovable(g),
           GPUWranglerGPUGetFramebufferRegistryEntryID(g, 0), GPUWranglerGPUGetFramebufferAccelIndex(g, 0),
           GPUWranglerGPUGetFramebufferRegistryEntryID(g, 1));
}
static void cb(void *a, void *b, void *c, void *d)
{
    printf("rappel %p %p %p %p\n", a, b, c, d);
}
int main(void)
{
    setvbuf(stdout, 0, _IONBF, 0);
    G w = GPUWranglerOpen(0, (void *)cb, (void *)0x1234);
    printf("wrangler %p\n", w);
    if (!w) return 1;
    static struct { unsigned long r, size; } desc = {0, 32};
    static struct { void *isa; int flags, res; void (*invoke)(void *, G); void *d; } blk;
    blk.isa = (void *)&desc; blk.flags = 0x10000000; /* BLOCK_IS_GLOBAL */
    blk.invoke = visit; blk.d = &desc;
    GPUWranglerForEachGPU(w, &blk);
    printf("gpuw : %d GPU\n", n);
    if (n == 1) printf("gpuw : ok\n");
    return 0;
}
