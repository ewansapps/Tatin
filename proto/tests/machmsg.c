/* Test de l'IPC Mach dans le processus. */
#include <mach/mach.h>
#include <mach/notify.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct { mach_msg_header_t h; char text[32]; } simple_msg_t;
typedef struct { mach_msg_header_t h; char text[32]; mach_msg_trailer_t t; } simple_rcv_t;
typedef struct {
    mach_msg_header_t h;
    mach_msg_body_t body;
    mach_msg_port_descriptor_t port;
    mach_msg_ool_descriptor_t ool;
} complex_msg_t;
typedef struct { complex_msg_t m; mach_msg_max_trailer_t t; } complex_rcv_t;

static int fails;
#define CHECK(c, what) do { if (c) printf("  ok   %s\n", what); else { printf("  ÉCHEC %s\n", what); fails++; } } while (0)

static mach_port_t new_port(void)
{
    mach_port_t p;
    mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE, &p);
    mach_port_insert_right(mach_task_self(), p, p, MACH_MSG_TYPE_MAKE_SEND);
    return p;
}

static mach_port_t server_port;
static void *server(void *arg)
{
    (void)arg;
    for (int i = 0; i < 1000; i++) {
        struct { mach_msg_header_t h; int v; mach_msg_trailer_t t; } in;
        if (mach_msg(&in.h, MACH_RCV_MSG, 0, sizeof in, server_port, 0, 0)) return NULL;
        struct { mach_msg_header_t h; int v; } out = {0};
        out.h.msgh_bits = MACH_MSGH_BITS(MACH_MSGH_BITS_REMOTE(in.h.msgh_bits), 0);
        out.h.msgh_size = sizeof out;
        out.h.msgh_remote_port = in.h.msgh_remote_port;
        out.h.msgh_id = in.h.msgh_id + 100;
        out.v = in.v * 2;
        mach_msg(&out.h, MACH_SEND_MSG, sizeof out, 0, 0, 0, 0);
    }
    return NULL;
}

int main(void)
{
    mach_port_t a = new_port();

    /* 1. message simple */
    simple_msg_t m = {0};
    m.h.msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND, 0);
    m.h.msgh_size = sizeof m;
    m.h.msgh_remote_port = a;
    m.h.msgh_id = 42;
    strcpy(m.text, "bonjour Mach");
    kern_return_t kr = mach_msg(&m.h, MACH_SEND_MSG, sizeof m, 0, 0, 0, 0);
    simple_rcv_t r = {0};
    kr |= mach_msg(&r.h, MACH_RCV_MSG, 0, sizeof r, a, 0, 0);
    CHECK(kr == 0 && r.h.msgh_id == 42 && !strcmp(r.text, "bonjour Mach") && r.h.msgh_local_port == a,
          "message simple");

    /* 2. délai d'attente sur file vide */
    kr = mach_msg(&r.h, MACH_RCV_MSG | MACH_RCV_TIMEOUT, 0, sizeof r, a, 50, 0);
    CHECK(kr == MACH_RCV_TIMED_OUT, "réception avec délai (file vide)");

    /* 3. message complexe : droit de port + mémoire hors ligne */
    mach_port_t b = new_port();
    char *blob = malloc(10000);
    for (int i = 0; i < 10000; i++) blob[i] = (char)(i * 7);
    complex_msg_t c = {0};
    c.h.msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND, 0) | MACH_MSGH_BITS_COMPLEX;
    c.h.msgh_size = sizeof c;
    c.h.msgh_remote_port = a;
    c.h.msgh_id = 7;
    c.body.msgh_descriptor_count = 2;
    c.port.name = b;
    c.port.disposition = MACH_MSG_TYPE_MAKE_SEND;
    c.port.type = MACH_MSG_PORT_DESCRIPTOR;
    c.ool.address = blob;
    c.ool.size = 10000;
    c.ool.copy = MACH_MSG_VIRTUAL_COPY;
    c.ool.type = MACH_MSG_OOL_DESCRIPTOR;
    kr = mach_msg(&c.h, MACH_SEND_MSG, sizeof c, 0, 0, 0, 0);
    complex_rcv_t cr = {0};
    kr |= mach_msg(&cr.m.h, MACH_RCV_MSG | MACH_RCV_TRAILER_TYPE(MACH_MSG_TRAILER_FORMAT_0) |
                   MACH_RCV_TRAILER_ELEMENTS(MACH_RCV_TRAILER_AUDIT), 0, sizeof cr, a, 0, 0);
    int same = cr.m.ool.address && cr.m.ool.address != blob && !memcmp(cr.m.ool.address, blob, 10000);
    CHECK(kr == 0 && cr.m.port.name == b && cr.m.port.disposition == MACH_MSG_TYPE_PORT_SEND && same,
          "message complexe (port + 10000 octets hors ligne)");
    CHECK(cr.t.msgh_trailer_size == sizeof(mach_msg_audit_trailer_t), "trailer d'audit");

    /* 4. ensemble de ports */
    mach_port_t set;
    mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_PORT_SET, &set);
    mach_port_move_member(mach_task_self(), a, set);
    mach_port_move_member(mach_task_self(), b, set);
    m.h.msgh_remote_port = b;
    m.h.msgh_id = 99;
    kr = mach_msg(&m.h, MACH_SEND_MSG, sizeof m, 0, 0, 0, 0);
    kr |= mach_msg(&r.h, MACH_RCV_MSG | MACH_RCV_TIMEOUT, 0, sizeof r, set, 1000, 0);
    CHECK(kr == 0 && r.h.msgh_id == 99 && r.h.msgh_local_port == b, "réception sur un ensemble de ports");

    /* 5. requêtes/réponses entre deux threads */
    server_port = new_port();
    mach_port_t reply;
    mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE, &reply);
    pthread_t t;
    pthread_create(&t, NULL, server, NULL);
    int ok = 1;
    for (int i = 0; i < 1000 && ok; i++) {
        struct { mach_msg_header_t h; int v; mach_msg_trailer_t t; } q = {0};
        q.h.msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND, MACH_MSG_TYPE_MAKE_SEND_ONCE);
        q.h.msgh_size = sizeof q.h + sizeof q.v;
        q.h.msgh_remote_port = server_port;
        q.h.msgh_local_port = reply;
        q.h.msgh_id = 500;
        q.v = i;
        kr = mach_msg(&q.h, MACH_SEND_MSG | MACH_RCV_MSG, sizeof q.h + sizeof q.v, sizeof q, reply, 0, 0);
        ok = kr == 0 && q.h.msgh_id == 600 && q.v == 2 * i;
    }
    pthread_join(t, NULL);
    CHECK(ok, "1000 allers-retours entre threads");

    /* 6. notifications : plus d'émetteurs, mort du port */
    mach_port_t notif;
    mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE, &notif);
    struct { mach_msg_header_t h; NDR_record_t ndr; uint32_t v; mach_msg_trailer_t t; } nm;
    mach_port_t ns = new_port(), prev = 0;
    kr = mach_port_request_notification(mach_task_self(), ns, MACH_NOTIFY_NO_SENDERS, 0, notif,
                                        MACH_MSG_TYPE_MAKE_SEND_ONCE, &prev);
    kr |= mach_port_deallocate(mach_task_self(), ns); /* dernier droit d'envoi */
    kr |= mach_msg(&nm.h, MACH_RCV_MSG | MACH_RCV_TIMEOUT, 0, sizeof nm, notif, 1000, 0);
    CHECK(kr == 0 && nm.h.msgh_id == MACH_NOTIFY_NO_SENDERS, "notification « plus d'émetteurs »");

    mach_port_t d = new_port();
    kr = mach_port_request_notification(mach_task_self(), d, MACH_NOTIFY_DEAD_NAME, 0, notif,
                                        MACH_MSG_TYPE_MAKE_SEND_ONCE, &prev);
    kr |= mach_port_mod_refs(mach_task_self(), d, MACH_PORT_RIGHT_RECEIVE, -1); /* le port meurt */
    kr |= mach_msg(&nm.h, MACH_RCV_MSG | MACH_RCV_TIMEOUT, 0, sizeof nm, notif, 1000, 0);
    CHECK(kr == 0 && nm.h.msgh_id == MACH_NOTIFY_DEAD_NAME && nm.v == d, "notification « port mort »");

    printf("IPC Mach : %s\n", fails ? "ÉCHEC" : "ok");
    return fails != 0;
}
