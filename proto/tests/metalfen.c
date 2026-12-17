/* Fenêtre Metal : un CAMetalLayer dont la carte graphique change la couleur
 * 60 fois par seconde (aucun shader). Bilan toutes les secondes. */
#include <CoreFoundation/CoreFoundation.h>
#include <objc/message.h>
#include <objc/runtime.h>
#include <stdio.h>

typedef struct { double x, y, w, h; } rect_t;
typedef struct { double w, h; } dsize_t;
typedef struct { double r, g, b, a; } clear_t;
extern id MTLCreateSystemDefaultDevice(void);
#define MSG(T, ...) ((T (*)(id, SEL, ##__VA_ARGS__))objc_msgSend)
#define S(n) sel_registerName(n)
#define C(n) ((id)objc_getClass(n))

static id couche, file_cmd;
static int images, sans_image, finies, erreurs;

static void dessine(CFRunLoopTimerRef t, void *i)
{
    (void)t; (void)i;
    static int n;
    n++;
    id pool = MSG(id)(MSG(id)(C("NSAutoreleasePool"), S("alloc")), S("init"));
    id d = MSG(id)(couche, S("nextDrawable"));
    if (d) {
        id rp = MSG(id)(C("MTLRenderPassDescriptor"), S("renderPassDescriptor"));
        id a = MSG(id, unsigned long)(MSG(id)(rp, S("colorAttachments")), S("objectAtIndexedSubscript:"), 0);
        double f = (n % 120) / 120.0;
        MSG(void, id)(a, S("setTexture:"), MSG(id)(d, S("texture")));
        MSG(void, unsigned long)(a, S("setLoadAction:"), 2);  /* effacer */
        MSG(void, unsigned long)(a, S("setStoreAction:"), 1); /* garder */
        MSG(void, clear_t)(a, S("setClearColor:"), (clear_t){f, 0.5, 1 - f, 1});
        id cb = MSG(id)(file_cmd, S("commandBuffer"));
        MSG(void)(MSG(id, id)(cb, S("renderCommandEncoderWithDescriptor:"), rp), S("endEncoding"));
        MSG(void, id)(cb, S("presentDrawable:"), d);
        MSG(void, id)(cb, S("addCompletedHandler:"), (id)^(id b) {
            if (MSG(long)(b, S("status")) == 4) __sync_fetch_and_add(&finies, 1);
            else __sync_fetch_and_add(&erreurs, 1);
        });
        MSG(void)(cb, S("commit"));
        images++;
    } else sans_image++;
    MSG(void)(pool, S("drain"));
    if (n % 60 == 1) {
        rect_t b = ((rect_t (*)(id, SEL))objc_msgSend_stret)(couche, S("frame"));
        printf("metalfen : couche %gx%g en %g,%g, cachée %d, opacité %g, parent %p\n", b.w, b.h, b.x, b.y,
               MSG(signed char)(couche, S("isHidden")), (double)MSG(float)(couche, S("opacity")), (void *)MSG(id)(couche, S("superlayer")));
    }
    if (n % 60 == 0) printf("metalfen : %d images, %d finies, %d erreurs, %d sans image\n", images, finies, erreurs, sans_image);
}

int main(void)
{
    setvbuf(stdout, NULL, _IONBF, 0);
    id app = MSG(id)(C("NSApplication"), S("sharedApplication"));
    MSG(void, long)(app, S("setActivationPolicy:"), 0);
    id dev = MTLCreateSystemDefaultDevice();
    if (!dev) { printf("metalfen : pas de GPU\n"); return 1; }
    file_cmd = MSG(id)(dev, S("newCommandQueue"));
    id win = MSG(id, rect_t, unsigned long, unsigned long, signed char)(
        MSG(id)(C("NSWindow"), S("alloc")), S("initWithContentRect:styleMask:backing:defer:"),
        (rect_t){400, 400, 640, 400}, 1 | 2 | 4, 2, 0);
    MSG(void, id)(win, S("setTitle:"), MSG(id, const char *)(C("NSString"), S("stringWithUTF8String:"), "Metal"));
    couche = MSG(id)(MSG(id)(C("CAMetalLayer"), S("layer")), S("retain"));
    MSG(void, id)(couche, S("setDevice:"), dev);
    MSG(void, dsize_t)(couche, S("setDrawableSize:"), (dsize_t){640, 400});
    id vue = MSG(id)(win, S("contentView"));
    MSG(void, id)(vue, S("setLayer:"), couche);
    MSG(void, signed char)(vue, S("setWantsLayer:"), 1);
    MSG(void, id)(win, S("makeKeyAndOrderFront:"), (id)0);
    MSG(void, signed char)(app, S("activateIgnoringOtherApps:"), 1);
    CFRunLoopAddTimer(CFRunLoopGetCurrent(), CFRunLoopTimerCreate(NULL, CFAbsoluteTimeGetCurrent() + 1, 1 / 60.0, 0, 0, dessine, NULL),
                      kCFRunLoopCommonModes);
    MSG(void)(app, S("run"));
    return 0;
}
