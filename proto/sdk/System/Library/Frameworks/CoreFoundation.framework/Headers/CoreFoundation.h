#pragma once
#include <sys/types.h>
#include <mach/mach.h>
typedef const void *CFTypeRef; typedef long CFIndex; typedef unsigned char Boolean; typedef unsigned char UInt8; typedef unsigned long CFTypeID, CFOptionFlags;
typedef double CFTimeInterval, CFAbsoluteTime; typedef uint32_t CFStringEncoding;
#define OM_REF(n) typedef const struct __##n *n##Ref;
#define OM_REFM(n) typedef struct __##n *n##Ref;
OM_REF(CFString) OM_REF(CFArray) OM_REF(CFDictionary) OM_REF(CFNumber) OM_REF(CFData) OM_REF(CFAllocator) OM_REF(CFURL)
OM_REFM(CFRunLoop) OM_REFM(CFRunLoopTimer) OM_REFM(CFRunLoopSource) OM_REFM(CFMachPort) OM_REFM(CFReadStream) OM_REFM(CFHTTPMessage) OM_REFM(CFError)
typedef struct __CFDictionary *CFMutableDictionaryRef; typedef CFStringRef CFRunLoopMode, CFStreamPropertyKey;
#define CFSTR(s) ((CFStringRef)__builtin___CFStringMakeConstantString("" s ""))
enum { kCFStringEncodingUTF8 = 0x08000100, kCFStringEncodingASCII = 0x600 };
typedef enum { kCFNumberSInt32Type = 3, kCFNumberSInt64Type = 4, kCFNumberFloat64Type = 6, kCFNumberIntType = 9, kCFNumberLongLongType = 11, kCFNumberDoubleType = 13 } CFNumberType;
typedef struct { CFIndex location, length; } CFRange; typedef struct { CFIndex domain; int32_t error; } CFStreamError;
typedef struct { CFIndex version; const void *(*retain)(CFAllocatorRef, const void *); void (*release)(CFAllocatorRef, const void *); CFStringRef (*copyDescription)(const void *); Boolean (*equal)(const void *, const void *); CFIndex (*hash)(const void *); } CFDictionaryKeyCallBacks;
typedef struct { CFIndex version; const void *(*retain)(CFAllocatorRef, const void *); void (*release)(CFAllocatorRef, const void *); CFStringRef (*copyDescription)(const void *); Boolean (*equal)(const void *, const void *); } CFDictionaryValueCallBacks;
typedef struct { CFIndex version; void *info; const void *(*retain)(const void *); void (*release)(const void *); CFStringRef (*copyDescription)(const void *); Boolean (*equal)(const void *, const void *); CFIndex (*hash)(const void *); void (*schedule)(void *, CFRunLoopRef, CFRunLoopMode); void (*cancel)(void *, CFRunLoopRef, CFRunLoopMode); void (*perform)(void *); } CFRunLoopSourceContext;
typedef struct { CFIndex version; void *info; const void *(*retain)(const void *); void (*release)(const void *); CFStringRef (*copyDescription)(const void *); } CFRunLoopTimerContext, CFMachPortContext;
typedef void (*CFRunLoopTimerCallBack)(CFRunLoopTimerRef, void *); typedef void (*CFMachPortCallBack)(CFMachPortRef, void *, CFIndex, void *);
extern const CFAllocatorRef kCFAllocatorDefault; extern const CFRunLoopMode kCFRunLoopDefaultMode, kCFRunLoopCommonModes;
extern const CFDictionaryKeyCallBacks kCFTypeDictionaryKeyCallBacks; extern const CFDictionaryValueCallBacks kCFTypeDictionaryValueCallBacks;
void CFRelease(CFTypeRef); CFTypeRef CFRetain(CFTypeRef); CFTypeID CFGetTypeID(CFTypeRef); void CFShow(CFTypeRef); Boolean CFEqual(CFTypeRef, CFTypeRef); CFAbsoluteTime CFAbsoluteTimeGetCurrent(void);
CFIndex CFArrayGetCount(CFArrayRef); const void *CFArrayGetValueAtIndex(CFArrayRef, CFIndex);
const void *CFDictionaryGetValue(CFDictionaryRef, const void *); CFTypeID CFDictionaryGetTypeID(void);
CFDictionaryRef CFDictionaryCreate(CFAllocatorRef, const void **, const void **, CFIndex, const CFDictionaryKeyCallBacks *, const CFDictionaryValueCallBacks *);
Boolean CFNumberGetValue(CFNumberRef, CFNumberType, void *); CFNumberRef CFNumberCreate(CFAllocatorRef, CFNumberType, const void *);
CFIndex CFDataGetLength(CFDataRef); const UInt8 *CFDataGetBytePtr(CFDataRef); Boolean CFStringGetCString(CFStringRef, char *, CFIndex, CFStringEncoding);
CFStringRef CFStringCreateWithCString(CFAllocatorRef, const char *, CFStringEncoding);
CFRunLoopRef CFRunLoopGetCurrent(void), CFRunLoopGetMain(void); void CFRunLoopRun(void), CFRunLoopStop(CFRunLoopRef), CFRunLoopWakeUp(CFRunLoopRef); int32_t CFRunLoopRunInMode(CFRunLoopMode, CFTimeInterval, Boolean);
CFRunLoopTimerRef CFRunLoopTimerCreate(CFAllocatorRef, CFAbsoluteTime, CFTimeInterval, CFOptionFlags, CFIndex, CFRunLoopTimerCallBack, CFRunLoopTimerContext *); void CFRunLoopTimerInvalidate(CFRunLoopTimerRef);
void CFRunLoopAddTimer(CFRunLoopRef, CFRunLoopTimerRef, CFRunLoopMode), CFRunLoopAddSource(CFRunLoopRef, CFRunLoopSourceRef, CFRunLoopMode), CFRunLoopSourceSignal(CFRunLoopSourceRef);
CFRunLoopSourceRef CFRunLoopSourceCreate(CFAllocatorRef, CFIndex, CFRunLoopSourceContext *), CFMachPortCreateRunLoopSource(CFAllocatorRef, CFMachPortRef, CFIndex);
CFMachPortRef CFMachPortCreate(CFAllocatorRef, CFMachPortCallBack, CFMachPortContext *, Boolean *); mach_port_t CFMachPortGetPort(CFMachPortRef);
CFURLRef CFURLCreateWithString(CFAllocatorRef, CFStringRef, CFURLRef); Boolean CFReadStreamOpen(CFReadStreamRef); CFIndex CFReadStreamRead(CFReadStreamRef, UInt8 *, CFIndex); CFTypeRef CFReadStreamCopyProperty(CFReadStreamRef, CFStreamPropertyKey);
CFStreamError CFReadStreamGetError(CFReadStreamRef); void CFReadStreamClose(CFReadStreamRef); CFErrorRef CFReadStreamCopyError(CFReadStreamRef);
