/* Test d'IOKit émulé : recherche d'un service, nom, classe, conformité. */
#include <stdio.h>
#include <IOKit/IOKitLib.h>
#include <CoreFoundation/CoreFoundation.h>

int main(void)
{
    io_registry_entry_t root = IORegistryEntryFromPath(kIOMasterPortDefault, "IOService:/");
    io_name_t name = "", cls = "";
    kern_return_t kr = IORegistryEntryGetName(root, name);
    printf("racine : %#x %s (kr=%#x)\n", root, name, kr);
    io_iterator_t it = 0;
    kr = IOServiceGetMatchingServices(kIOMasterPortDefault, IOServiceMatching("IOHIDSystem"), &it);
    printf("recherche : kr=%#x itérateur %#x\n", kr, it);
    io_object_t o, first = 0;
    int n = 0;
    while ((o = IOIteratorNext(it))) {
        n++;
        if (!first) first = o; else IOObjectRelease(o);
    }
    printf("trouvés : %d\n", n);
    if (first) {
        IORegistryEntryGetName(first, name);
        IOObjectGetClass(first, cls);
        printf("service : %s classe %s conforme IOService=%d\n", name, cls, IOObjectConformsTo(first, "IOService"));
    }
    io_service_t s = IOServiceGetMatchingService(kIOMasterPortDefault, IOServiceMatching("IOHIDSystem"));
    printf("service unique : %#x\n", s);
    CFTypeRef ct = s ? IORegistryEntryCreateCFProperty(s, CFSTR("HIDClickTime"), kCFAllocatorDefault, 0) : NULL;
    long long v = 0;
    if (ct) CFNumberGetValue(ct, kCFNumberLongLongType, &v);
    printf("HIDClickTime : %lld\n", v);
    CFTypeRef hp = s ? IORegistryEntryCreateCFProperty(s, CFSTR("HIDParameters"), kCFAllocatorDefault, 0) : NULL;
    printf("HIDParameters : %s\n", hp && CFGetTypeID(hp) == CFDictionaryGetTypeID() ? "dictionnaire" : "absent");
    printf(n == 1 && s && v == 500000000 && hp ? "iokit : ok\n" : "iokit : échec\n");
    return 0;
}
