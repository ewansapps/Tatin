#pragma once
#include <CoreFoundation/CoreFoundation.h>
typedef double CGFloat; typedef struct CGPoint { CGFloat x, y; } CGPoint; typedef struct CGSize { CGFloat width, height; } CGSize; typedef struct CGRect { CGPoint origin; CGSize size; } CGRect;
typedef uint32_t CGDirectDisplayID; typedef struct CGImage *CGImageRef; typedef struct CGDataProvider *CGDataProviderRef;
extern const CFStringRef kCGWindowNumber, kCGWindowLayer, kCGWindowBounds, kCGWindowAlpha, kCGWindowOwnerPID;
CGDirectDisplayID CGMainDisplayID(void); CGRect CGDisplayBounds(CGDirectDisplayID);
size_t CGImageGetWidth(CGImageRef), CGImageGetHeight(CGImageRef), CGImageGetBytesPerRow(CGImageRef), CGImageGetBitsPerPixel(CGImageRef);
CGDataProviderRef CGImageGetDataProvider(CGImageRef); CFDataRef CGDataProviderCopyData(CGDataProviderRef); void CGImageRelease(CGImageRef);
