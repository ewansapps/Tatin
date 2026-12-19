/*
 * Souris et clavier : IOHIDSystem vu par le système d'événements HID de
 * WindowServer (IOHIDEventSystemUserClient, IOServiceOpen type 3). Voir
 * notes/hid-entrees.txt.
 *
 * Un thread lit les entrées de la visionneuse (tube /tmp/openmac-entrees,
 * format dans tools/ecran.c) comme un pilote lirait le matériel, et place
 * dans la file des NXEvent, ainsi que le fait IOHIDSystem::postEvent.
 */
#include "common.h"
#include "fb.h"
#include "hid.h"
#include "ipc.h"
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define TUBE "/tmp/openmac-entrees"
#define QUEUE_ID 100u /* kIOHIDEventSystemKernelQueueID */
#define HIDSYSTEM_ID 0x100000003ull

struct dataq { uint32_t size, head, tail; uint8_t data[]; }; /* IODataQueueMemory */

struct __attribute__((packed)) nxevent { /* NXEventExt (IOLLEvent.h) */
    int32_t type, x, y;
    uint64_t time;
    uint32_t flags, window;
    uint64_t service_id;
    int32_t ext_pid;
    union __attribute__((packed)) {
        uint8_t raw[48];
        struct { uint8_t subx, suby; int16_t num; int32_t click; uint8_t pressure, button, subtype, r; } mouse;
        struct { int32_t dx, dy; } move;
        struct { uint16_t ocs; int16_t repeat; uint16_t cs, cc, key, occ; int32_t r; uint32_t kbd; } key;
        struct { int16_t d1, d2, d3, r; int32_t f1, f2, f3, p1, p2, p3; } scroll;
    } d;
    uint32_t ext_flags, audit[8];
};
_Static_assert(sizeof(struct nxevent) == 124, "NXEventExt");

struct __attribute__((packed)) element {
    uint64_t time, sender;           /* IOHIDSystemQueueElement */
    uint32_t options, attrlen, count;
    uint32_t size, type, eopts, depth; /* IOHIDVendorDefinedEventData */
    uint16_t page, usage;
    uint32_t version, length;
    struct nxevent nx;
};

static struct dataq *q;
static size_t qmap;
static uint32_t qport;

static uint64_t now_ns(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC_RAW, &t); /* comme mach_absolute_time */
    return (uint64_t)t.tv_sec * 1000000000ull + (uint64_t)t.tv_nsec;
}

/* IOSharedDataQueue::enqueue */
static void enqueue(const void *data, uint32_t len)
{
    uint32_t head = __atomic_load_n(&q->head, __ATOMIC_ACQUIRE), tail = q->tail, e = len + 4, nt;
    if (tail >= head) {
        if (e <= q->size - tail) {
            memcpy(q->data + tail, &len, 4);
            memcpy(q->data + tail + 4, data, len);
            nt = tail + e;
        } else if (head > e) { /* retour au début ; la taille est répétée en fin de file */
            memcpy(q->data, &len, 4);
            if (q->size - tail >= 4) memcpy(q->data + tail, &len, 4);
            memcpy(q->data + 4, data, len);
            nt = e;
        } else return;
    } else if (head - tail > e) {
        memcpy(q->data + tail, &len, 4);
        memcpy(q->data + tail + 4, data, len);
        nt = tail + e;
    } else return; /* pleine : événement perdu */
    __atomic_store_n(&q->tail, nt, __ATOMIC_SEQ_CST);
    if (qport && (tail == head || __atomic_load_n(&q->head, __ATOMIC_SEQ_CST) == tail)) {
        uint32_t m[6] = {17u << 8, 24, 0, qport, 0, 0};
        ipc_post_kernel_msg(qport, m, 24);
    }
}

struct rec { uint32_t type; int32_t x, y; uint32_t code; };

static uint32_t flags;
static int px, py, held = -1;

static void post(struct nxevent *n)
{
    struct element e = {.time = now_ns(), .sender = HIDSYSTEM_ID, .count = 1, .size = 28 + sizeof *n, .type = 1,
                        .page = 0xff00, .usage = 0x17, .length = sizeof *n};
    n->x = px;
    n->y = py;
    n->time = e.time;
    n->flags = flags | 0x100; /* NX_NONCOALSESCEDMASK */
    n->service_id = HIDSYSTEM_ID;
    n->ext_flags = 0x10; /* jeton d'audit : celui du noyau (pid 0, root), cas du matériel */
    e.nx = *n;
    enqueue(&e, sizeof e);
    LOG(getenv("OPENMAC_HID_TRACE") ? 1 : 2, "HID : événement %d en (%d, %d), file %u-%u\n", n->type, px, py, q->head, q->tail);
}

/* touche de modification : masque général | masque du côté (NX_DEVICE*KEYMASK) */
static uint32_t modifier(uint32_t key, uint32_t *general)
{
    static const struct { uint8_t key; uint32_t general, side; } m[] = {
        {56, 0x20000, 0x2}, {60, 0x20000, 0x4}, {59, 0x40000, 0x1}, {62, 0x40000, 0x2000},
        {58, 0x80000, 0x20}, {61, 0x80000, 0x40}, {55, 0x100000, 0x8}, {54, 0x100000, 0x10}};
    for (size_t i = 0; i < sizeof m / sizeof *m; i++)
        if (m[i].key == key) { *general = m[i].general; return m[i].side; }
    return 0;
}

static void handle(const struct rec *r)
{
    static const int down_t[] = {1, 3, 25}, up_t[] = {2, 4, 26}, drag_t[] = {6, 7, 27};
    static uint64_t last_click;
    static int clicks, last_button = -1, cx, cy;
    static int16_t num;
    static uint8_t pressed[128];
    struct nxevent n = {0};
    if (r->type >= 1 && r->type <= 3) {
        static int ech;
        if (!ech) { const char *e = getenv("OPENMAC_ECHELLE"); ech = e && *e == '2' ? 2 : 1; } /* Retina : positions en points */
        const int W = (int)ecran_mode()->w / ech, H = (int)ecran_mode()->h / ech; /* fb.c */
        int x = r->x < 0 ? 0 : r->x > W - 1 ? W - 1 : r->x, y = r->y < 0 ? 0 : r->y > H - 1 ? H - 1 : r->y;
        int dx = x - px, dy = y - py;
        px = x;
        py = y;
        if (r->type == 1 || dx || dy) {
            n.type = held >= 0 ? drag_t[held] : 5;
            n.d.move.dx = dx;
            n.d.move.dy = dy;
            post(&n);
            if (r->type == 1) return;
            memset(&n, 0, sizeof n);
        }
        int b = r->code > 2 ? 2 : (int)r->code;
        if (r->type == 2) {
            uint64_t t = now_ns();
            bool same = b == last_button && t - last_click < 500000000ull && abs(x - cx) <= 4 && abs(y - cy) <= 4;
            clicks = same ? clicks + 1 : 1;
            last_click = t;
            last_button = b;
            cx = x;
            cy = y;
            num++;
            held = b;
        } else held = -1;
        n.type = r->type == 2 ? down_t[b] : up_t[b];
        n.d.mouse.num = num;
        n.d.mouse.click = clicks;
        n.d.mouse.pressure = r->type == 2 ? 255 : 0;
        n.d.mouse.button = (uint8_t)b;
        post(&n);
    } else if ((r->type == 4 || r->type == 5) && r->code < 128) {
        bool down = r->type == 4;
        uint32_t g = 0, side = modifier(r->code, &g);
        n.type = down ? 10 : 11;
        if (r->code == 57) { /* verrouillage majuscules : bascule à l'appui */
            if (!down) return;
            flags ^= 0x10000;
            n.type = 12;
        } else if (side) {
            static uint32_t sides;
            sides = down ? sides | side : sides & ~side;
            flags &= 0x10000;
            for (uint32_t k = 54; k <= 62; k++) {
                uint32_t kg = 0, ks = modifier(k, &kg);
                if (ks & sides) flags |= ks | kg;
            }
            n.type = 12;
        }
        n.d.key.repeat = n.type == 10 && pressed[r->code];
        n.d.key.key = (uint16_t)r->code;
        n.d.key.kbd = 40; /* clavier ANSI */
        pressed[r->code] = down;
        post(&n);
    } else if (r->type == 6) {
        n.type = 22;
        n.d.scroll.d1 = (int16_t)r->y;
        n.d.scroll.d2 = (int16_t)r->x;
        n.d.scroll.f1 = r->y * 65536;
        n.d.scroll.f2 = r->x * 65536;
        n.d.scroll.p1 = r->y * 10;
        n.d.scroll.p2 = r->x * 10;
        post(&n);
    }
}

static void *reader(void *arg)
{
    (void)arg;
    if (mkfifo(TUBE, 0600) && errno != EEXIST) LOG(0, "HID : %s : %s\n", TUBE, strerror(errno));
    int fd = open(TUBE, O_RDWR | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0) { LOG(0, "HID : %s : %s\n", TUBE, strerror(errno)); return NULL; }
    int hi = fcntl(fd, F_DUPFD_CLOEXEC, 3000); /* hors des descripteurs du programme */
    if (hi >= 0) { close(fd); fd = hi; }
    struct rec r;
    while (read(fd, &r, sizeof r) > 0) { } /* entrées périmées */
    LOG(1, "HID : lecture des entrées de %s\n", TUBE);
    for (;;) {
        struct pollfd p = {fd, POLLIN, 0};
        if (poll(&p, 1, -1) < 0 && errno != EINTR) break;
        while (read(fd, &r, sizeof r) == (ssize_t)sizeof r) handle(&r);
    }
    return NULL;
}

int32_t hid_method(uint32_t sel, const uint64_t *in, uint32_t nin, uint64_t *out, uint32_t *nout)
{
    if (sel == 0) { /* createEventQueue(type noyau, taille) -> jeton */
        if (nin < 2 || in[0] != 0 || !in[1] || in[1] > (1u << 24) || *nout < 1) return (int32_t)0xe00002c2;
        if (!q) {
            /* en-tête, données, annexe {version, en-tête de message} */
            qmap = (12 + in[1] + 4 + 24 + 4095) & ~4095ull;
            void *m = mmap(NULL, qmap, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
            if (m == MAP_FAILED) return (int32_t)0xe00002bd;
            q = m;
            q->size = (uint32_t)in[1];
            pthread_t t;
            if (!pthread_create(&t, NULL, reader, NULL)) pthread_detach(t);
        }
        out[0] = QUEUE_ID;
        *nout = 1;
        return 0;
    }
    *nout = 0;
    return sel <= 2 ? 0 : (int32_t)0xe00002c7; /* 1 destroyEventQueue, 2 tickle */
}

int hid_map(uint32_t type, uint64_t *addr, uint64_t *len)
{
    if (type != QUEUE_ID || !q) return -1;
    *addr = (uint64_t)q;
    *len = qmap;
    return 0;
}

void hid_notify_port(uint32_t port) { qport = port; }
