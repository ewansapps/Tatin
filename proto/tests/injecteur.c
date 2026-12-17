/* Injecteur d'entrées : lit les événements de la visionneuse (tools/ecran)
 * dans le tube /tmp/openmac-entrees et les remet à WindowServer comme ceux
 * du matériel (CGEventPost, kCGHIDEventTap).
 *
 * Enregistrement : {u32 type, i32 x, i32 y, u32 code}
 *   1 déplacement (x, y en pixels de l'écran macOS)
 *   2 bouton enfoncé, 3 bouton relâché (code : 0 gauche, 1 droit, 2 milieu)
 *   4 touche enfoncée, 5 touche relâchée (code : keycode virtuel macOS)
 *   6 molette (x, y : lignes)
 */
#include <errno.h>
#include <fcntl.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

typedef struct { double x, y; } CGPoint;
typedef const void *CGEventRef, *CGEventSourceRef;
CGEventRef CGEventCreateMouseEvent(CGEventSourceRef, uint32_t type, CGPoint, uint32_t button);
CGEventRef CGEventCreateKeyboardEvent(CGEventSourceRef, uint16_t key, _Bool down);
CGEventRef CGEventCreateScrollWheelEvent2(CGEventSourceRef, uint32_t units, uint32_t count, int32_t w1, int32_t w2,
                                          int32_t w3);
void CGEventPost(uint32_t tap, CGEventRef);
void CGEventSetIntegerValueField(CGEventRef, uint32_t field, int64_t value);
void CGEventSetFlags(CGEventRef, uint64_t flags);
void CGEventSetType(CGEventRef, uint32_t type);
CGEventSourceRef CGEventSourceCreate(int32_t state);
void CFRelease(const void *);

enum { MOVED = 5, LDOWN = 1, LUP = 2, RDOWN = 3, RUP = 4, LDRAG = 6, RDRAG = 7, ODOWN = 25, OUP = 26, ODRAG = 27,
       FLAGS_CHANGED = 12 };
#define HID_TAP 0
#define SESSION_TAP 1
#define CLICK_STATE 1

struct rec { uint32_t type; int32_t x, y; uint32_t code; };

static uint64_t flags;
static uint32_t tap = SESSION_TAP; /* INJECTEUR_HID=1 : point d'injection matériel (IOHIDSystem) */
void CGWarpMouseCursorPosition(CGPoint);
static int held = -1; /* bouton tenu (glisser) */
static CGPoint pos = {960, 540};

static double now(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec + t.tv_nsec / 1e9;
}

static void post(CGEventRef e)
{
    if (!e) return;
    CGEventSetFlags(e, flags);
    CGEventPost(tap, e);
    CFRelease(e);
}

static uint64_t modifier_flag(uint32_t key)
{
    switch (key) {
    case 56: case 60: return 0x20000;  /* majuscule */
    case 59: case 62: return 0x40000;  /* contrôle */
    case 58: case 61: return 0x80000;  /* option */
    case 55: case 54: return 0x100000; /* commande */
    case 57: return 0x10000;           /* verrouillage majuscules */
    }
    return 0;
}

static void handle(CGEventSourceRef src, const struct rec *r)
{
    static double last_click;
    static int clicks, last_button = -1;
    switch (r->type) {
    case 1: {
        pos = (CGPoint){r->x, r->y};
        if (tap == SESSION_TAP) CGWarpMouseCursorPosition(pos); /* le pointeur suit */
        uint32_t t = held == 0 ? LDRAG : held == 1 ? RDRAG : held >= 2 ? ODRAG : MOVED;
        post(CGEventCreateMouseEvent(src, t, pos, held > 0 ? (uint32_t)held : 0));
        break;
    }
    case 2: case 3: {
        bool down = r->type == 2;
        uint32_t b = r->code;
        pos = (CGPoint){r->x, r->y};
        if (down) {
            double t = now();
            clicks = (b == (uint32_t)last_button && t - last_click < 0.4) ? clicks + 1 : 1;
            last_click = t;
            last_button = (int)b;
            held = (int)b;
        } else held = -1;
        uint32_t type = b == 0 ? (down ? LDOWN : LUP) : b == 1 ? (down ? RDOWN : RUP) : (down ? ODOWN : OUP);
        CGEventRef e = CGEventCreateMouseEvent(src, type, pos, b);
        if (e) CGEventSetIntegerValueField(e, CLICK_STATE, clicks);
        post(e);
        break;
    }
    case 4: case 5: {
        bool down = r->type == 4;
        uint64_t m = modifier_flag(r->code);
        if (m) {
            if (r->code == 57) { if (down) flags ^= m; }
            else if (down) flags |= m;
            else flags &= ~m;
        }
        CGEventRef e = CGEventCreateKeyboardEvent(src, (uint16_t)r->code, down);
        if (e && m) CGEventSetType(e, FLAGS_CHANGED);
        post(e);
        break;
    }
    case 6:
        post(CGEventCreateScrollWheelEvent2(src, 1 /* lignes */, 2, r->y, r->x, 0));
        break;
    }
}

int main(int argc, char **argv)
{
    const char *path = argc > 1 ? argv[1] : "/tmp/openmac-entrees";
    setvbuf(stdout, NULL, _IONBF, 0);
    if (getenv("INJECTEUR_HID")) tap = HID_TAP;
    CGEventSourceRef src = CGEventSourceCreate(1 /* kCGEventSourceStateHIDSystemState */);
    printf("injecteur : en attente des entrées sur %s\n", path);
    for (;;) {
        int fd = open(path, O_RDONLY);
        if (fd < 0) { sleep(1); continue; }
        struct rec r;
        ssize_t n;
        while ((n = read(fd, &r, sizeof r)) == (ssize_t)sizeof r) handle(src, &r);
        close(fd); /* la visionneuse s'est fermée : on attend la suivante */
    }
}
