/* Boucle d'événements CoreFoundation (CFRunLoop) sur le thread principal :
 *  - minuterie répétitive (3 déclenchements) ;
 *  - source manuelle (version 0) signalée depuis un autre thread ;
 *  - CFMachPort recevant un message envoyé depuis un autre thread ;
 *  - bloc envoyé sur la file principale de libdispatch (servie par CFRunLoop).
 * La boucle s'arrête quand tout est arrivé ; délai de garde : 5 s. */
#include <CoreFoundation/CoreFoundation.h>
#include <dispatch/dispatch.h>
#include <mach/mach.h>
#include <pthread.h>
#include <stdio.h>
#include <unistd.h>

static CFRunLoopRef main_rl;
static CFRunLoopSourceRef manual;
static mach_port_t mport;
static int ticks, manual_hits, mach_hits, mainq_hits;

static void check_done(void)
{
    if (ticks >= 3 && manual_hits && mach_hits && mainq_hits) CFRunLoopStop(main_rl);
}

static void on_timer(CFRunLoopTimerRef t, void *info)
{
    (void)info;
    printf("  minuterie %d\n", ++ticks);
    if (ticks == 3) CFRunLoopTimerInvalidate(t);
    check_done();
}

static void on_manual(void *info)
{
    (void)info;
    manual_hits++;
    printf("  source manuelle déclenchée\n");
    check_done();
}

static void on_mach(CFMachPortRef p, void *msg, CFIndex size, void *info)
{
    (void)p; (void)info;
    mach_hits++;
    printf("  message Mach reçu (id %d, %ld octets)\n", ((mach_msg_header_t *)msg)->msgh_id, (long)size);
    check_done();
}

static void on_mainq(void *ctx)
{
    (void)ctx;
    mainq_hits++;
    printf("  bloc de la file principale exécuté (thread principal : %s)\n", pthread_main_np() ? "oui" : "non");
    check_done();
}

static void *other_thread(void *arg)
{
    (void)arg;
    usleep(50000);
    CFRunLoopSourceSignal(manual);
    CFRunLoopWakeUp(main_rl);

    usleep(50000);
    struct { mach_msg_header_t h; int v; } m = {0};
    m.h.msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND, 0);
    m.h.msgh_size = sizeof m;
    m.h.msgh_remote_port = mport;
    m.h.msgh_id = 4242;
    mach_msg(&m.h, MACH_SEND_MSG, sizeof m, 0, 0, 0, 0);

    usleep(50000);
    dispatch_async_f(dispatch_get_main_queue(), NULL, on_mainq);
    return NULL;
}

static void on_guard(CFRunLoopTimerRef t, void *info)
{
    (void)t; (void)info;
    printf("  délai de garde dépassé\n");
    CFRunLoopStop(main_rl);
}

int main(void)
{
    main_rl = CFRunLoopGetCurrent();

    CFRunLoopTimerRef timer = CFRunLoopTimerCreate(NULL, CFAbsoluteTimeGetCurrent() + 0.02, 0.03, 0, 0, on_timer, NULL);
    CFRunLoopAddTimer(main_rl, timer, kCFRunLoopDefaultMode);
    CFRunLoopTimerRef guard = CFRunLoopTimerCreate(NULL, CFAbsoluteTimeGetCurrent() + 5, 0, 0, 0, on_guard, NULL);
    CFRunLoopAddTimer(main_rl, guard, kCFRunLoopDefaultMode);

    CFRunLoopSourceContext ctx = {0};
    ctx.perform = on_manual;
    manual = CFRunLoopSourceCreate(NULL, 0, &ctx);
    CFRunLoopAddSource(main_rl, manual, kCFRunLoopDefaultMode);

    CFMachPortRef cfport = CFMachPortCreate(NULL, on_mach, NULL, NULL);
    mport = CFMachPortGetPort(cfport);
    CFRunLoopSourceRef msrc = CFMachPortCreateRunLoopSource(NULL, cfport, 0);
    CFRunLoopAddSource(main_rl, msrc, kCFRunLoopDefaultMode);

    pthread_t t;
    pthread_create(&t, NULL, other_thread, NULL);
    CFRunLoopRun();
    pthread_join(t, NULL);

    int ok = ticks == 3 && manual_hits == 1 && mach_hits == 1 && mainq_hits == 1;
    printf("CFRunLoop : %s (minuterie %d, manuelle %d, Mach %d, file principale %d)\n", ok ? "ok" : "ÉCHEC", ticks,
           manual_hits, mach_hits, mainq_hits);
    return !ok;
}
