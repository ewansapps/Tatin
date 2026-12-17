/* Page HTTPS par CFStream (ancienne pile : SecureTransport + SecTrust), comme WebKit « legacy ». */
#include <CoreFoundation/CoreFoundation.h>
#include <dlfcn.h>
#include <stdio.h>
int main(int c, char **v)
{
    void *h = dlopen("/System/Library/Frameworks/CFNetwork.framework/CFNetwork", RTLD_NOW);
    void *(*req)(void *, const void *, const void *, const void *) = dlsym(h, "CFHTTPMessageCreateRequest");
    CFReadStreamRef (*flux)(void *, void *) = dlsym(h, "CFReadStreamCreateForHTTPRequest");
    CFStringRef *v11 = dlsym(h, "kCFHTTPVersion1_1");
    CFStringRef s = CFStringCreateWithCString(NULL, c > 1 ? v[1] : "https://example.com/", kCFStringEncodingUTF8);
    CFReadStreamRef r = flux(NULL, req(NULL, CFStringCreateWithCString(NULL, "GET", kCFStringEncodingUTF8), CFURLCreateWithString(NULL, s, NULL), *v11));
    if (!CFReadStreamOpen(r)) { puts("ouverture refusée"); return 1; }
    char b[4096];
    long n, t = 0;
    while ((n = CFReadStreamRead(r, (UInt8 *)b, sizeof b)) > 0) { if (!t) printf("%.60s\n", b); t += n; }
    CFStreamError e = CFReadStreamGetError(r);
    printf("%ld octets, erreur %ld/%d\n", t, (long)e.domain, (int)e.error);
    return n < 0;
}
