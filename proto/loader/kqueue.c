/*
 * kqueue / kevent de Darwin, construits sur epoll.
 *
 * Contrat : page de manuel kqueue(2) et <sys/event.h> (XNU, source ouverte).
 *  - chaque kqueue Darwin est un descripteur epoll Linux ;
 *  - chaque « knote » (ident, filtre[, udata]) surveille un descripteur
 *    Linux : timerfd (EVFILT_TIMER), eventfd (EVFILT_USER) ou une copie du
 *    descripteur observé (EVFILT_READ / EVFILT_WRITE) ;
 *  - les filtres sans équivalent (ports Mach, processus, signaux, vnodes...)
 *    sont acceptés mais ne se déclenchent jamais pour l'instant ;
 *  - le kqueue de la workqueue (KEVENT_FLAG_WORKQ) est surveillé par un
 *    thread dédié qui remet les événements à libdispatch en lançant des
 *    threads de workqueue (voir workq.c) ;
 *  - les workloops (kevent_id) sont des kqueues identifiés par un nombre
 *    64 bits. Un seul thread de workqueue les « sert » à la fois ; une
 *    demande de thread (EVFILT_WORKLOOP + NOTE_WL_THREAD_REQUEST) ou un
 *    knote déclenché réveille un thread lié au workloop. Contrat : XNU
 *    bsd/kern/kern_event.c (filt_wl*, kevent_id, kqworkloop_*). Non gérés :
 *    héritage de priorité (sans effet ici), NOTE_WL_SYNC_IPC.
 */
#include "common.h"
#include "kqueue.h"
#include "ipc.h"
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/eventfd.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <sys/timerfd.h>
#include <time.h>
#include <unistd.h>

#define EVFILT_READ (-1)
#define EVFILT_WRITE (-2)
#define EVFILT_TIMER (-7)
#define EVFILT_MACHPORT (-8)
#define EVFILT_USER (-10)
#define EVFILT_SOCK (-13)
#define NOTE_CONNRESET 0x1u
#define NOTE_READCLOSED 0x2u
#define NOTE_WRITECLOSED 0x4u
#define NOTE_TIMEOUT 0x8u
#define NOTE_CONNECTED 0x800u
#define NOTE_DISCONNECTED 0x1000u
#define EVFILT_WORKLOOP (-17)
#define MACH_RCV_MSG 0x2
#define MACH_RCV_LARGE 0x4
#define MACH_RCV_TOO_LARGE 0x10004004

#define EV_ADD 0x0001
#define EV_DELETE 0x0002
#define EV_ENABLE 0x0004
#define EV_DISABLE 0x0008
#define EV_ONESHOT 0x0010
#define EV_CLEAR 0x0020
#define EV_RECEIPT 0x0040
#define EV_DISPATCH 0x0080
#define EV_UDATA_SPECIFIC 0x0100
#define EV_ERROR 0x4000
#define EV_EOF 0x8000

#define KEVENT_FLAG_IMMEDIATE 0x1
#define KEVENT_FLAG_ERROR_EVENTS 0x2
#define KEVENT_FLAG_STACK_DATA 0x8
#define KEVENT_FLAG_WORKQ 0x20
#define KEVENT_FLAG_WORKLOOP 0x400
#define KEVENT_FLAG_DYNAMIC_KQ_MUST_EXIST 0x20000
#define KEVENT_FLAG_DYNAMIC_KQ_MUST_NOT_EXIST 0x40000

#define NOTE_WL_THREAD_REQUEST 0x1u
#define NOTE_WL_SYNC_WAIT 0x4u
#define NOTE_WL_SYNC_WAKE 0x8u
#define NOTE_WL_COMMANDS_MASK 0x8000000fu
#define NOTE_WL_UPDATE_QOS 0x10u
#define NOTE_WL_END_OWNERSHIP 0x20u
#define NOTE_WL_DISCOVER_OWNER 0x80u
#define NOTE_WL_IGNORE_ESTALE 0x100u
#define NOTE_WL_UPDATES_MASK 0x1f0u
#define EV_EXTIDX_WL_ADDR 1
#define EV_EXTIDX_WL_MASK 2
#define EV_EXTIDX_WL_VALUE 3

#define D_ENOENT 2
#define D_EXDEV 18
#define D_EEXIST 17
#define D_EINVAL 22
#define D_EALREADY 37
#define D_ENOTSUP 45
#define D_ESTALE 70

#define NOTE_SECONDS 0x1
#define NOTE_USECONDS 0x2
#define NOTE_NSECONDS 0x4
#define NOTE_ABSOLUTE 0x8
#define NOTE_MACH_CONTINUOUS_TIME 0x80
#define NOTE_MACHTIME 0x100
#define NOTE_TRIGGER 0x01000000u
#define NOTE_FFCTRLMASK 0xc0000000u
#define NOTE_FFLAGSMASK 0x00ffffffu

struct knote {
    struct kq *kq;
    struct kevq ev;        /* dernière description fournie par le programme */
    bool enabled, armed;   /* armed : inscrit dans epoll */
    int lfd;               /* descripteur Linux surveillé, -1 si aucun */
    uint32_t user_fflags;
    int waiting;           /* threads bloqués sur ce knote (NOTE_WL_SYNC_WAIT) */
    bool attend;           /* socket TCP pas encore connectée (Linux la dirait « raccrochée ») */
    bool fini;             /* EVFILT_SOCK : plus rien à annoncer */
    bool dead;             /* supprimé pendant qu'un thread attendait */
    pthread_cond_t cv;
    struct knote *next;
};

struct kq {
    int epfd;
    bool workq;
    pthread_mutex_t lock;
    struct knote *knotes;
    /* workloops */
    bool workloop;
    uint64_t wl_id;
    bool servicing, requested; /* thread lié / thread demandé */
    pid_t servicer;
    uint32_t servicer_port, owner; /* propriétaire (dispatch_sync) : port du thread, 0 si aucun */
    struct knote *tr;          /* knote de demande de thread */
    bool tr_active;
    int liens;                 /* appels en cours qui utilisent ce workloop (verrou de la table) */
    bool explicite;            /* créé par kqueue_workloop_ctl : vit jusqu'à sa destruction explicite */
    bool mort;                 /* retiré de la table, descripteur fermé */
    struct kq *wl_next;
};

#define MAX_KQ_FD 4096
static struct kq *kq_by_fd[MAX_KQ_FD];
static uint8_t fd_surveilles[65536 / 8]; /* descripteurs ayant eu un knote READ/WRITE */
static struct kq workq_kq = {.epfd = -1, .workq = true, .lock = PTHREAD_MUTEX_INITIALIZER};
static pthread_once_t workq_once = PTHREAD_ONCE_INIT;

/* ---------------- conversions de formats ---------------------------------- */

/* struct kevent (32 o), kevent64_s (48 o), kevent_qos_s (72 o) */
enum fmt { F_KEVENT, F_KEVENT64, F_QOS };
static size_t fmt_size(enum fmt f) { return f == F_KEVENT ? 32 : f == F_KEVENT64 ? 48 : KEVQ_SIZE; }

static void ev_in(enum fmt f, const uint8_t *p, struct kevq *e)
{
    memset(e, 0, sizeof *e);
    memcpy(&e->ident, p, 8);
    memcpy(&e->filter, p + 8, 2);
    memcpy(&e->flags, p + 10, 2);
    if (f == F_QOS) {
        memcpy(&e->qos, p + 12, 4);
        memcpy(&e->udata, p + 16, 8);
        memcpy(&e->fflags, p + 24, 4);
        memcpy(&e->xflags, p + 28, 4);
        memcpy(&e->data, p + 32, 8);
        memcpy(e->ext, p + 40, 32);
    } else {
        memcpy(&e->fflags, p + 12, 4);
        memcpy(&e->data, p + 16, 8);
        memcpy(&e->udata, p + 24, 8);
        if (f == F_KEVENT64) memcpy(e->ext, p + 32, 16);
    }
}

static void ev_out(enum fmt f, uint8_t *p, const struct kevq *e)
{
    memset(p, 0, fmt_size(f));
    memcpy(p, &e->ident, 8);
    memcpy(p + 8, &e->filter, 2);
    memcpy(p + 10, &e->flags, 2);
    if (f == F_QOS) {
        memcpy(p + 12, &e->qos, 4);
        memcpy(p + 16, &e->udata, 8);
        memcpy(p + 24, &e->fflags, 4);
        memcpy(p + 28, &e->xflags, 4);
        memcpy(p + 32, &e->data, 8);
        memcpy(p + 40, e->ext, 32);
    } else {
        memcpy(p + 12, &e->fflags, 4);
        memcpy(p + 16, &e->data, 8);
        memcpy(p + 24, &e->udata, 8);
        if (f == F_KEVENT64) memcpy(p + 32, e->ext, 16);
    }
}

void kevq_to_qos_bytes(const struct kevq *e, void *out) { ev_out(F_QOS, out, e); }

/* ---------------- knotes ---------------------------------------------------- */

static struct knote *find(struct kq *kq, const struct kevq *e)
{
    for (struct knote *k = kq->knotes; k; k = k->next) {
        if (k->ev.ident != e->ident || k->ev.filter != e->filter) continue;
        if ((e->flags & EV_UDATA_SPECIFIC) && k->ev.udata != e->udata) continue;
        return k;
    }
    return NULL;
}

/* Événements traités par un autre thread que celui qui les récupère :
 * délivrance unique, réarmement au retour du thread de workqueue. */
static bool deferred(const struct kq *kq) { return kq->workq || kq->workloop; }

/* EV_CLEAR sur un descripteur : un événement par arrivée (front), pas tant
 * qu'il reste des données. */
static bool front(const struct knote *k)
{
    return (k->ev.flags & EV_CLEAR) && !(k->ev.flags & (EV_ONESHOT | EV_DISPATCH)) && !deferred(k->kq) &&
           (k->ev.filter == EVFILT_READ || k->ev.filter == EVFILT_WRITE);
}

static uint32_t interet(const struct knote *k)
{
    if (k->ev.filter == EVFILT_SOCK) { /* chaque état n'est annoncé qu'une fois (user_fflags : déjà annoncés) */
        uint32_t reste = k->ev.fflags & ~k->user_fflags;
        return (reste & NOTE_CONNECTED ? EPOLLOUT : 0) | (reste & NOTE_READCLOSED ? EPOLLRDHUP : 0);
    }
    return k->ev.filter == EVFILT_WRITE ? EPOLLOUT : EPOLLIN;
}

static bool sur_fd(const struct knote *k)
{
    return k->ev.filter == EVFILT_READ || k->ev.filter == EVFILT_WRITE || k->ev.filter == EVFILT_SOCK;
}

/* Socket TCP jamais connectée ni en écoute : epoll la donnerait prête (EPOLLHUP). */
static bool pas_connectee(int fd, int ident)
{
    struct tcp_info ti;
    socklen_t l = sizeof ti;
    return !net_tentee(ident) && !getsockopt(fd, IPPROTO_TCP, TCP_INFO, &ti, &l) && ti.tcpi_state == TCP_CLOSE;
}

/* Inscrit ou retire le knote d'epoll selon son état. */
static void arm(struct knote *k)
{
    bool want = k->enabled && k->lfd >= 0 && !k->attend && !k->fini;
    if (want == k->armed) return;
    if (!want) {
        epoll_ctl(k->kq->epfd, EPOLL_CTL_DEL, k->lfd, NULL);
        k->armed = false;
        return;
    }
    struct epoll_event ee = {.data.ptr = k};
    ee.events = interet(k);
    /* Délivrance unique puis réarmement explicite : pour le kqueue de la
     * workqueue (l'événement est traité par un autre thread) et pour
     * EV_ONESHOT / EV_DISPATCH. */
    if (deferred(k->kq) || (k->ev.flags & (EV_ONESHOT | EV_DISPATCH))) ee.events |= EPOLLONESHOT;
    if (front(k)) ee.events |= EPOLLET;
    if (epoll_ctl(k->kq->epfd, EPOLL_CTL_ADD, k->lfd, &ee) == 0) k->armed = true;
}

static void rearm(struct knote *k)
{
    if (!k->armed || k->lfd < 0) return;
    struct epoll_event ee = {.data.ptr = k};
    ee.events = interet(k);
    if (deferred(k->kq) || (k->ev.flags & (EV_ONESHOT | EV_DISPATCH))) ee.events |= EPOLLONESHOT;
    if (front(k)) ee.events |= EPOLLET;
    epoll_ctl(k->kq->epfd, EPOLL_CTL_MOD, k->lfd, &ee);
}

static void destroy(struct knote *k)
{
    struct knote **pp = &k->kq->knotes;
    while (*pp && *pp != k) pp = &(*pp)->next;
    if (*pp) *pp = k->next;
    if (k->lfd >= 0) {
        if (k->armed) epoll_ctl(k->kq->epfd, EPOLL_CTL_DEL, k->lfd, NULL);
        close(k->lfd);
    }
    if (k->kq->tr == k) {
        k->kq->tr = NULL;
        k->kq->tr_active = false;
    }
    if (k->waiting) {
        /* Supprimer une attente synchrone la réveille ; le dernier thread
         * réveillé libère le knote. */
        k->dead = true;
        k->ev.fflags |= NOTE_WL_SYNC_WAKE;
        pthread_cond_broadcast(&k->cv);
        return;
    }
    free(k);
}

/* Programme la minuterie d'un knote EVFILT_TIMER selon data/fflags. */
static int timer_program(struct knote *k)
{
    uint64_t v = (uint64_t)k->ev.data, ns;
    uint32_t ff = k->ev.fflags;
    if (ff & (NOTE_MACHTIME | NOTE_NSECONDS)) ns = v; /* unité Mach = ns */
    else if (ff & NOTE_USECONDS) ns = v * 1000;
    else if (ff & NOTE_SECONDS) ns = v * 1000000000ull;
    else ns = v * 1000000ull; /* millisecondes par défaut */

    struct itimerspec its = {0};
    if (ff & NOTE_ABSOLUTE) {
        /* Échéance absolue : en temps Mach (NOTE_MACHTIME, horloge monotone brute
         * de la commpage), sinon en heure réelle, même avec NOTE_MACH_CONTINUOUS_TIME
         * (dispatch_walltime : l'horloge de la barre de menus). Convertie en délai. */
        struct timespec now;
        clock_gettime((ff & NOTE_MACHTIME) ? CLOCK_MONOTONIC_RAW : CLOCK_REALTIME, &now);
        uint64_t now_ns = (uint64_t)now.tv_sec * 1000000000ull + (uint64_t)now.tv_nsec;
        uint64_t delta = ns > now_ns ? ns - now_ns : 1;
        its.it_value.tv_sec = (time_t)(delta / 1000000000ull);
        its.it_value.tv_nsec = (long)(delta % 1000000000ull);
    } else {
        if (ns == 0) ns = 1;
        its.it_value.tv_sec = (time_t)(ns / 1000000000ull);
        its.it_value.tv_nsec = (long)(ns % 1000000000ull);
        if (!(k->ev.flags & EV_ONESHOT)) its.it_interval = its.it_value;
    }
    return timerfd_settime(k->lfd, 0, &its, NULL) ? errno_to_darwin(errno) : 0;
}

static void user_fflags_update(struct knote *k, uint32_t ff)
{
    uint32_t v = ff & NOTE_FFLAGSMASK;
    switch (ff & NOTE_FFCTRLMASK) {
    case 0x40000000u: k->user_fflags &= v; break; /* NOTE_FFAND */
    case 0x80000000u: k->user_fflags |= v; break; /* NOTE_FFOR */
    case 0xc0000000u: k->user_fflags = v; break;  /* NOTE_FFCOPY */
    default: break;
    }
}

static void wl_kick_locked(struct kq *kq);
static void wl_master_arm(struct kq *kq, int op);

/* Knote EVFILT_WORKLOOP (filt_wlattach / filt_wltouch / filt_wlallow_drop). */
static int apply_wl(struct kq *kq, struct kevq *e)
{
    if (!kq->workloop) return D_ENOTSUP;
    uint32_t cmd = e->fflags & NOTE_WL_COMMANDS_MASK;
    int err = 0;
    uint32_t owner = kq->owner;
    if (e->ext[EV_EXTIDX_WL_ADDR]) {
        /* Anti-rebond : l'état de la file doit valoir ce que l'appelant a vu. */
        uint64_t v = __atomic_load_n((const uint64_t *)e->ext[EV_EXTIDX_WL_ADDR], __ATOMIC_SEQ_CST);
        uint64_t mask = e->ext[EV_EXTIDX_WL_MASK], want = e->ext[EV_EXTIDX_WL_VALUE];
        e->ext[EV_EXTIDX_WL_VALUE] = v;
        if ((v & mask) != (want & mask)) err = D_ESTALE;
        else if (e->fflags & NOTE_WL_DISCOVER_OWNER) owner = (uint32_t)v & ~3u ? (uint32_t)v & ~3u : owner;
    }
    /* Propriétaire (filt_wlupdate) : tant qu'un thread tient la file par
     * dispatch_sync, aucun autre thread n'est lancé pour la servir. */
    if ((e->fflags & NOTE_WL_END_OWNERSHIP) && owner == (t_thread_port & ~3u)) owner = 0;
    if (kq->servicing && owner == (kq->servicer_port & ~3u)) owner = 0;
    if (owner != kq->owner) {
        kq->owner = owner;
        if (!owner && !kq->servicing) {
            wl_master_arm(kq, EPOLL_CTL_MOD);
            if (kq->tr_active) wl_kick_locked(kq);
        }
    }
    bool hide_stale = err == D_ESTALE && (e->fflags & NOTE_WL_IGNORE_ESTALE);
    struct knote *k = find(kq, e);
    if (e->flags & EV_DELETE) {
        /* EV_ADD|EV_DELETE : suppression « douce », sans ENOENT. */
        if (!k) return (e->flags & EV_ADD) ? 0 : D_ENOENT;
        if (err) return hide_stale ? 0 : err;
        destroy(k);
        return 0;
    }
    if (err) return hide_stale ? 0 : err;
    if (!k) {
        if (!(e->flags & EV_ADD)) return D_ENOENT;
        if (cmd == NOTE_WL_THREAD_REQUEST) {
            if (e->ident != kq->wl_id) return D_EINVAL;
            if (kq->tr) return D_EALREADY;
        } else if (cmd == 0x80000000u) {
            return 0; /* NOTE_WL_SYNC_IPC : transfert de priorité, sans objet ici */
        } else if (cmd != NOTE_WL_SYNC_WAIT && cmd != NOTE_WL_SYNC_WAKE) {
            LOG(1, "workloop : commande %#x non gérée\n", cmd);
            return D_EINVAL;
        }
        k = calloc(1, sizeof *k);
        k->kq = kq;
        k->ev = *e;
        k->lfd = -1;
        k->enabled = true;
        pthread_cond_init(&k->cv, NULL);
        k->next = kq->knotes;
        kq->knotes = k;
        if (cmd == NOTE_WL_THREAD_REQUEST) {
            k->ev.flags |= EV_CLEAR; /* la délivrance consomme la demande */
            kq->tr = k;
        }
    } else {
        k->ev.fflags = (k->ev.fflags & ~NOTE_WL_UPDATES_MASK) | e->fflags;
        memcpy(k->ev.ext, e->ext, sizeof e->ext);
        if (e->fflags & NOTE_WL_UPDATE_QOS) k->ev.qos = e->qos;
    }
    if (cmd == NOTE_WL_THREAD_REQUEST) {
        kq->tr_active = true;
        wl_kick_locked(kq);
    } else if (cmd == NOTE_WL_SYNC_WAKE) {
        if (k->waiting) pthread_cond_broadcast(&k->cv);
    } else if (cmd == NOTE_WL_SYNC_WAIT) {
        /* Attente synchrone : jusqu'à un NOTE_WL_SYNC_WAKE ou la suppression. */
        k->waiting++;
        while (!(k->ev.fflags & NOTE_WL_SYNC_WAKE)) pthread_cond_wait(&k->cv, &kq->lock);
        if (--k->waiting == 0 && k->dead) free(k);
    }
    return 0;
}

/* Applique un changement. Renvoie 0 ou un errno Darwin. Verrou tenu. */
static int apply(struct kq *kq, struct kevq *e)
{
    LOG(2, "kevent%s : filtre %d ident %#lx drapeaux %#x fflags %#x data %ld qos %#x ext %#lx/%#lx/%#lx\n",
        kq->workq ? " (workq)" : kq->workloop ? " (workloop)" : "", e->filter, e->ident, e->flags, e->fflags,
        e->data, e->qos, e->ext[1], e->ext[2], e->ext[3]);
    if (e->filter == EVFILT_WORKLOOP) return apply_wl(kq, e);
    struct knote *k = find(kq, e);
    if (e->flags & EV_DELETE) {
        if (!k) return 2; /* ENOENT */
        destroy(k);
        return 0;
    }
    if (!k) {
        if (!(e->flags & EV_ADD)) return 2;
        k = calloc(1, sizeof *k);
        k->kq = kq;
        k->ev = *e;
        k->lfd = -1;
        switch (e->filter) {
        case EVFILT_READ:
        case EVFILT_WRITE:
        case EVFILT_SOCK:
            k->lfd = fcntl((int)e->ident, F_DUPFD_CLOEXEC, 512);
            if (k->lfd < 0) { free(k); return 9; } /* EBADF */
            k->attend = pas_connectee(k->lfd, (int)e->ident);
            if (e->ident < 65536) __atomic_or_fetch(&fd_surveilles[e->ident / 8], (uint8_t)(1 << (e->ident & 7)), __ATOMIC_RELAXED);
            break;
        case EVFILT_TIMER:
            k->lfd = timerfd_create(CLOCK_MONOTONIC, TFD_NONBLOCK | TFD_CLOEXEC);
            break;
        case EVFILT_USER:
            k->lfd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
            break;
        case EVFILT_MACHPORT: {
            int efd = ipc_port_eventfd((uint32_t)e->ident);
            if (efd < 0) { free(k); return 22; } /* EINVAL : nom invalide */
            k->lfd = fcntl(efd, F_DUPFD_CLOEXEC, 512);
            break;
        }
        default:
            LOG(2, "kevent : filtre %d accepté sans source d'événements\n", e->filter);
            break;
        }
        k->next = kq->knotes;
        kq->knotes = k;
    } else if (e->flags & EV_ADD) {
        /* Mise à jour d'un knote existant : nouveaux paramètres. */
        uint32_t keep = k->user_fflags;
        k->ev.flags = e->flags;
        k->ev.fflags = e->fflags;
        k->ev.data = e->data;
        k->ev.udata = e->udata;
        k->ev.qos = e->qos;
        memcpy(k->ev.ext, e->ext, sizeof e->ext);
        k->user_fflags = keep;
    }
    if (e->flags & (EV_ADD | EV_ENABLE)) k->enabled = !(e->flags & EV_DISABLE);
    if (e->flags & EV_DISABLE) k->enabled = false;
    if (k->ev.filter == EVFILT_TIMER && (e->flags & EV_ADD)) {
        int r = timer_program(k);
        if (r) return r;
    }
    if (k->ev.filter == EVFILT_USER) {
        user_fflags_update(k, e->fflags);
        if (e->fflags & NOTE_TRIGGER) {
            uint64_t one = 1;
            if (write(k->lfd, &one, 8) < 0) { /* compteur déjà élevé : sans importance */ }
        }
    }
    bool was_armed = k->armed;
    arm(k);
    if (was_armed && k->armed && (e->flags & EV_ENABLE)) rearm(k);
    return 0;
}

/* Lit l'état d'un knote prêt et remplit l'événement à renvoyer.
 * Renvoie false si l'événement était factice (rien à délivrer). */
static bool fill_event(struct knote *k, uint32_t epev, struct kevq *out)
{
    *out = k->ev;
    /* Seuls les drapeaux qui décrivent le knote sont renvoyés. EV_VANISHED
     * est une demande en entrée ; en sortie il signifierait que la source a
     * disparu. */
    out->flags = (uint16_t)(k->ev.flags & (EV_ONESHOT | EV_CLEAR | EV_DISPATCH | EV_UDATA_SPECIFIC));
    out->data = 0;
    switch (k->ev.filter) {
    case EVFILT_READ: {
        int n = 0;
        if (ioctl(k->lfd, FIONREAD, &n) == 0) out->data = n;
        else out->data = 1; /* socket en écoute : connexion à accepter */
        if (epev & (EPOLLHUP | EPOLLRDHUP | EPOLLERR)) out->flags |= EV_EOF;
        else if (!n) { /* fermée à moitié par l'autre bout : fin de flux */
            int ty = 0;
            socklen_t l = sizeof ty;
            char c;
            if (!getsockopt(k->lfd, SOL_SOCKET, SO_TYPE, &ty, &l) && ty == SOCK_STREAM && out->data == 0 &&
                recv(k->lfd, &c, 1, MSG_PEEK | MSG_DONTWAIT) == 0) out->flags |= EV_EOF;
        }
        break;
    }
    case EVFILT_WRITE:
        out->data = 65536;
        if (epev & (EPOLLHUP | EPOLLERR)) out->flags |= EV_EOF;
        break;
    case EVFILT_SOCK: { /* filt_sockev_common */
        int err = net_erreur((int)k->ev.ident, false);
        uint32_t etat = 0;
        struct sockaddr_storage ss;
        socklen_t l = sizeof ss;
        bool co = getpeername(k->lfd, (struct sockaddr *)&ss, &l) == 0;
        if (co && (epev & EPOLLOUT) && !err) etat |= NOTE_CONNECTED;
        if (epev & (EPOLLRDHUP | EPOLLHUP)) etat |= NOTE_READCLOSED;
        if (epev & (EPOLLHUP | EPOLLERR)) { etat |= NOTE_WRITECLOSED | NOTE_DISCONNECTED; k->fini = true; }
        if (err) etat |= err == 60 ? NOTE_TIMEOUT : NOTE_CONNRESET; /* ETIMEDOUT */
        etat &= k->ev.fflags & ~k->user_fflags;
        if (!etat && !err) return false;
        k->user_fflags |= etat;
        out->fflags = etat;
        if (err) { out->flags |= EV_EOF; out->data = err; }
        break;
    }
    case EVFILT_TIMER: {
        uint64_t n;
        if (read(k->lfd, &n, 8) != 8) return false;
        if ((k->ev.fflags & (NOTE_ABSOLUTE | NOTE_MACHTIME)) == (NOTE_ABSOLUTE | NOTE_MACHTIME)) {
            /* réveil en avance sur le temps Mach (voir mktimer.c) : attendre le reste */
            struct timespec now;
            clock_gettime(CLOCK_MONOTONIC_RAW, &now);
            if ((uint64_t)now.tv_sec * 1000000000ull + (uint64_t)now.tv_nsec < (uint64_t)k->ev.data) {
                timer_program(k);
                return false;
            }
        }
        out->data = (int64_t)n;
        break;
    }
    case EVFILT_MACHPORT: {
        uint32_t option = k->ev.fflags, size = 0, ready = 0;
        if (deferred(k->kq) && (option & MACH_RCV_MSG)) {
            /* La réception se fera dans le thread de workqueue choisi. */
            if (ipc_kevent_receive((uint32_t)k->ev.ident, 0, NULL, 0, &size, &ready) == 0x10004003) return false;
            out->rcv_pending = true;
            break;
        }
        if ((option & MACH_RCV_MSG) && k->ev.ext[1]) {
            int r = ipc_kevent_receive((uint32_t)k->ev.ident, option, (uint8_t *)k->ev.ext[0],
                                       (uint32_t)k->ev.ext[1], &size, &ready);
            if (r == 0x10004003) return false; /* plus de message */
            out->fflags = (uint32_t)r;
            out->ext[1] = size;
            out->data = r == MACH_RCV_TOO_LARGE ? ready : 0;
        } else {
            int r = ipc_kevent_receive((uint32_t)k->ev.ident, 0, NULL, 0, &size, &ready);
            if (r == 0x10004003) return false;
            out->data = ready; /* nom du port qui a un message ; ext[1] inchangé */
        }
        break;
    }
    case EVFILT_USER: {
        uint64_t n;
        if (k->ev.flags & EV_CLEAR) {
            if (read(k->lfd, &n, 8) != 8) return false;
        }
        out->fflags = k->user_fflags;
        if (k->ev.flags & EV_CLEAR) k->user_fflags = 0;
        break;
    }
    default:
        return false;
    }
    return true;
}

/* Après délivrance : EV_ONESHOT supprime, EV_DISPATCH désactive. */
static void after_delivery(struct knote *k)
{
    if (k->ev.flags & EV_ONESHOT) { destroy(k); return; }
    if (k->ev.flags & EV_DISPATCH) { k->enabled = false; arm(k); return; }
    if (!deferred(k->kq) && !front(k)) rearm(k);
}

/* Récupère jusqu'à `max` événements prêts ; timeout_ns < 0 : attente infinie. */
static int collect(struct kq *kq, struct kevq *out, int max, int64_t timeout_ns, struct knote **delivered)
{
    struct epoll_event evs[64];
    if (max > 64) max = 64;
    struct timespec ts, *tsp = NULL;
    if (timeout_ns >= 0) {
        ts.tv_sec = (time_t)(timeout_ns / 1000000000);
        ts.tv_nsec = (long)(timeout_ns % 1000000000);
        tsp = &ts;
    }
    int n;
    do {
        n = (int)syscall(SYS_epoll_pwait2, kq->epfd, evs, max, tsp, NULL, 0);
    } while (n < 0 && errno == EINTR);
    if (n <= 0) return 0;
    int got = 0;
    pthread_mutex_lock(&kq->lock);
    for (int i = 0; i < n; i++) {
        struct knote *k = evs[i].data.ptr;
        bool alive = false;
        for (struct knote *it = kq->knotes; it; it = it->next) if (it == k) { alive = true; break; }
        if (!alive || !k->enabled) continue;
        if (!fill_event(k, evs[i].events, &out[got])) { if (k->fini) arm(k); else if (deferred(kq) || k->ev.filter == EVFILT_SOCK) rearm(k); continue; }
        if (delivered) delivered[got] = k;
        LOG(2, "kevent délivré%s : filtre %d ident %#lx drapeaux %#x fflags %#x data %ld (epoll %#x)\n",
            kq->workq ? " (workq)" : "", out[got].filter, out[got].ident, out[got].flags,
            out[got].fflags, out[got].data, evs[i].events);
        got++;
        after_delivery(k);
    }
    pthread_mutex_unlock(&kq->lock);
    return got;
}

/* ---------------- kqueue de la workqueue -------------------------------------- */

static void *workq_watcher(void *arg)
{
    (void)arg;
    for (;;) {
        struct kevq evs[16];
        int n = collect(&workq_kq, evs, 16, -1, NULL);
        if (n > 0) workq_deliver_kevents(evs, n);
    }
    return NULL;
}

static void workq_kq_init(void)
{
    workq_kq.epfd = epoll_create1(EPOLL_CLOEXEC);
    pthread_t t;
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    /* Thread hôte uniquement : il n'exécute jamais de code Apple. */
    pthread_create(&t, &attr, workq_watcher, NULL);
    pthread_attr_destroy(&attr);
}

/* Changements renvoyés par un thread de workqueue (WQOPS_THREAD_KEVENT_RETURN),
 * puis réarmement des knotes non « dispatch » qui lui avaient été remis. */
void workq_kevent_return(const void *changes, int n)
{
    pthread_once(&workq_once, workq_kq_init);
    pthread_mutex_lock(&workq_kq.lock);
    for (int i = 0; i < n; i++) {
        struct kevq e;
        ev_in(F_QOS, (const uint8_t *)changes + (size_t)i * KEVQ_SIZE, &e);
        apply(&workq_kq, &e);
    }
    for (struct knote *k = workq_kq.knotes; k; k = k->next)
        if (k->enabled && k->armed) rearm(k);
    pthread_mutex_unlock(&workq_kq.lock);
}

/* ---------------- workloops ------------------------------------------------------ */

#define WL_HASH 256
static struct kq *wl_table[WL_HASH];
/* ordre des verrous : table, puis workloop */
static pthread_mutex_t wl_table_lock = PTHREAD_MUTEX_INITIALIZER;
static int wl_master = -1; /* epoll des epoll de chaque workloop */
static pthread_once_t wl_once = PTHREAD_ONCE_INIT;

uint64_t kq_wl_id(void *wl) { return ((struct kq *)wl)->wl_id; }

/* Demande un thread si le workloop n'est ni servi ni déjà en attente. */
static void wl_kick_locked(struct kq *kq)
{
    if (kq->mort || kq->servicing || kq->requested || kq->owner) return;
    kq->requested = true;
    workq_request_workloop(kq, kq->tr ? (uint32_t)kq->tr->ev.qos : 0);
}

static void wl_master_arm(struct kq *kq, int op)
{
    struct epoll_event ee = {.events = EPOLLIN | EPOLLONESHOT, .data.ptr = kq};
    epoll_ctl(wl_master, op, kq->epfd, &ee);
}

/* Un knote d'un workloop non servi s'est déclenché : demander un thread. */
static void *wl_watcher(void *arg)
{
    (void)arg;
    for (;;) {
        struct epoll_event evs[16];
        int n = epoll_wait(wl_master, evs, 16, -1);
        for (int i = 0; i < n; i++) {
            struct kq *kq = evs[i].data.ptr;
            pthread_mutex_lock(&kq->lock);
            wl_kick_locked(kq);
            pthread_mutex_unlock(&kq->lock);
        }
    }
    return NULL;
}

static void wl_init(void)
{
    wl_master = epoll_create1(EPOLL_CLOEXEC);
    pthread_t t;
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    pthread_create(&t, &attr, wl_watcher, NULL);
    pthread_attr_destroy(&attr);
}

/* Workloop d'identifiant id, créé à la demande (kqworkloop_get_or_create). */
static struct kq *wl_lookup(uint64_t id, uint32_t flags, int *err)
{
    pthread_once(&wl_once, wl_init);
    unsigned h = (unsigned)((id >> 4) ^ (id >> 16)) % WL_HASH;
    pthread_mutex_lock(&wl_table_lock);
    struct kq *kq = wl_table[h];
    while (kq && kq->wl_id != id) kq = kq->wl_next;
    if (kq && (flags & KEVENT_FLAG_DYNAMIC_KQ_MUST_NOT_EXIST)) { *err = D_EEXIST; kq = NULL; }
    else if (!kq && (flags & KEVENT_FLAG_DYNAMIC_KQ_MUST_EXIST)) *err = D_ENOENT;
    else if (!kq) {
        kq = calloc(1, sizeof *kq);
        kq->epfd = epoll_create1(EPOLL_CLOEXEC);
        kq->workloop = true;
        kq->wl_id = id;
        pthread_mutex_init(&kq->lock, NULL);
        kq->wl_next = wl_table[h];
        wl_table[h] = kq;
        wl_master_arm(kq, EPOLL_CTL_ADD);
        LOG(2, "workloop %#lx créé\n", id);
    }
    if (kq) kq->liens++;
    pthread_mutex_unlock(&wl_table_lock);
    return kq;
}

/* Libère un workloop que plus rien n'utilise (kqworkloop_release du noyau) : ni knote, ni thread, ni propriétaire, ni
 * appel en cours. Sans cela chaque file de libdispatch garderait un descripteur jusqu'à la fin du programme. La structure
 * reste allouée (200 octets) : le guetteur peut encore tenir un événement qui la désigne. */
static void wl_libere(struct kq *kq, int rendus)
{
    pthread_mutex_lock(&wl_table_lock);
    kq->liens -= rendus;
    pthread_mutex_lock(&kq->lock);
    if (!kq->mort && !kq->liens && !kq->explicite && !kq->knotes && !kq->owner && !kq->servicing && !kq->requested) {
        struct kq **p = &wl_table[(unsigned)((kq->wl_id >> 4) ^ (kq->wl_id >> 16)) % WL_HASH];
        while (*p && *p != kq) p = &(*p)->wl_next;
        if (*p) *p = kq->wl_next;
        kq->mort = true;
        epoll_ctl(wl_master, EPOLL_CTL_DEL, kq->epfd, NULL);
        close(kq->epfd);
        kq->epfd = -1;
    }
    pthread_mutex_unlock(&kq->lock);
    pthread_mutex_unlock(&wl_table_lock);
}

/* Événements prêts d'un workloop (sans attendre) : la demande de thread
 * active d'abord (filt_wlprocess), puis les knotes déclenchés. */
static int wl_collect(struct kq *kq, struct kevq *out, int max)
{
    int got = 0;
    pthread_mutex_lock(&kq->lock);
    if (kq->owner) { pthread_mutex_unlock(&kq->lock); return 0; } /* filt_wlprocess */
    if (kq->tr && kq->tr_active && max > 0) {
        out[0] = kq->tr->ev;
        out[0].flags = (uint16_t)(kq->tr->ev.flags & (EV_ONESHOT | EV_CLEAR | EV_DISPATCH | EV_UDATA_SPECIFIC));
        out[0].data = 0;
        out[0].rcv_pending = false;
        kq->tr_active = false;
        got = 1;
    }
    pthread_mutex_unlock(&kq->lock);
    if (got < max) got += collect(kq, out + got, max - got, 0, NULL);
    return got;
}

static void wl_unbind(struct kq *kq)
{
    pthread_mutex_lock(&kq->lock);
    kq->servicing = false;
    kq->servicer = 0;
    kq->servicer_port = 0;
    wl_master_arm(kq, EPOLL_CTL_MOD); /* se redéclenche si des knotes sont prêts */
    if (kq->tr_active) wl_kick_locked(kq);
    pthread_mutex_unlock(&kq->lock);
    wl_libere(kq, 0);
}

int kq_wl_bind(void *wl, struct kevq *evs, int max)
{
    struct kq *kq = wl;
    pthread_mutex_lock(&kq->lock);
    kq->requested = false;
    if (kq->servicing || kq->owner) { pthread_mutex_unlock(&kq->lock); return 0; } /* déjà servi, ou tenu */
    kq->servicing = true;
    kq->servicer = (pid_t)syscall(SYS_gettid);
    kq->servicer_port = t_thread_port;
    pthread_mutex_unlock(&kq->lock);
    int n = wl_collect(kq, evs, max);
    if (n == 0) wl_unbind(kq);
    LOG(2, "workloop %#lx : thread lié, %d événement(s)\n", kq->wl_id, n);
    return n;
}

int kq_wl_return(void *wl, const void *changes, int n, struct kevq *evs, int max)
{
    /* Comme kevent_workq_internal : les changements refusés sont renvoyés au
     * thread sous forme d'événements EV_ERROR (le thread reste lié et repart
     * aussitôt avec eux, sans autre événement) ; libdispatch les traite (par
     * exemple ESTALE : la file a reçu du travail entre-temps). */
    struct kq *kq = wl;
    int nerr = 0;
    pthread_mutex_lock(&kq->lock);
    for (int i = 0; i < n; i++) {
        struct kevq e;
        ev_in(F_QOS, (const uint8_t *)changes + (size_t)i * KEVQ_SIZE, &e);
        int err = apply(kq, &e);
        if ((err || (e.flags & EV_RECEIPT)) && nerr < max) {
            e.flags |= EV_ERROR;
            e.data = err;
            evs[nerr++] = e;
            LOG(2, "workloop %#lx : changement rendu refusé (filtre %d) : %d\n", kq->wl_id, e.filter, err);
        }
    }
    for (struct knote *k = kq->knotes; k; k = k->next)
        if (k->enabled && k->armed) rearm(k);
    pthread_mutex_unlock(&kq->lock);
    if (nerr) return nerr;
    int got = wl_collect(kq, evs, max);
    if (got == 0) wl_unbind(kq);
    return got;
}

/* ---------------- fermeture d'un descripteur ----------------------------------- */

static void kq_oublie(struct kq *kq, uint64_t fd)
{
    pthread_mutex_lock(&kq->lock);
    for (struct knote *k = kq->knotes, *n; k; k = n) {
        n = k->next;
        if (k->ev.ident == fd && sur_fd(k)) destroy(k);
    }
    pthread_mutex_unlock(&kq->lock);
}
static void kq_reveille(struct kq *kq, uint64_t fd)
{
    pthread_mutex_lock(&kq->lock);
    for (struct knote *k = kq->knotes; k; k = k->next)
        if (k->ev.ident == fd && sur_fd(k) && k->attend) { k->attend = false; arm(k); }
    pthread_mutex_unlock(&kq->lock);
}
static void pour_tous(void (*f)(struct kq *, uint64_t), uint64_t fd)
{
    for (int i = 0; i < MAX_KQ_FD; i++) if (kq_by_fd[i]) f(kq_by_fd[i], fd);
    if (workq_kq.epfd >= 0) f(&workq_kq, fd);
    pthread_mutex_lock(&wl_table_lock);
    for (int h = 0; h < WL_HASH; h++) for (struct kq *kq = wl_table[h]; kq; kq = kq->wl_next) f(kq, fd);
    pthread_mutex_unlock(&wl_table_lock);
}
void kq_fd_connecte(int fd)
{
    if (fd >= 0 && fd < 65536 && (fd_surveilles[fd / 8] >> (fd & 7) & 1)) pour_tous(kq_reveille, (uint64_t)fd);
}

/* Les knotes surveillent une copie du descripteur : sans ce retrait, fermer une
 * socket ne couperait pas la connexion (et le numéro réutilisé hériterait de
 * l'ancien knote). */
void kq_fd_ferme(int fd)
{
    if (fd < 0 || fd >= 65536) return;
    if (fd < MAX_KQ_FD && kq_by_fd[fd]) { /* un kqueue : libère ce qu'il surveillait */
        struct kq *kq = kq_by_fd[fd];
        kq_by_fd[fd] = NULL; /* pas libéré : un thread peut encore y attendre */
        pthread_mutex_lock(&kq->lock);
        while (kq->knotes) destroy(kq->knotes);
        pthread_mutex_unlock(&kq->lock);
    }
    uint8_t bit = (uint8_t)(1 << (fd & 7));
    if (!(__atomic_fetch_and(&fd_surveilles[fd / 8], (uint8_t)~bit, __ATOMIC_RELAXED) & bit)) return;
    pour_tous(kq_oublie, (uint64_t)fd);
}

/* ---------------- appel système ---------------------------------------------- */

static struct kq *kq_get(int fd)
{
    return (fd >= 0 && fd < MAX_KQ_FD) ? kq_by_fd[fd] : NULL;
}

void do_kqueue(struct sc *s)
{
    int fd = epoll_create1(EPOLL_CLOEXEC);
    if (fd < 0) { s->err = errno_to_darwin(errno); return; }
    if (fd >= MAX_KQ_FD) { close(fd); s->err = 24; return; } /* EMFILE */
    struct kq *kq = calloc(1, sizeof *kq);
    kq->epfd = fd;
    pthread_mutex_init(&kq->lock, NULL);
    free(kq_by_fd[fd]); /* ancien kqueue fermé dont le numéro est réutilisé */
    kq_by_fd[fd] = kq;
    s->rv = fd;
}

/* num : 363 kevent, 369 kevent64, 374 kevent_qos */
void do_kevent(int num, struct sc *s)
{
    enum fmt f = num == 363 ? F_KEVENT : num == 369 ? F_KEVENT64 : F_QOS;
    int fd = (int)s->a[0];
    const uint8_t *changes = (const uint8_t *)s->a[1];
    int nchanges = (int)s->a[2];
    uint8_t *events = (uint8_t *)s->a[3];
    int nevents = (int)s->a[4];
    uint32_t flags = num == 363 ? 0 : (uint32_t)(num == 369 ? s->a[5] : s->a[7]);
    const struct timespec *to = num == 363 ? (const void *)s->a[5] : num == 369 ? (const void *)s->a[6] : NULL;
    if (num == 374 && s->a[6]) *(size_t *)s->a[6] = 0; /* data_available : aucune donnée annexe */

    struct kq *kq;
    if (flags & KEVENT_FLAG_WORKQ) {
        pthread_once(&workq_once, workq_kq_init);
        kq = &workq_kq;
    } else {
        kq = kq_get(fd);
        if (!kq) { s->err = 9; return; } /* EBADF */
    }

    int out = 0;
    pthread_mutex_lock(&kq->lock);
    for (int i = 0; i < nchanges; i++) {
        struct kevq e;
        ev_in(f, changes + (size_t)i * fmt_size(f), &e);
        int err = apply(kq, &e);
        if ((err || (e.flags & EV_RECEIPT)) && out < nevents) {
            e.flags |= EV_ERROR;
            e.data = err;
            ev_out(f, events + (size_t)out * fmt_size(f), &e);
            out++;
        } else if (err) {
            LOG(1, "kevent : changement (filtre %d, ident %#lx) refusé : %d\n", e.filter, e.ident, err);
        }
    }
    pthread_mutex_unlock(&kq->lock);
    /* Le kqueue de la workqueue ne délivre ses événements que via les
     * threads de workqueue ; un appel direct ne renvoie que les erreurs. */
    if (out > 0 || nevents == 0 || (flags & KEVENT_FLAG_ERROR_EVENTS) || kq->workq) { s->rv = out; return; }

    int64_t timeout_ns = -1;
    if (flags & KEVENT_FLAG_IMMEDIATE) timeout_ns = 0;
    else if (to) timeout_ns = (int64_t)to->tv_sec * 1000000000 + to->tv_nsec;
    struct kevq got[64];
    int n = collect(kq, got, nevents - out, timeout_ns, NULL);
    for (int i = 0; i < n; i++) ev_out(f, events + (size_t)(out + i) * fmt_size(f), &got[i]);
    s->rv = out + n;
}

static void kevent_id(struct sc *s, struct kq *kq);
/* kevent_id(id, changes, nchanges, events, nevents, data_out, data_available, flags) */
void do_kevent_id(struct sc *s)
{
    uint32_t flags = (uint32_t)s->a[7];
    if ((flags & (KEVENT_FLAG_WORKQ | KEVENT_FLAG_WORKLOOP)) != KEVENT_FLAG_WORKLOOP) { s->err = D_EINVAL; return; }
    int err = 0;
    struct kq *kq = wl_lookup(s->a[0], flags, &err);
    if (!kq) { s->err = err; return; }
    kevent_id(s, kq);
    wl_libere(kq, 1);
}

static void kevent_id(struct sc *s, struct kq *kq)
{
    const uint8_t *changes = (const uint8_t *)s->a[1];
    int nchanges = (int)s->a[2];
    uint8_t *events = (uint8_t *)s->a[3];
    int nevents = (int)s->a[4];
    uint64_t data_out = s->a[5];
    size_t *data_avail = (size_t *)s->a[6];
    uint32_t flags = (uint32_t)s->a[7];
    bool wants = !(flags & KEVENT_FLAG_ERROR_EVENTS) && nevents > 0;
    /* Seul le thread qui sert le workloop peut en recevoir les événements. */
    if (wants && kq->servicer != (pid_t)syscall(SYS_gettid)) { s->err = D_EXDEV; return; }

    int out = 0;
    pthread_mutex_lock(&kq->lock);
    for (int i = 0; i < nchanges; i++) {
        struct kevq e;
        ev_in(F_QOS, changes + (size_t)i * KEVQ_SIZE, &e);
        int r = apply(kq, &e);
        if ((r || (e.flags & EV_RECEIPT)) && out < nevents) {
            e.flags |= EV_ERROR;
            e.data = r;
            ev_out(F_QOS, events + (size_t)out * KEVQ_SIZE, &e);
            out++;
        } else if (r) {
            /* Sans place pour l'erreur, l'appel lui-même échoue. */
            pthread_mutex_unlock(&kq->lock);
            s->err = r;
            return;
        }
    }
    pthread_mutex_unlock(&kq->lock);
    if (out > 0 || !wants) { s->rv = out; return; }

    struct kevq got[64];
    int n = wl_collect(kq, got, nevents > 64 ? 64 : nevents);
    uint32_t total = data_avail ? (uint32_t)*data_avail : 0, resid = total;
    for (int i = 0; i < n; i++) {
        if (got[i].rcv_pending &&
            !kevq_machport_receive(&got[i], data_out, total, &resid, flags & KEVENT_FLAG_STACK_DATA))
            continue;
        ev_out(F_QOS, events + (size_t)out * KEVQ_SIZE, &got[i]);
        out++;
    }
    if (data_avail) *data_avail = resid;
    s->rv = out;
}

bool kevq_machport_receive(struct kevq *e, uint64_t base, uint32_t total, uint32_t *resid, bool stack)
{
    e->rcv_pending = false;
    uint8_t tmp[32768];
    uint32_t cap = *resid < sizeof tmp ? *resid : (uint32_t)sizeof tmp, size = 0, ready = 0;
    int r = ipc_kevent_receive((uint32_t)e->ident, e->fflags | MACH_RCV_LARGE, tmp, cap, &size, &ready);
    if (r == 0x10004003) return false; /* MACH_RCV_TIMED_OUT : message déjà pris */
    e->fflags = (uint32_t)r;
    if (r == MACH_RCV_TOO_LARGE) {
        e->ext[1] = size;
        e->data = ready;
        return true;
    }
    /* Zone remplie du haut vers le bas (KEVENT_FLAG_STACK_DATA) ou du bas
     * vers le haut. */
    uint64_t dst = stack ? base + *resid - size : base + (total - *resid);
    *resid -= size;
    memcpy((void *)dst, tmp, size);
    e->ext[0] = dst;
    e->ext[1] = size;
    e->data = 0;
    return true;
}

/* kqueue_workloop_ctl(commande, options, paramètres, taille) : création
 * explicite d'un workloop (KQ_WORKLOOP_CREATE = 1, paramètres
 * kqueue_workloop_params {int version, int drapeaux, u64 id, priorité,
 * politique, % processeur, période}) ; destruction (2) acceptée. Les
 * paramètres d'ordonnancement ne sont pas appliqués. */
void do_workloop_ctl(struct sc *s)
{
    uint64_t cmd = s->a[0];
    const uint8_t *p = (const uint8_t *)s->a[2];
    size_t sz = (size_t)s->a[3];
    if (!p || sz < 16) { s->err = D_EINVAL; return; }
    uint64_t id;
    memcpy(&id, p + 8, 8);
    int err = 0;
    if (cmd == 1) {
        struct kq *kq = wl_lookup(id, KEVENT_FLAG_DYNAMIC_KQ_MUST_NOT_EXIST, &err);
        LOG(2, "workloop : création %#lx -> %s\n", id, kq ? "ok" : "erreur");
        if (!kq) { s->err = err; return; }
        kq->explicite = true;
        wl_libere(kq, 1);
    } else if (cmd == 2) {
        struct kq *kq = wl_lookup(id, KEVENT_FLAG_DYNAMIC_KQ_MUST_EXIST, &err);
        if (!kq) { s->err = err; return; }
        kq->explicite = false;
        wl_libere(kq, 1);
    } else { s->err = D_EINVAL; return; }
    s->rv = 0;
}
