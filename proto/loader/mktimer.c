/*
 * Minuteries Mach (mk_timer_create/destroy/arm/arm_leeway/cancel, traps 91-95).
 *
 * Contrat : XNU osfmk/kern/mk_timer.c et osfmk/mach/mk_timer.h (source
 * ouverte). Une minuterie est un port avec droit de réception ; à
 * l'échéance (temps Mach absolu), le noyau lui envoie un message
 * mk_timer_expire_msg_t (en-tête + 3 mots, id 0). Utilisées par CFRunLoop.
 *
 * Ici : un timerfd Linux par minuterie, surveillé par un thread hôte. Le temps
 * Mach vaut l'horloge CLOCK_MONOTONIC_RAW en nanosecondes (voir commpage.c).
 */
#include "common.h"
#include "ipc.h"
#include <pthread.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/timerfd.h>
#include <time.h>
#include <unistd.h>

#define KERN_SUCCESS 0
#define KERN_INVALID_ARGUMENT 4
#define MAX_TIMERS 1024

struct mkt {
    uint32_t port; /* 0 : entrée libre */
    int tfd;
    bool armed;
    uint64_t deadline;
};
static struct mkt timers[MAX_TIMERS];
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static int epfd = -1;
static pthread_once_t once = PTHREAD_ONCE_INIT;

static uint64_t mach_now(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC_RAW, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

static struct mkt *find(uint32_t port)
{
    for (int i = 0; i < MAX_TIMERS; i++)
        if (timers[i].port == port && port) return &timers[i];
    return NULL;
}

/* Message d'expiration, déjà au format vu par le récepteur. */
static void expire(struct mkt *t)
{
    uint8_t msg[48] = {0};
    uint32_t bits = 17u << 8; /* local : MACH_MSG_TYPE_PORT_SEND */
    uint32_t size = sizeof msg;
    memcpy(msg, &bits, 4);
    memcpy(msg + 4, &size, 4);
    memcpy(msg + 12, &t->port, 4);
    t->armed = false;
    ipc_post_kernel_msg(t->port, msg, sizeof msg);
}

static void programme(struct mkt *t, uint64_t d)
{
    struct itimerspec its = {.it_value = {(time_t)(d / 1000000000ull), (long)(d % 1000000000ull)}};
    timerfd_settime(t->tfd, 0, &its, NULL);
}

/* timerfd suit CLOCK_MONOTONIC (corrigée par NTP), le temps Mach l'horloge
 * brute : sur quelques secondes, le réveil tombe des dizaines de µs trop tôt.
 * XNU ne sonne jamais avant l'échéance, et CFRunLoop peut alors oublier la
 * minuterie pour de bon (reprise des vidéos bloquée) : on attend le reste. */
static bool en_avance(struct mkt *t)
{
    uint64_t now = mach_now();
    if (now >= t->deadline) return false;
    programme(t, t->deadline - now);
    return true;
}

static void *watcher(void *arg)
{
    (void)arg;
    for (;;) {
        struct epoll_event evs[16];
        int n = epoll_wait(epfd, evs, 16, -1);
        for (int i = 0; i < n; i++) {
            pthread_mutex_lock(&lock);
            struct mkt *t = &timers[evs[i].data.u32];
            uint64_t v;
            /* Lecture vide : minuterie annulée ou réarmée entre-temps. */
            if (t->port && read(t->tfd, &v, 8) == 8 && t->armed && !en_avance(t)) expire(t);
            pthread_mutex_unlock(&lock);
        }
    }
    return NULL;
}

static void init(void)
{
    epfd = epoll_create1(EPOLL_CLOEXEC);
    pthread_t th;
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    pthread_create(&th, &attr, watcher, NULL);
    pthread_attr_destroy(&attr);
}

static uint32_t create(void)
{
    pthread_once(&once, init);
    uint32_t port = 0;
    if (ipc_port_allocate(1 /* RECEIVE */, &port)) return 0;
    pthread_mutex_lock(&lock);
    for (uint32_t i = 0; i < MAX_TIMERS; i++) {
        if (timers[i].port) continue;
        timers[i] = (struct mkt){.port = port, .tfd = timerfd_create(CLOCK_MONOTONIC, TFD_NONBLOCK | TFD_CLOEXEC)};
        struct epoll_event ee = {.events = EPOLLIN, .data.u32 = i};
        epoll_ctl(epfd, EPOLL_CTL_ADD, timers[i].tfd, &ee);
        pthread_mutex_unlock(&lock);
        return port;
    }
    pthread_mutex_unlock(&lock);
    LOG(0, "mk_timer : trop de minuteries\n");
    return 0;
}

static int64_t arm(uint32_t port, uint64_t deadline)
{
    pthread_mutex_lock(&lock);
    struct mkt *t = find(port);
    if (!t) { pthread_mutex_unlock(&lock); return KERN_INVALID_ARGUMENT; }
    t->armed = true;
    t->deadline = deadline;
    uint64_t now = mach_now();
    if (deadline <= now) {
        struct itimerspec off = {0};
        timerfd_settime(t->tfd, 0, &off, NULL);
        expire(t);
    } else {
        programme(t, deadline - now);
    }
    pthread_mutex_unlock(&lock);
    return KERN_SUCCESS;
}

static int64_t cancel(uint32_t port, uint64_t *result)
{
    pthread_mutex_lock(&lock);
    struct mkt *t = find(port);
    if (!t) { pthread_mutex_unlock(&lock); return KERN_INVALID_ARGUMENT; }
    uint64_t was = t->armed ? t->deadline : 0;
    t->armed = false;
    struct itimerspec off = {0};
    timerfd_settime(t->tfd, 0, &off, NULL);
    pthread_mutex_unlock(&lock);
    if (result) *result = was;
    return KERN_SUCCESS;
}

static int64_t destroy(uint32_t port)
{
    pthread_mutex_lock(&lock);
    struct mkt *t = find(port);
    if (!t) { pthread_mutex_unlock(&lock); return KERN_INVALID_ARGUMENT; }
    epoll_ctl(epfd, EPOLL_CTL_DEL, t->tfd, NULL);
    close(t->tfd);
    t->port = 0;
    pthread_mutex_unlock(&lock);
    ipc_port_mod_refs(port, 1 /* RECEIVE */, -1);
    return KERN_SUCCESS;
}

int64_t mk_timer_trap(int num, struct sc *s)
{
    switch (num) {
    case 91: return create();
    case 92: return destroy((uint32_t)s->a[0]);
    case 93: return arm((uint32_t)s->a[0], s->a[1]);
    case 94: return cancel((uint32_t)s->a[0], (uint64_t *)s->a[1]);
    case 95: return arm((uint32_t)s->a[0], s->a[2]); /* (name, flags, deadline, leeway) */
    default: return KERN_INVALID_ARGUMENT;
    }
}
