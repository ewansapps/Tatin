/* Sonde AppKit : [NSApplication sharedApplication] sans fenêtre, via le
 * runtime Objective-C (programme C). */
#include <objc/message.h>
#include <objc/runtime.h>
#include <stdio.h>

typedef id (*msg0_t)(id, SEL);

int main(void)
{
    Class cls = objc_getClass("NSApplication");
    printf("classe NSApplication : %p\n", (void *)cls);
    if (!cls) return 1;
    id app = ((msg0_t)objc_msgSend)((id)cls, sel_registerName("sharedApplication"));
    printf("NSApp : %p\n", (void *)app);
    id name = ((msg0_t)objc_msgSend)(((msg0_t)objc_msgSend)(app, sel_registerName("className")),
                                     sel_registerName("UTF8String"));
    printf("AppKit : %s\n", app ? "ok" : "ÉCHEC");
    (void)name;
    return app ? 0 : 1;
}
