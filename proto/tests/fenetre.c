/* Première fenêtre AppKit : une NSWindow de 640x400 intitulée « Bonjour
 * depuis macOS », affichée par le vrai WindowServer, puis la boucle
 * d'événements ([NSApp run], interrompue par le délai du lanceur). */
#include <objc/message.h>
#include <objc/runtime.h>
#include <stdio.h>

typedef struct { double x, y, w, h; } rect_t;
#define MSG(ret, ...) ((ret (*)(id, SEL, ##__VA_ARGS__))objc_msgSend)

int main(void)
{
    setvbuf(stdout, NULL, _IONBF, 0);
    id app = MSG(id)((id)objc_getClass("NSApplication"), sel_registerName("sharedApplication"));
    printf("NSApp : %p\n", (void *)app);
    MSG(void, long)(app, sel_registerName("setActivationPolicy:"), 0); /* NSApplicationActivationPolicyRegular */
    id win = MSG(id)((id)objc_getClass("NSWindow"), sel_registerName("alloc"));
    rect_t r = {200, 200, 640, 400};
    win = MSG(id, rect_t, unsigned long, unsigned long, signed char)(
        win, sel_registerName("initWithContentRect:styleMask:backing:defer:"), r,
        1 | 2 | 4 | 8 /* titre, fermeture, réduction, redimensionnement */, 2 /* NSBackingStoreBuffered */, 0);
    printf("fenêtre : %p\n", (void *)win);
    if (!win) return 1;
    id title = MSG(id, const char *)((id)objc_getClass("NSString"), sel_registerName("stringWithUTF8String:"),
                                     "Bonjour depuis macOS");
    MSG(void, id)(win, sel_registerName("setTitle:"), title);
    MSG(void, id)(win, sel_registerName("makeKeyAndOrderFront:"), (id)0);
    MSG(void, signed char)(app, sel_registerName("activateIgnoringOtherApps:"), 1);
    printf("fenêtre : affichée\n");
    /* journal des événements reçus par l'application (souris, clavier) */
    id (^journal)(id) = ^id(id ev) {
        unsigned long type = MSG(unsigned long)(ev, sel_registerName("type"));
        if (type == 10 || type == 11) /* NSEventTypeKeyDown / KeyUp */
            printf("événement %lu : touche %u\n", type, (unsigned)MSG(unsigned short)(ev, sel_registerName("keyCode")));
        else
            printf("événement %lu\n", type);
        return ev;
    };
    MSG(id, unsigned long long, id)((id)objc_getClass("NSEvent"),
                                    sel_registerName("addLocalMonitorForEventsMatchingMask:handler:"), ~0ull,
                                    (id)journal);
    MSG(void)(app, sel_registerName("run"));
    return 0;
}
