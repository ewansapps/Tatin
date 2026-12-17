/* Test Metal : le GPU remplit un tampon (encodeur de copie), le processeur vérifie. */
#include <stdio.h>
#include <string.h>
#include <CoreFoundation/CoreFoundation.h>
#include <objc/runtime.h>
#include <objc/message.h>

typedef struct { unsigned long location, length; } NSRange;
extern id MTLCreateSystemDefaultDevice(void);
#define MSG(T, ...) ((T (*)(id, SEL, ##__VA_ARGS__))objc_msgSend)
#define S(n) sel_registerName(n)

int main(void)
{
    id dev = MTLCreateSystemDefaultDevice();
    if (!dev) { printf("metalfill : pas de GPU\n"); return 1; }
    id q = MSG(id)(dev, S("newCommandQueue"));
    id buf = MSG(id, unsigned long, unsigned long)(dev, S("newBufferWithLength:options:"), 4096, 0);
    unsigned char *p = MSG(void *)(buf, S("contents"));
    memset(p, 0, 4096);
    id cb = MSG(id)(q, S("commandBuffer"));
    id enc = MSG(id)(cb, S("blitCommandEncoder"));
    MSG(void, id, NSRange, unsigned char)(enc, S("fillBuffer:range:value:"), buf, (NSRange){256, 1024}, 0xab);
    MSG(void)(enc, S("endEncoding"));
    MSG(void)(cb, S("commit"));
    MSG(void)(cb, S("waitUntilCompleted"));
    long status = MSG(long)(cb, S("status"));
    int ok = 1;
    for (int i = 0; i < 4096; i++) ok &= p[i] == (i >= 256 && i < 1280 ? 0xab : 0);
    printf("tampon : statut %ld, octets [255]=%#x [256]=%#x [1279]=%#x [1280]=%#x\n", status, p[255], p[256], p[1279], p[1280]);
    printf(ok && status == 4 ? "metalfill : ok\n" : "metalfill : échec\n");
    return 0;
}
