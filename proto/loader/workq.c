/*
 * Workqueues (pool de threads géré par le « noyau » pour libdispatch).
 *
 * Contrat (libpthread open source : kern/kern_internal.h, src/pthread.c ;
 * XNU bsd/pthread/workqueue_syscalls.h) :
 *  - workq_kernreturn(WQOPS_QUEUE_REQTHREADS, NULL, n, prio) : libdispatch
 *    demande n threads à la priorité `prio` (pthread_priority_t) ;
 *  - le noyau lance alors chaque thread dans start_wqthread avec
 *      rdi = pthread, rsi = port, rdx = bas de la pile, rcx = liste kevent,
 *      r8 = drapeaux WQ_FLAG_THREAD_*, r9 = nombre de kevents, rsp = pthread ;
 *    la structure pthread est placée juste au-dessus de la pile ;
 *  - workq_kernreturn(WQOPS_THREAD_RETURN) : le thread a fini, il est
 *    « garé » ; il sera relancé (WQ_FLAG_THREAD_REUSE) à la demande suivante.
 */
#include "common.h"
#include "kqueue.h"
#include "ipc.h"
#include <asm/prctl.h>
#include <pthread.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <unistd.h>

#define WQOPS_THREAD_RETURN 0x004
#define WQOPS_THREAD_KEVENT_RETURN 0x040
#define WQOPS_THREAD_WORKLOOP_RETURN 0x100
#define WQOPS_QUEUE_NEWSPISUPP 0x010
#define WQOPS_QUEUE_REQTHREADS 0x020
#define WQOPS_QUEUE_REQTHREADS2 0x030 /* groupe coopératif : les tâches async de Swift */
#define WQOPS_SET_EVENT_MANAGER_PRIORITY 0x080
#define WQOPS_SHOULD_NARROW 0x200
#define WQOPS_SETUP_DISPATCH 0x400

#define WQ_FLAG_THREAD_PRIO_QOS 0x00004000
#define WQ_FLAG_THREAD_KEVENT 0x00080000
#define WQ_FLAG_THREAD_EVENT_MANAGER 0x00100000
#define WQ_FLAG_THREAD_WORKLOOP 0x00400000
#define PRIORITY_EVENT_MANAGER 0x02000000u
#define WQ_KEVENT_LIST_LEN 16
#define WQ_KEVENT_DATA_SIZE (32u * 1024)
#define WQ_FLAG_THREAD_OVERCOMMIT 0x00010000
#define WQ_FLAG_THREAD_REUSE 0x00020000
#define WQ_FLAG_THREAD_NEWSPI 0x00040000
#define WQ_FLAG_THREAD_TSD_BASE_SET 0x00200000
#define WQ_FLAG_THREAD_COOPERATIVE 0x01000000
#define PRIORITY_COOPERATIVE 0x08000000u
#define PRIORITY_OVERCOMMIT 0x80000000u
#define PRIORITY_QOS_MASK 0x003fff00u

#define WQ_STACK_SIZE (512u << 10)
#define WQ_GUARD 4096u
/* Comme XNU : 512 threads en tout, dont 64 pour les travaux ordinaires (sans « overcommit »). Si ceux-ci se bloquent
 * tous, les files et workloops dont ils dépendent trouvent encore un thread (Mail, 1500 notifications d'un coup). */
#define WQ_MAX_THREADS 512
#define WQ_MAX_ORDINAIRES 64

extern uint64_t reg_wqthread;
extern uint32_t reg_tsd_offset, reg_pthread_size;

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t wake = PTHREAD_COND_INITIALIZER;
/* Demande de thread : drapeaux de démarrage et éventuels événements à remettre. */
struct req {
    uint32_t flags;
    int n;
    void *wl; /* workloop à servir (événements récupérés à la liaison) */
    struct kevq ev[WQ_KEVENT_LIST_LEN];
};
static struct req pending[64]; /* file circulaire */
static unsigned head, count;
static int idle, total;
static int ordinaires;                                  /* travaux ordinaires en cours ou confiés à un thread */
static uint32_t att_ord[1024]; static unsigned tete_ord, n_ord; /* ceux qui attendent : leurs drapeaux suffisent */
static bool ordinaire(const struct req *rq)
{
    return !(rq->flags & (WQ_FLAG_THREAD_OVERCOMMIT | WQ_FLAG_THREAD_KEVENT | WQ_FLAG_THREAD_WORKLOOP | WQ_FLAG_THREAD_EVENT_MANAGER));
}

/* Un thread de workqueue : pthread, pile et port fixés à sa création. */
/* Gestionnaire d'événements : comme dans XNU, un seul thread à la fois ;
 * les demandes suivantes attendent ici et sont reprises par ce thread. */
static bool mgr_busy;
static struct req mgr_q[64];
static int mgr_head, mgr_count;

struct wq_thread {
    uint64_t self, stacklow, port;
    bool started;      /* déjà entré dans le code Apple (relances : REUSE) */
    void *wl;          /* workloop auquel le thread est lié, ou NULL */
    uint32_t wl_flags;
    bool ordinaire;    /* sert un travail ordinaire (limité à WQ_MAX_ORDINAIRES) */
    bool mgr; /* sert une demande du gestionnaire d'événements */
};
static __thread struct wq_thread *t_wq;

/* Drapeaux de démarrage à partir d'une priorité pthread_priority_t. */
static uint32_t flags_from_priority(uint64_t pp)
{
    uint32_t qos_bits = (uint32_t)((pp & PRIORITY_QOS_MASK) >> 8);
    uint32_t qos = qos_bits ? (uint32_t)__builtin_ffs((int)qos_bits) : 4; /* THREAD_QOS_DEFAULT */
    uint32_t f = WQ_FLAG_THREAD_NEWSPI | WQ_FLAG_THREAD_TSD_BASE_SET | WQ_FLAG_THREAD_PRIO_QOS | qos;
    if (pp & PRIORITY_OVERCOMMIT) f |= WQ_FLAG_THREAD_OVERCOMMIT;
    if (pp & PRIORITY_COOPERATIVE) f |= WQ_FLAG_THREAD_COOPERATIVE;
    return f;
}

static __attribute__((noreturn)) void enter_wqthread(struct wq_thread *w, const struct req *rq, uint32_t extra)
{
    uint32_t flags = rq->flags | extra;
    uint64_t kl = 0, sp = w->self;
    int nev = 0;
    if (rq->n > 0) {
        /* Liste d'événements juste sous la structure pthread, zone de données
         * (32 Ko) en dessous, puis la pile (disposition de workq_setup_thread). */
        kl = w->self - WQ_KEVENT_LIST_LEN * KEVQ_SIZE;
        uint64_t data = kl - WQ_KEVENT_DATA_SIZE;
        uint32_t resid = WQ_KEVENT_DATA_SIZE;
        if (rq->wl) {
            /* Workloop : son identifiant précède la liste (keventlist[-1]). */
            resid -= 8;
            *(uint64_t *)(kl - 8) = kq_wl_id(rq->wl);
        }
        struct kevq evs[WQ_KEVENT_LIST_LEN];
        memcpy(evs, rq->ev, sizeof(struct kevq) * (size_t)rq->n);
        for (int i = 0; i < rq->n; i++) {
            if (evs[i].rcv_pending && !kevq_machport_receive(&evs[i], data, WQ_KEVENT_DATA_SIZE, &resid, true)) continue;
            kevq_to_qos_bytes(&evs[i], (uint8_t *)kl + nev * KEVQ_SIZE);
            nev++;
        }
        sp = (data + resid) & ~15ull;
    }
    w->started = true;
    /* Le thread peut arriver ici depuis le gestionnaire SIGSYS (relance
     * après THREAD_RETURN) : SIGSYS doit être débloqué avant de repartir. */
    sigset_t none;
    sigemptyset(&none);
    pthread_sigmask(SIG_SETMASK, &none, NULL);
    block_apple();
    uint64_t regs[8] = {w->self, w->port, w->stacklow, kl, flags, (uint64_t)nev, sp, reg_wqthread};
    register const uint64_t *r11 __asm__("r11") = regs;
    __asm__ volatile("mov 0(%%r11), %%rdi\n\t"
                     "mov 8(%%r11), %%rsi\n\t"
                     "mov 16(%%r11), %%rdx\n\t"
                     "mov 24(%%r11), %%rcx\n\t"
                     "mov 32(%%r11), %%r8\n\t"
                     "mov 40(%%r11), %%r9\n\t"
                     "mov 48(%%r11), %%rsp\n\t"
                     "mov 56(%%r11), %%r11\n\t"
                     "xor %%eax, %%eax\n\txor %%ebx, %%ebx\n\txor %%ebp, %%ebp\n\t"
                     "xor %%r10d, %%r10d\n\txor %%r12d, %%r12d\n\txor %%r13d, %%r13d\n\t"
                     "xor %%r14d, %%r14d\n\txor %%r15d, %%r15d\n\t"
                     "jmp *%%r11\n\t" ::"r"(r11) : "memory");
    __builtin_unreachable();
}

/* Attend une demande (verrou tenu à l'entrée) et la copie dans *out. */
static void take_request_locked(struct req *out)
{
    while (count == 0) {
        idle++;
        pthread_cond_wait(&wake, &lock);
        idle--;
    }
    *out = pending[head];
    head = (head + 1) % 64;
    count--;
}

/* Sert la demande rq (ou, si NULL, la prochaine demande en file). Une demande
 * de workloop lie d'abord le thread au workloop ; s'il n'y a finalement rien
 * à traiter, le thread passe à la demande suivante. */
static __attribute__((noreturn)) void serve(struct wq_thread *w, const struct req *first)
{
    static __thread struct req rq;
    bool have = first != NULL;
    if (have) rq = *first;
    if (!have && w->mgr) {
        /* Fin d'un passage du gestionnaire : demande en attente, ou libéré. */
        pthread_mutex_lock(&lock);
        if (mgr_count) {
            rq = mgr_q[mgr_head];
            mgr_head = (mgr_head + 1) % 64;
            mgr_count--;
            have = true;
        } else {
            mgr_busy = false;
        }
        pthread_mutex_unlock(&lock);
    }
    w->mgr = false;
    if (!have && w->ordinaire) { /* travail ordinaire fini : au suivant, ou sa place est libérée */
        pthread_mutex_lock(&lock);
        if (n_ord) {
            rq.flags = att_ord[tete_ord];
            rq.n = 0;
            rq.wl = NULL;
            tete_ord = (tete_ord + 1) % 1024;
            n_ord--;
            have = true;
        } else ordinaires--;
        pthread_mutex_unlock(&lock);
    }
    for (;;) {
        if (!have) {
            pthread_mutex_lock(&lock);
            take_request_locked(&rq);
            pthread_mutex_unlock(&lock);
        }
        have = false;
        if (!rq.wl) break;
        rq.n = kq_wl_bind(rq.wl, rq.ev, WQ_KEVENT_LIST_LEN);
        if (rq.n > 0) {
            w->wl = rq.wl;
            w->wl_flags = rq.flags;
            break;
        }
    }
    w->mgr = (rq.flags & WQ_FLAG_THREAD_EVENT_MANAGER) != 0;
    w->ordinaire = ordinaire(&rq);
    enter_wqthread(w, &rq, w->started ? WQ_FLAG_THREAD_REUSE : 0);
}

static void *host_wq_thread(void *p)
{
    static __thread struct req first;
    first = *(struct req *)p;
    free(p);
    struct wq_thread *w = calloc(1, sizeof *w);
    size_t pth = (reg_pthread_size + 4095) & ~4095u;
    uint8_t *base = mmap(NULL, WQ_GUARD + WQ_STACK_SIZE + pth, PROT_READ | PROT_WRITE,
                         MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    mprotect(base, WQ_GUARD, PROT_NONE);
    w->stacklow = (uint64_t)base + WQ_GUARD;
    w->self = w->stacklow + WQ_STACK_SIZE;
    w->port = ipc_kobject_new(KOBJ_THREAD);
    t_wq = w;
    t_thread_port = (uint32_t)w->port;
    thread_altstack();
    syscall(SYS_arch_prctl, ARCH_SET_GS, w->self + reg_tsd_offset);
    sud_enable();
    LOG(2, "thread de workqueue créé : pthread %#lx, drapeaux %#x, %d événement(s)\n", w->self,
        first.flags, first.n);
    serve(w, &first);
}

static void spawn(const struct req *rq)
{
    struct req *copy = malloc(sizeof *copy);
    *copy = *rq;
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    pthread_attr_setstacksize(&attr, 1 << 18);
    pthread_t t;
    if (pthread_create(&t, &attr, host_wq_thread, copy) == 0) total++;
    else free(copy);
    pthread_attr_destroy(&attr);
}

/* Confie une demande à un thread garé, ou crée un thread (verrou tenu). */
static void submit_locked(const struct req *rq)
{
    if (rq->flags & WQ_FLAG_THREAD_EVENT_MANAGER) {
        if (mgr_busy) {
            if (mgr_count < 64) mgr_q[(mgr_head + mgr_count++) % 64] = *rq;
            else LOG(0, "workqueue : file du gestionnaire saturée\n");
            return;
        }
        mgr_busy = true;
    }
    if (ordinaire(rq)) {
        if (ordinaires >= WQ_MAX_ORDINAIRES) {
            if (n_ord < 1024) att_ord[(tete_ord + n_ord++) % 1024] = rq->flags;
            else LOG(0, "workqueue saturée : demande perdue\n");
            return;
        }
        ordinaires++;
    }
    if (idle > (int)count && count < 64) {
        pending[(head + count) % 64] = *rq;
        count++;
        pthread_cond_signal(&wake);
    } else if (total < WQ_MAX_THREADS) {
        spawn(rq);
    } else if (count < 64) {
        pending[(head + count) % 64] = *rq; /* servie par le prochain thread libéré */
        count++;
    } else {
        LOG(0, "workqueue saturée : demande perdue\n");
    }
}

static void request_threads(int n, uint64_t pp)
{
    struct req rq = {.flags = flags_from_priority(pp), .n = 0};
    pthread_mutex_lock(&lock);
    for (int i = 0; i < n; i++) submit_locked(&rq);
    pthread_mutex_unlock(&lock);
}

/* Événements du kqueue de la workqueue : un thread « kevent » les traitera.
 * Sans QoS propre, ils vont au thread gestionnaire d'événements. */
void workq_deliver_kevents(const struct kevq *evs, int n)
{
    struct req rq = {.n = n > WQ_KEVENT_LIST_LEN ? WQ_KEVENT_LIST_LEN : n};
    memcpy(rq.ev, evs, sizeof(struct kevq) * (size_t)rq.n);
    uint64_t pp = (uint32_t)evs[0].qos;
    if ((pp & PRIORITY_QOS_MASK) == 0 || (pp & PRIORITY_EVENT_MANAGER))
        rq.flags = WQ_FLAG_THREAD_NEWSPI | WQ_FLAG_THREAD_TSD_BASE_SET | WQ_FLAG_THREAD_EVENT_MANAGER;
    else
        rq.flags = flags_from_priority(pp);
    rq.flags |= WQ_FLAG_THREAD_KEVENT;
    LOG(2, "workqueue : %d événement(s) à remettre (drapeaux %#x)\n", rq.n, rq.flags);
    pthread_mutex_lock(&lock);
    submit_locked(&rq);
    pthread_mutex_unlock(&lock);
}

/* Un workloop a besoin d'un thread (demande de thread ou knote déclenché). */
void workq_request_workloop(void *wl, uint64_t pp)
{
    struct req rq = {.flags = flags_from_priority(pp) | WQ_FLAG_THREAD_KEVENT | WQ_FLAG_THREAD_WORKLOOP,
                     .wl = wl};
    LOG(2, "workqueue : thread demandé pour le workloop %#lx (drapeaux %#x)\n", kq_wl_id(wl), rq.flags);
    pthread_mutex_lock(&lock);
    submit_locked(&rq);
    pthread_mutex_unlock(&lock);
}

void workq_kernreturn(struct sc *s)
{
    int op = (int)s->a[0];
    switch (op) {
    case WQOPS_QUEUE_REQTHREADS2:
    case WQOPS_QUEUE_REQTHREADS:
        LOG(2, "workqueue : %d thread(s) demandé(s), priorité %#lx\n", (int)s->a[2], s->a[3]);
        request_threads((int)s->a[2], s->a[3]);
        break;
    case WQOPS_THREAD_KEVENT_RETURN:
        /* Les événements rendus sont des changements à appliquer. */
        workq_kevent_return((const void *)s->a[1], (int)s->a[2]);
        /* fallthrough */
    case WQOPS_THREAD_RETURN: {
        struct wq_thread *w = t_wq;
        if (!w) { s->err = 22; return; }
        serve(w, NULL);
    }
    case WQOPS_THREAD_WORKLOOP_RETURN: {
        /* Changements appliqués au workloop lié ; s'il reste des événements,
         * le thread repart aussitôt avec eux, sinon il est délié et garé. */
        struct wq_thread *w = t_wq;
        if (!w || !w->wl) { s->err = 22; return; }
        static __thread struct req rq;
        rq.flags = w->wl_flags;
        rq.wl = w->wl;
        rq.n = kq_wl_return(w->wl, (const void *)s->a[1], (int)s->a[2], rq.ev, WQ_KEVENT_LIST_LEN);
        if (rq.n > 0) enter_wqthread(w, &rq, WQ_FLAG_THREAD_REUSE);
        w->wl = NULL;
        serve(w, NULL);
    }
    case WQOPS_QUEUE_NEWSPISUPP:
    case WQOPS_SET_EVENT_MANAGER_PRIORITY:
    case WQOPS_SETUP_DISPATCH:
        break;
    case WQOPS_SHOULD_NARROW:
        s->rv = 0;
        break;
    default:
        LOG(1, "workq_kernreturn : opération %#x non gérée\n", op);
        s->err = 45; /* ENOTSUP */
    }
}
