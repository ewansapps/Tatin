/* Test Metal : liste des GPU vus par Metal.framework (pilote chargé d'après
 * les propriétés de l'IOAccelerator). */
#include <stdio.h>
#include <CoreFoundation/CoreFoundation.h>
#include <objc/runtime.h>
#include <objc/message.h>

extern CFArrayRef MTLCopyAllDevices(void);

int main(void)
{
    CFArrayRef devs = MTLCopyAllDevices();
    long n = devs ? CFArrayGetCount(devs) : 0;
    printf("GPU Metal : %ld\n", n);
    for (long i = 0; i < n; i++) {
        id d = (id)CFArrayGetValueAtIndex(devs, i);
        CFStringRef name = (CFStringRef)((id (*)(id, SEL))objc_msgSend)(d, sel_registerName("name"));
        char buf[256] = "?";
        if (name) CFStringGetCString(name, buf, sizeof buf, kCFStringEncodingUTF8);
        printf("  %ld : %s (%s)\n", i, buf, object_getClassName(d));
    }
    printf(n > 0 ? "metal : ok\n" : "metal : aucun GPU\n");
    return 0;
}
