/* Source libdispatch sur port Mach, puis file principale avec dispatch_main(). */
#include <dispatch/dispatch.h>
#include <mach/mach.h>
#include <stdio.h>
#include <stdlib.h>

static mach_port_t port;
static int received;
static dispatch_source_t src;

static void on_mach(void *ctx)
{
    (void)ctx;
    struct { mach_msg_header_t h; int v; mach_msg_trailer_t t; } m;
    while (mach_msg(&m.h, MACH_RCV_MSG | MACH_RCV_TIMEOUT, 0, sizeof m, port, 0, 0) == 0) {
        received += m.v;
        printf("  message Mach reçu (v=%d)\n", m.v);
    }
}

static void finish(void *ctx)
{
    (void)ctx;
    printf("file principale exécutée, messages : %s\n", received == 6 ? "ok" : "ÉCHEC");
    exit(received == 6 ? 0 : 1);
}

static void check(void *ctx)
{
    (void)ctx;
    dispatch_async_f(dispatch_get_main_queue(), NULL, finish);
}

int main(void)
{
    mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE, &port);
    mach_port_insert_right(mach_task_self(), port, port, MACH_MSG_TYPE_MAKE_SEND);
    src = dispatch_source_create(DISPATCH_SOURCE_TYPE_MACH_RECV, port, 0, dispatch_get_global_queue(0, 0));
    dispatch_source_set_event_handler_f(src, on_mach);
    dispatch_resume(src);
    for (int i = 1; i <= 3; i++) {
        struct { mach_msg_header_t h; int v; } m = {0};
        m.h.msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND, 0);
        m.h.msgh_size = sizeof m;
        m.h.msgh_remote_port = port;
        m.v = i;
        mach_msg(&m.h, MACH_SEND_MSG, sizeof m, 0, 0, 0, 0);
    }
    dispatch_after_f(dispatch_time(DISPATCH_TIME_NOW, 300000000), dispatch_get_global_queue(0, 0), NULL, check);
    dispatch_main();
}
