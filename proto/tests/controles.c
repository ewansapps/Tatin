/* Fenêtre AppKit avec contenu : étiquette, bouton (compteur de clics) et champ
 * de saisie (recopié dans l'étiquette à la touche Entrée). */
#include <objc/message.h>
#include <objc/runtime.h>
#include <stdio.h>

typedef struct { double x, y, w, h; } rect_t;
#define MSG(ret, ...) ((ret (*)(id, SEL, ##__VA_ARGS__))objc_msgSend)
#define S(n) sel_registerName(n)
#define C(n) ((id)objc_getClass(n))

static id label, field;
static int clicks;

static id str(const char *s) { return MSG(id, const char *)(C("NSString"), S("stringWithUTF8String:"), s); }

static void on_click(id self, SEL cmd, id sender)
{
    (void)self; (void)cmd; (void)sender;
    char t[64];
    snprintf(t, sizeof t, "Clics : %d", ++clicks);
    printf("bouton : %s\n", t);
    MSG(void, id)(label, S("setStringValue:"), str(t));
}

static void on_text(id self, SEL cmd, id sender)
{
    (void)self; (void)cmd;
    id v = MSG(id)(sender, S("stringValue"));
    printf("saisie : %s\n", MSG(const char *)(v, S("UTF8String")));
    MSG(void, id)(label, S("setStringValue:"), v);
}

int main(void)
{
    setvbuf(stdout, NULL, _IONBF, 0);
    id app = MSG(id)(C("NSApplication"), S("sharedApplication"));
    MSG(void, long)(app, S("setActivationPolicy:"), 0);
    Class cl = objc_allocateClassPair((Class)objc_getClass("NSObject"), "Cible", 0);
    class_addMethod(cl, S("clic:"), (IMP)on_click, "v@:@");
    class_addMethod(cl, S("texte:"), (IMP)on_text, "v@:@");
    objc_registerClassPair(cl);
    id cible = MSG(id)((id)cl, S("new"));

    rect_t r = {200, 200, 640, 400};
    id win = MSG(id, rect_t, unsigned long, unsigned long, signed char)(
        MSG(id)(C("NSWindow"), S("alloc")), S("initWithContentRect:styleMask:backing:defer:"), r, 15, 2, 0);
    MSG(void, id)(win, S("setTitle:"), str("Contrôles macOS"));
    id view = MSG(id)(win, S("contentView"));

    label = MSG(id, id)(C("NSTextField"), S("labelWithString:"), str("Bonjour ! Texte dessiné par macOS."));
    MSG(void, id)(label, S("setFont:"), MSG(id, double)(C("NSFont"), S("systemFontOfSize:"), 24.0));
    MSG(void, rect_t)(label, S("setFrame:"), (rect_t){40, 300, 560, 40});
    MSG(void, id)(view, S("addSubview:"), label);

    id b = MSG(id, id, id, SEL)(C("NSButton"), S("buttonWithTitle:target:action:"), str("Clique-moi"), cible, S("clic:"));
    MSG(void, rect_t)(b, S("setFrame:"), (rect_t){40, 220, 160, 32});
    MSG(void, id)(view, S("addSubview:"), b);

    field = MSG(id, id)(C("NSTextField"), S("textFieldWithString:"), str(""));
    MSG(void, id)(field, S("setPlaceholderString:"), str("Écris ici puis Entrée"));
    MSG(void, rect_t)(field, S("setFrame:"), (rect_t){40, 150, 400, 24});
    MSG(void, id)(field, S("setTarget:"), cible);
    MSG(void, SEL)(field, S("setAction:"), S("texte:"));
    MSG(void, id)(view, S("addSubview:"), field);

    MSG(void, id)(win, S("makeKeyAndOrderFront:"), (id)0);
    MSG(void, signed char)(app, S("activateIgnoringOtherApps:"), 1);
    printf("contrôles : affichés\n");
    MSG(void)(app, S("run"));
    return 0;
}
