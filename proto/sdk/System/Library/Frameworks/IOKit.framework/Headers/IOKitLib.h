#pragma once
#include <CoreFoundation/CoreFoundation.h>
typedef mach_port_t io_object_t, io_service_t, io_registry_entry_t, io_iterator_t, io_connect_t; typedef char io_name_t[128]; typedef char io_string_t[512]; typedef uint32_t IOOptionBits;
extern const mach_port_t kIOMasterPortDefault;
CFMutableDictionaryRef IOServiceMatching(const char *); io_service_t IOServiceGetMatchingService(mach_port_t, CFDictionaryRef);
kern_return_t IOServiceGetMatchingServices(mach_port_t, CFDictionaryRef, io_iterator_t *), IORegistryEntryGetName(io_registry_entry_t, io_name_t), IOObjectGetClass(io_object_t, io_name_t), IOObjectRelease(io_object_t);
io_registry_entry_t IORegistryEntryFromPath(mach_port_t, const io_string_t); CFTypeRef IORegistryEntryCreateCFProperty(io_registry_entry_t, CFStringRef, CFAllocatorRef, IOOptionBits);
boolean_t IOObjectConformsTo(io_object_t, const io_name_t); io_object_t IOIteratorNext(io_iterator_t);
