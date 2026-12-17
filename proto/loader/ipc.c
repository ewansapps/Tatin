/*
 * IPC Mach à l'intérieur du processus : ports, ensembles de ports, droits,
 * files de messages et mach_msg.
 *
 * Contrat : <mach/message.h>, <mach/port.h> (en-têtes publics), page de
 * manuel mach_msg et sources ouvertes de XNU (osfmk/ipc). Simplifications :
 *  - un seul espace de noms (le processus) : un port a un seul nom, partagé
 *    par tous ses droits ; transférer un droit ne change pas le nom ;
 *  - les comptes de droits d'envoi sont tenus mais n'émettent pas encore de
 *    notifications « plus d'émetteurs » ;
 *  - pas de limite de file (un émetteur n'est jamais bloqué) ;
 *  - les ports « objets noyau » (tâche, hôte, threads, sémaphores...) sont
 *    servis par mig.c, dont la réponse est mise dans la file du port de réponse.
 */
#include "common.h"
#include "ipc.h"
#include <errno.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <sys/eventfd.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

/* ---- codes de retour (mach/message.h) ---- */
#define MACH_MSG_SUCCESS 0
#define MACH_SEND_INVALID_DATA 0x10000002
#define MACH_SEND_INVALID_DEST 0x10000003
#define MACH_SEND_TIMED_OUT 0x10000004
#define MACH_SEND_INVALID_REPLY 0x10000009
#define MACH_SEND_INVALID_HEADER 0x10000010
#define MACH_RCV_INVALID_NAME 0x10004002
#define MACH_RCV_TIMED_OUT 0x10004003
#define MACH_RCV_TOO_LARGE 0x10004004
#define MACH_RCV_PORT_DIED 0x10004009
#define MACH_RCV_PORT_CHANGED 0x10004006

#define KERN_SUCCESS 0
#define KERN_INVALID_ARGUMENT 4
#define KERN_INVALID_NAME 15
#define KERN_INVALID_RIGHT 17
#define KERN_INVALID_VALUE 18
#define KERN_NOT_IN_SET 12
#define KERN_NO_SPACE 3

/* ---- options ---- */
#define MACH_SEND_MSG 0x1
#define MACH_RCV_MSG 0x2
#define MACH_RCV_LARGE 0x4
#define MACH_SEND_TIMEOUT 0x10
#define MACH_RCV_TIMEOUT 0x100
#define MACH_RCV_TRAILER_ELEMENTS(o) (((o) >> 24) & 0xf)

/* ---- types de droits (dispositions) ---- */
#define MT_MOVE_RECEIVE 16
#define MT_MOVE_SEND 17
#define MT_MOVE_SEND_ONCE 18
#define MT_COPY_SEND 19
#define MT_MAKE_SEND 20
#define MT_MAKE_SEND_ONCE 21
#define MT_PORT_RECEIVE 16
#define MT_PORT_SEND 17
#define MT_PORT_SEND_ONCE 18

#define MACH_MSGH_BITS_COMPLEX 0x80000000u

/* Expéditeur d'un message, tel que le voit le trailer (jeton de sécurité et
 * d'audit) : le programme lui-même, le noyau, ou un démon émulé. Certains
 * clients vérifient l'origine d'une réponse (libxpc : réponse de launchd). */
enum sender { S_SELF, S_KERNEL, S_LAUNCHD, S_WINDOWSERVER, S_REMOTE };

struct kmsg {
    struct kmsg *next;
    uint32_t size; /* taille du message (sans trailer) */
    int sender;    /* identité de l'expéditeur pour le trailer (enum sender) */
    uint32_t sec[2], audit[8]; /* S_REMOTE : jetons de l'autre processus */
    uint8_t data[];
};

#define MAX_SETS 64 /* une boucle CFRunLoop inscrit son port de réveil dans l'ensemble de chaque mode */
struct port {
    uint32_t name;
    bool used, is_set, dead, receive;
    int kobj;                 /* 0 : port ordinaire ; sinon objet noyau (mig.c) */
    uint32_t send_refs, sonce_refs;
    struct kmsg *head, *tail;
    uint32_t count, seqno, qlimit;
    uint64_t context;
    uint32_t sets[MAX_SETS];         /* ensembles contenant le port (XNU : plusieurs possibles) */
    uint8_t n_sets;
    int efd;                  /* eventfd « file non vide », pour kqueue (-1 si absent) */
    /* notifications demandées : mort du port / envoi possible, plus d'émetteurs */
    struct { uint32_t msgid, notify; } nreq[8];
    int n_nreq;
    uint32_t ns_notify, mscount;
    pthread_cond_t cond;      /* réveil des récepteurs */
    /* pont entre processus (pont.c) : identité globale du port (processus
     * d'origine, nom là-bas ; gpid nul = créé ici) et processus qui détient
     * le droit de réception quand ce n'est pas celui-ci (port mandataire). */
    uint32_t gpid, gname, fwd_pid;
    uint32_t remote_send; /* droit de réception venu de ce processus : il y garde des
                           * émetteurs (une référence fictive tant qu'il vit) */
    bool service;         /* port d'un service launchd : lui revient s'il est rendu */
    uint32_t rx_send;     /* mandataire : droits d'envoi reçus par le pont, à rendre au
                           * propriétaire quand ils sont tous libérés */
};

#define MAX_PORTS 65536
static struct port ports[MAX_PORTS]; /* indexé par nom >> 8 */
static uint8_t port_gen[MAX_PORTS];
static uint32_t next_index = 16; /* où chercher un nom libre (redescend à chaque destruction) */
static uint32_t end_index = 16;  /* au-delà, aucun port n'a jamais existé : borne des parcours */
static pthread_mutex_t ipc_lock = PTHREAD_MUTEX_INITIALIZER;
uint32_t g_bootstrap_port;

static struct port *P(uint32_t name)
{
    uint32_t i = name >> 8;
    if (name == 0 || i >= MAX_PORTS || !ports[i].used || ports[i].name != name) return NULL;
    return &ports[i];
}

static struct port *alloc_locked(uint32_t name)
{
    uint32_t i;
    if (name) {
        i = name >> 8;
    } else {
        while (next_index < MAX_PORTS && ports[next_index].used) next_index++;
        if (next_index >= MAX_PORTS) return NULL;
        i = next_index++;
        /* comme XNU : les bits bas portent une génération, un nom libéré
         * n'est donc pas réattribué aussitôt (message en retard, course) */
        name = (i << 8) | (uint32_t)(port_gen[i]++ & 63) << 2 | 0x03;
    }
    if (i >= end_index) end_index = i + 1;
    struct port *p = &ports[i];
    memset(p, 0, sizeof *p);
    p->used = true;
    p->name = name;
    p->efd = -1;
    p->qlimit = 5;
    pthread_cond_init(&p->cond, NULL);
    return p;
}

void ipc_init(void)
{
    pthread_mutex_lock(&ipc_lock);
    alloc_locked(PORT_TASK)->kobj = KOBJ_TASK;
    alloc_locked(PORT_HOST)->kobj = KOBJ_HOST;
    alloc_locked(PORT_THREAD)->kobj = KOBJ_THREAD;
    struct port *b = alloc_locked(0);
    b->kobj = KOBJ_BOOTSTRAP;
    b->send_refs = 1;
    g_bootstrap_port = b->name;
    pthread_mutex_unlock(&ipc_lock);
}

/* Enfant de fork : espace de ports neuf, comme XNU (les autres threads n'existent plus). */
void ipc_after_fork(void)
{
    ipc_lock = (pthread_mutex_t)PTHREAD_MUTEX_INITIALIZER;
    memset(ports, 0, (size_t)end_index * sizeof *ports);
    next_index = end_index = 16;
    ipc_init();
}

static void destroy_port_locked(struct port *p);
void ipc_kobject_free(uint32_t name)
{
    pthread_mutex_lock(&ipc_lock);
    struct port *p = P(name);
    if (p && p->kobj) {
        p->kobj = KOBJ_NONE;
        p->send_refs = p->sonce_refs = 0;
        destroy_port_locked(p);
    }
    pthread_mutex_unlock(&ipc_lock);
}

uint32_t ipc_kobject_new(int kobj)
{
    pthread_mutex_lock(&ipc_lock);
    struct port *p = alloc_locked(0);
    if (p) { p->kobj = kobj; p->send_refs = 1; }
    pthread_mutex_unlock(&ipc_lock);
    return p ? p->name : 0;
}

/* Fait d'un port existant (droit de réception remis à un service émulé) un
 * port de ce service : ses messages iront désormais au gestionnaire. */
void ipc_kobject_adopt(uint32_t name, int kobj)
{
    pthread_mutex_lock(&ipc_lock);
    struct port *p = P(name);
    if (p && !p->kobj) p->kobj = kobj;
    pthread_mutex_unlock(&ipc_lock);
}

int ipc_kobject_type(uint32_t name)
{
    pthread_mutex_lock(&ipc_lock);
    struct port *p = P(name);
    int k = p ? p->kobj : -1;
    pthread_mutex_unlock(&ipc_lock);
    return k;
}

/* ---- état « file non vide » pour kqueue ---- */

static bool in_set(const struct port *p, uint32_t set)
{
    for (int k = 0; k < p->n_sets; k++)
        if (p->sets[k] == set) return true;
    return false;
}

static bool remove_from_set(struct port *p, uint32_t set)
{
    for (int k = 0; k < p->n_sets; k++)
        if (p->sets[k] == set) {
            p->sets[k] = p->sets[--p->n_sets];
            return true;
        }
    return false;
}

static bool set_has_messages(uint32_t set)
{
    for (uint32_t i = 1; i < end_index; i++)
        if (ports[i].used && ports[i].count && in_set(&ports[i], set)) return true;
    return false;
}

static void efd_signal(int efd)
{
    uint64_t one = 1;
    if (efd >= 0 && write(efd, &one, 8) < 0) { /* compteur déjà non nul */ }
}

static void efd_reset(int efd)
{
    uint64_t v;
    if (efd >= 0 && read(efd, &v, 8) < 0) { /* déjà à zéro */ }
}

/* Descripteur Linux lisible tant qu'un message attend sur le port ou l'ensemble. */
int ipc_port_eventfd(uint32_t name)
{
    pthread_mutex_lock(&ipc_lock);
    struct port *p = P(name);
    int fd = -1;
    if (p) {
        if (p->efd < 0) {
            p->efd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
            if (p->is_set ? set_has_messages(p->name) : p->count > 0) efd_signal(p->efd);
        }
        fd = p->efd;
    }
    pthread_mutex_unlock(&ipc_lock);
    return fd;
}

/* ---- files ---- */

static void enqueue_locked(struct port *p, struct kmsg *m)
{
    m->next = NULL;
    if (p->tail) p->tail->next = m; else p->head = m;
    p->tail = m;
    p->count++;
    if (p->count == 1) efd_signal(p->efd);
    pthread_cond_broadcast(&p->cond);
    for (int k = 0; k < p->n_sets; k++) {
        struct port *s = P(p->sets[k]);
        if (s) { efd_signal(s->efd); pthread_cond_broadcast(&s->cond); }
    }
}

static struct kmsg *dequeue_locked(struct port *p)
{
    struct kmsg *m = p->head;
    if (!m) return NULL;
    p->head = m->next;
    if (!p->head) p->tail = NULL;
    p->count--;
    p->seqno++;
    if (p->count == 0) {
        efd_reset(p->efd);
        for (int k = 0; k < p->n_sets; k++) {
            struct port *s = P(p->sets[k]);
            if (s && !set_has_messages(s->name)) efd_reset(s->efd);
        }
    }
    return m;
}

/* Port (membre de l'ensemble si besoin) ayant un message, ou NULL. */
static struct port *ready_port_locked(struct port *p)
{
    if (!p->is_set) return p->count ? p : NULL;
    for (uint32_t i = 1; i < end_index; i++)
        if (ports[i].used && ports[i].count && in_set(&ports[i], p->name)) return &ports[i];
    return NULL;
}

/* ---- notifications (<mach/notify.h>) ---- */

#define MACH_NOTIFY_SEND_POSSIBLE 66
#define MACH_NOTIFY_NO_SENDERS 70
#define MACH_NOTIFY_DEAD_NAME 72

/* Envoie une notification « noyau » au droit d'envoi unique `notify` :
 * en-tête + NDR + un mot (nom du port ou compte). */
static void notify_locked(uint32_t notify, uint32_t msgid, uint32_t value)
{
    struct port *n = P(notify);
    if (!n || n->dead) return;
    struct kmsg *m = malloc(sizeof *m + 36);
    m->sender = S_KERNEL;
    m->size = 36;
    uint32_t h[6] = {18u << 8 /* local : PORT_SEND_ONCE */, 36, 0, notify, 0, msgid};
    memcpy(m->data, h, 24);
    static const uint8_t ndr[8] = {0, 0, 0, 0, 1, 0, 0, 0};
    memcpy(m->data + 24, ndr, 8);
    memcpy(m->data + 32, &value, 4);
    if (n->sonce_refs) n->sonce_refs--;
    LOG(2, "notification Mach %u (%#x) envoyée à %#x\n", msgid, value, notify);
    enqueue_locked(n, m);
}

/* Plus aucun droit d'envoi : notification « plus d'émetteurs » si demandée. */
static void check_no_senders_locked(struct port *p)
{
    if (p->send_refs == 0 && p->ns_notify && p->receive) {
        uint32_t n = p->ns_notify;
        p->ns_notify = 0;
        notify_locked(n, MACH_NOTIFY_NO_SENDERS, p->mscount);
    }
}

int ipc_port_request_notification(uint32_t name, uint32_t msgid, uint32_t sync, uint32_t notify, uint32_t *previous)
{
    pthread_mutex_lock(&ipc_lock);
    struct port *p = P(name);
    int r = 0;
    *previous = 0;
    if (!p) {
        r = 15; /* KERN_INVALID_NAME */
        LOG(1, "notification Mach %u demandée pour %#x : nom inconnu\n", msgid, name);
    } else if (msgid == MACH_NOTIFY_NO_SENDERS) {
        *previous = p->ns_notify;
        struct port *av = P(p->ns_notify);
        if (av && av->receive) {
            /* XNU rend un droit « une fois » sous un nom à part, que l'appelant
             * libère. Ici il porte le nom du port lui-même : le libérer ferait
             * perdre un droit d'envoi (WebKit). Il est donc rendu d'office. */
            if (av->sonce_refs) av->sonce_refs--;
            *previous = 0;
        }
        p->ns_notify = notify;
        if (notify && p->send_refs == 0 && sync <= p->mscount) check_no_senders_locked(p);
    } else if (msgid == MACH_NOTIFY_DEAD_NAME || msgid == MACH_NOTIFY_SEND_POSSIBLE) {
        if (p->dead) {
            /* Déjà mort : notification immédiate (comme XNU, sauf sync=0 → erreur). */
            if (notify) { p->send_refs++; notify_locked(notify, MACH_NOTIFY_DEAD_NAME, name); }
        } else if (msgid == MACH_NOTIFY_SEND_POSSIBLE && sync && notify) {
            /* Les files ne sont jamais pleines : l'envoi est possible tout de suite. */
            notify_locked(notify, MACH_NOTIFY_SEND_POSSIBLE, name);
        } else {
            int i;
            for (i = 0; i < p->n_nreq; i++)
                if (p->nreq[i].msgid == msgid) break;
            if (i < p->n_nreq) {
                *previous = p->nreq[i].notify;
                if (notify) p->nreq[i].notify = notify;
                else p->nreq[i] = p->nreq[--p->n_nreq];
            } else if (notify && p->n_nreq < 8) {
                p->nreq[p->n_nreq].msgid = msgid;
                p->nreq[p->n_nreq].notify = notify;
                p->n_nreq++;
            }
        }
    } else if (msgid == 69) {
        /* « port détruit » : le droit de réception devrait être renvoyé au
         * lieu d'être détruit ; pas encore géré, demande acceptée. */
        LOG(2, "notification « port détruit » demandée pour %#x : acceptée sans effet\n", name);
    } else {
        LOG(1, "notification Mach %u demandée pour %#x : non gérée\n", msgid, name);
    }
    pthread_mutex_unlock(&ipc_lock);
    return r;
}

static void destroy_messages_locked(struct port *p)
{
    struct kmsg *m;
    while ((m = dequeue_locked(p))) free(m);
}

static void destroy_port_locked(struct port *p)
{
    destroy_messages_locked(p);
    if (p->is_set)
        for (uint32_t i = 1; i < end_index; i++)
            if (ports[i].used) remove_from_set(&ports[i], p->name);
    p->receive = false;
    p->dead = true;
    /* Les détenteurs de droits d'envoi apprennent la mort du port. */
    for (int i = 0; i < p->n_nreq; i++) {
        struct port *n = P(p->nreq[i].notify);
        if (n && !n->dead) p->send_refs++; /* XNU : l'avis apporte une référence, que son destinataire libère */
        notify_locked(p->nreq[i].notify, MACH_NOTIFY_DEAD_NAME, p->name);
    }
    p->n_nreq = 0;
    p->ns_notify = 0;
    pthread_cond_broadcast(&p->cond);
    if (p->efd >= 0) efd_signal(p->efd); /* réveille un éventuel knote (EOF) */
    /* Le nom reste réservé tant que des droits d'envoi existent (nom mort). */
    if (p->send_refs == 0 && p->sonce_refs == 0) {
        if (p->efd >= 0) close(p->efd);
        pthread_cond_destroy(&p->cond);
        p->used = false;
        if ((p->name >> 8) < next_index) next_index = p->name >> 8;
    }
}

/* ---- droits transportés ---- */

/* Applique une disposition côté émetteur ; renvoie le type reçu (ou -1). */
static void proxy_release_locked(struct port *p);
static int carry_right_locked(uint32_t name, uint8_t disp, bool is_dest)
{
    if (name == 0 || name == 0xffffffffu) return disp == MT_MAKE_SEND_ONCE || disp == MT_MOVE_SEND_ONCE ? MT_PORT_SEND_ONCE : MT_PORT_SEND;
    struct port *p = P(name);
    if (!p) return -1;
    switch (disp) {
    case MT_MOVE_SEND:
        if (is_dest && p->send_refs) {
            p->send_refs--;
            check_no_senders_locked(p);
            proxy_release_locked(p);
        }
        return MT_PORT_SEND;
    case MT_COPY_SEND:
        if (!is_dest) p->send_refs++;
        return MT_PORT_SEND;
    case MT_MAKE_SEND:
        if (!is_dest) p->send_refs++;
        p->mscount++;
        return MT_PORT_SEND;
    case MT_MOVE_SEND_ONCE:
        if (is_dest && p->sonce_refs) p->sonce_refs--;
        return MT_PORT_SEND_ONCE;
    case MT_MAKE_SEND_ONCE:
        if (!is_dest) p->sonce_refs++;
        return MT_PORT_SEND_ONCE;
    case MT_MOVE_RECEIVE:
        return MT_PORT_RECEIVE;
    default:
        return -1;
    }
}

/* Copie la mémoire hors ligne d'un descripteur dans une nouvelle zone. */
static uint64_t copy_ool(uint64_t addr, uint64_t size, bool dealloc)
{
    if (size == 0) return 0;
    size_t len = (size + 4095) & ~4095ul;
    void *dst = mmap(NULL, len, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (dst == MAP_FAILED) return 0;
    memcpy(dst, (const void *)addr, size);
    if (dealloc && (addr & 4095) == 0) munmap((void *)addr, (size + 4095) & ~4095ul);
    return (uint64_t)dst;
}

/* Traite les descripteurs d'un message complexe (copie déjà dans m). */
static int process_body_locked(struct kmsg *m)
{
    uint8_t *b = m->data + 24;
    if (m->size < 28) return MACH_SEND_INVALID_DATA;
    uint32_t n;
    memcpy(&n, b, 4);
    uint8_t *d = b + 4, *end = m->data + m->size;
    for (uint32_t i = 0; i < n; i++) {
        if (d + 12 > end) return MACH_SEND_INVALID_DATA;
        uint8_t type = d[11];
        if (type == 0) { /* MACH_MSG_PORT_DESCRIPTOR (12 octets) */
            uint32_t name;
            memcpy(&name, d, 4);
            int t = carry_right_locked(name, d[10], false);
            d[10] = (uint8_t)(t < 0 ? 0 : t);
            d += 12;
        } else if (type == 1 || type == 3) { /* OOL (16 octets) */
            uint64_t addr;
            uint32_t size;
            memcpy(&addr, d, 8);
            memcpy(&size, d + 12, 4);
            uint64_t na = copy_ool(addr, size, d[8]);
            memcpy(d, &na, 8);
            d[8] = 0;
            d += 16;
        } else if (type == 2) { /* OOL_PORTS (16 octets) */
            uint64_t addr;
            uint32_t count;
            memcpy(&addr, d, 8);
            memcpy(&count, d + 12, 4);
            int t = -1;
            for (uint32_t k = 0; k < count; k++) {
                int tk = carry_right_locked(((uint32_t *)addr)[k], d[10], false);
                if (tk >= 0) t = tk;
            }
            /* disposition vue du récepteur (comme XNU : MIG la vérifie) */
            if (t < 0) t = d[10] == MT_MOVE_RECEIVE ? MT_PORT_RECEIVE
                         : (d[10] == MT_MOVE_SEND_ONCE || d[10] == MT_MAKE_SEND_ONCE) ? MT_PORT_SEND_ONCE : MT_PORT_SEND;
            d[10] = (uint8_t)t;
            uint64_t na = copy_ool(addr, (uint64_t)count * 4, d[8]);
            memcpy(d, &na, 8);
            d[8] = 0;
            d += 16;
        } else if (type == 4) { /* GUARDED_PORT (16 octets) */
            uint32_t name;
            memcpy(&name, d + 12, 4);
            int t = carry_right_locked(name, d[10], false);
            d[10] = (uint8_t)(t < 0 ? 0 : t);
            d += 16;
        } else {
            return MACH_SEND_INVALID_DATA;
        }
    }
    return 0;
}

/* Jetons de sécurité et d'audit de l'expéditeur d'un message.
 * audit : auid, euid, egid, ruid, rgid, pid, asid, pidversion */
static void fill_audit(const struct kmsg *m, uint32_t sec[2], uint32_t audit[8])
{
    switch (m->sender) {
    case S_KERNEL: /* le noyau : jetons nuls */
        memset(sec, 0, 8);
        memset(audit, 0, 32);
        break;
    case S_LAUNCHD: /* launchd : pid 1, root */
        memset(sec, 0, 8);
        audit[0] = 0xffffffffu; audit[1] = 0; audit[2] = 0; audit[3] = 0; audit[4] = 0;
        audit[5] = 1; audit[6] = 0; audit[7] = 1;
        break;
    case S_WINDOWSERVER: /* WindowServer : utilisateur _windowserver (88) */
        sec[0] = 88; sec[1] = 88;
        audit[0] = 0xffffffffu; audit[1] = 88; audit[2] = 88; audit[3] = 88; audit[4] = 88;
        audit[5] = 150; audit[6] = 0; audit[7] = 1;
        break;
    case S_REMOTE: /* autre processus openmac */
        memcpy(sec, m->sec, 8);
        memcpy(audit, m->audit, 32);
        break;
    default:
        sec[0] = cred_euid(); sec[1] = cred_egid();
        audit[0] = cred_uid(); audit[1] = cred_euid(); audit[2] = cred_egid();
        audit[3] = cred_uid(); audit[4] = cred_gid(); audit[5] = (uint32_t)getpid();
        audit[6] = 100000; audit[7] = 1;
    }
}

/* ---- pont entre processus ----
 *
 * Un port est désigné hors du processus par son identité globale (pid du
 * processus où il a été créé, nom là-bas). Recevoir un droit vers le port
 * d'un autre processus crée ici un port mandataire (sans droit de
 * réception, fwd_pid = processus détenteur) : ce qu'on y envoie part par le
 * pont (pont.c). Céder un droit de réception fait du port local un
 * mandataire vers le processus destinataire, qui crée un vrai port de même
 * identité. Messages traduits : droits -> table d'identités, mémoire hors
 * ligne -> copiée à la suite. Les envois vers le pont sont faits hors du
 * verrou (file `pending` du thread, vidée par pont_flush). */

/* type : type du droit reçu ; bit 0x100 : entrée mémoire (nom du fichier
 * partagé, taille, décalage) */
struct gref { uint32_t pid, name, type; uint32_t pad; uint64_t size, off; char shm[48]; };
struct frame_hdr {
    uint32_t len, magic, src_pid, dst_gpid, dst_gname, msg_size, n_gref, blob_size;
    uint32_t sec[2], audit[8];
};
#define FRAME_MAGIC 0x544d504fu /* « OPMT » */
#define FRAME_RETAIN 0x524d504fu  /* « OPMR » : droit d'envoi donné à un troisième processus */
#define FRAME_RELEASE 0x4c4d504fu /* « OPML » : droits d'envoi rendus (n_gref = nombre) */

struct pend { struct pend *next; uint32_t pid, len; uint8_t data[]; };
static __thread struct pend *pending, **pending_tail;

static void pend_frame(uint32_t pid, const void *frame, uint32_t len)
{
    struct pend *e = malloc(sizeof *e + len);
    e->next = NULL;
    e->pid = pid;
    e->len = len;
    memcpy(e->data, frame, len);
    if (!pending) pending_tail = &pending;
    *pending_tail = e;
    pending_tail = &e->next;
}

/* Mandataire dont tous les droits d'envoi sont libérés : le propriétaire
 * décompte les droits reçus par ce processus (notification « plus
 * d'émetteurs » possible là-bas). */
static void proxy_release_locked(struct port *p)
{
    if (!p->fwd_pid || !p->rx_send || p->send_refs) return;
    struct frame_hdr h = {sizeof h, FRAME_RELEASE, (uint32_t)getpid(), p->gpid, p->gname, 0, p->rx_send, 0, {0}, {0}};
    p->rx_send = 0;
    pend_frame(p->fwd_pid, &h, sizeof h);
}

/* envoie les messages en attente (appelé sans le verrou) */
static void pont_flush(void)
{
    while (pending) {
        struct pend *e = pending;
        pending = e->next;
        if (pont_send(e->pid, e->data, e->len)) LOG(1, "pont : envoi vers le processus %u impossible\n", e->pid);
        free(e);
    }
}

/* table identité globale -> nom local (ports importés) */
#define GMAP 16384
static struct { uint32_t pid, gname, local; } gmap[GMAP];

static uint32_t gmap_find(uint32_t pid, uint32_t gname)
{
    for (uint32_t i = (pid * 31u + gname) % GMAP, k = 0; k < GMAP && gmap[i].pid; k++, i = (i + 1) % GMAP)
        if (gmap[i].pid == pid && gmap[i].gname == gname) return gmap[i].local;
    return 0;
}

static void gmap_set(uint32_t pid, uint32_t gname, uint32_t local)
{
    uint32_t i = (pid * 31u + gname) % GMAP;
    for (uint32_t k = 0; k < GMAP && gmap[i].pid && !(gmap[i].pid == pid && gmap[i].gname == gname); k++)
        i = (i + 1) % GMAP;
    gmap[i].pid = pid; gmap[i].gname = gname; gmap[i].local = local;
}

static uint32_t type_of_disp(uint32_t d)
{
    return d == MT_MOVE_RECEIVE ? MT_PORT_RECEIVE : (d == MT_MOVE_SEND_ONCE || d == MT_MAKE_SEND_ONCE) ? MT_PORT_SEND_ONCE
                                                                                                       : MT_PORT_SEND;
}

/* nom local -> indice (+1) dans la table d'identités du message */
/* entrée mémoire sans plus aucun droit : objet et nom libérés */
static void mem_entry_check_locked(struct port *p)
{
    if (!p || p->kobj != KOBJ_MEMENTRY || p->send_refs) return;
    mig_mem_entry_free(p->name);
    p->kobj = KOBJ_NONE;
    destroy_port_locked(p);
}

/* Un message emporte ce droit : s'il s'agit d'un mandataire, il n'est plus
 * compté ici. Son propriétaire le recompte en le recevant ; s'il part vers un
 * troisième processus (qui le rendra un jour), on le déclare au propriétaire. */
static void proxy_sent_locked(const struct gref *g)
{
    if (g->type & 0x100) { /* entrée mémoire : le récepteur a désormais son propre objet */
        struct port *e = P(g->name);
        if (e && e->send_refs) e->send_refs--;
        mem_entry_check_locked(e);
        return;
    }
    uint32_t l = g->pid == (uint32_t)getpid() ? 0 : gmap_find(g->pid, g->name), t = g->type & 0xff;
    struct port *p = l ? P(l) : NULL;
    if (!p || !p->fwd_pid || !p->gpid) return;
    if (t == MT_PORT_SEND_ONCE && p->sonce_refs) p->sonce_refs--;
    if (t != MT_PORT_SEND || !p->send_refs) return;
    p->send_refs--;
    proxy_release_locked(p);
}
static void proxy_retain_locked(const struct gref *g, uint32_t to)
{
    uint32_t l = g->pid == (uint32_t)getpid() ? 0 : gmap_find(g->pid, g->name);
    struct port *p = l ? P(l) : NULL;
    if (!p || !p->fwd_pid || !p->gpid || (g->type & 0xff) != MT_PORT_SEND || to == p->fwd_pid) return;
    struct frame_hdr h = {sizeof h, FRAME_RETAIN, (uint32_t)getpid(), p->gpid, p->gname, 0, 1, 0, {0}, {0}};
    pend_frame(p->fwd_pid, &h, sizeof h);
}

static uint32_t gref_add(struct gref *t, uint32_t *n, uint32_t max, uint32_t name, uint32_t type, uint32_t to_pid)
{
    if (name == 0 || name == 0xffffffffu) return name;
    struct port *p = P(name);
    if (!p || *n >= max) return 0;
    struct gref g = {p->gpid ? p->gpid : (uint32_t)getpid(), p->gpid ? p->gname : p->name, type, 0, 0, 0, {0}};
    if (p->kobj == KOBJ_MEMENTRY && mig_mem_entry_export(p->name, g.shm, &g.size, &g.off)) g.type |= 0x100;
    if (p->kobj == KOBJ_EVENTLINK && eventlink_export(p->name, g.shm, &g.off)) g.type |= 0x200;
    if (p->kobj == KOBJ_SEMA && sema_export(p->name, g.shm)) g.type |= 0x400;
    if (p->kobj == KOBJ_IOKIT && !p->gpid) { int nd = iokit_entry_node(p->name); if (nd >= 0) { g.type |= 0x800; g.off = (uint64_t)nd; } }
    if (type == MT_PORT_RECEIVE) { /* droit de réception cédé : le port devient mandataire */
        p->receive = false;
        p->n_sets = 0;
        p->fwd_pid = to_pid;
    }
    t[*n] = g;
    return ++*n;
}

/* Message au format du récepteur (noms locaux) vers le processus détenteur
 * de `dst`. Consomme m. */
static void pont_dump(const char *quand, const struct kmsg *m);
static void forward_locked(struct port *dst, struct kmsg *m)
{
    pont_dump("départ", m);
    uint32_t to = dst->fwd_pid;
    struct gref refs[512];
    uint32_t nref = 0, bits, reply;
    size_t cap = sizeof(struct frame_hdr) + m->size + 4096, blen = 0;
    uint8_t *blob = malloc(cap);
    memcpy(&bits, m->data, 4);
    memcpy(&reply, m->data + 8, 4);
    reply = gref_add(refs, &nref, 512, reply, bits & 0x1f, to);
    memcpy(m->data + 8, &reply, 4);
    memset(m->data + 12, 0, 4);
    if ((bits & MACH_MSGH_BITS_COMPLEX) && m->size >= 28) {
        uint8_t *d = m->data + 28, *end = m->data + m->size;
        uint32_t n;
        memcpy(&n, m->data + 24, 4);
        for (uint32_t i = 0; i < n && d + 12 <= end; i++) {
            uint8_t type = d[11];
            if (type == 0 || type == 4) {
                uint32_t *nm = (uint32_t *)(type == 0 ? d : d + 12);
                *nm = gref_add(refs, &nref, 512, *nm, d[10], to);
                d += type == 0 ? 12 : 16;
                continue;
            }
            if (type != 1 && type != 2 && type != 3) break;
            uint64_t addr;
            uint32_t cnt, size;
            memcpy(&addr, d, 8);
            memcpy(&cnt, d + 12, 4);
            size = type == 2 ? cnt * 4 : cnt;
            if (blen + size + 8 > cap - sizeof(struct frame_hdr) - m->size) {
                cap += size + 8 + 4096;
                blob = realloc(blob, cap);
            }
            uint8_t *dst_b = blob + sizeof(struct frame_hdr) + m->size + blen;
            if (type == 2) {
                uint32_t t = type_of_disp(d[10]);
                for (uint32_t k = 0; k < cnt; k++) {
                    uint32_t v = addr ? gref_add(refs, &nref, 512, ((uint32_t *)addr)[k], t, to) : 0;
                    memcpy(dst_b + 4 * k, &v, 4);
                }
            } else if (size && addr) {
                memcpy(dst_b, (const void *)addr, size);
            }
            if (addr && size && (addr & 4095) == 0) munmap((void *)addr, (size + 4095) & ~4095ul);
            uint64_t off = blen;
            memcpy(d, &off, 8);
            blen += (size + 7) & ~7u;
            d += 16;
        }
    }
    struct frame_hdr h = {0, FRAME_MAGIC, (uint32_t)getpid(), dst->gpid ? dst->gpid : (uint32_t)getpid(),
                          dst->gpid ? dst->gname : dst->name, m->size, nref, (uint32_t)blen, {0}, {0}};
    fill_audit(m, h.sec, h.audit);
    if (m->sender == S_REMOTE) h.src_pid = m->audit[5];
    size_t total = sizeof h + m->size + blen + nref * sizeof(struct gref);
    uint8_t *f = malloc(total);
    h.len = (uint32_t)total;
    memcpy(f, &h, sizeof h);
    memcpy(f + sizeof h, m->data, m->size);
    memcpy(f + sizeof h + m->size, refs, nref * sizeof(struct gref));
    memcpy(f + sizeof h + m->size + nref * sizeof(struct gref), blob + sizeof h + m->size, blen);
    LOG(2, "pont : message id %d vers le processus %u (port %u:%#x, %u droit(s), %zu octets hors ligne)\n",
        *(int32_t *)(m->data + 20), to, h.dst_gpid, h.dst_gname, nref, blen);
    /* ordre : déclaration, message, puis restitution éventuelle */
    for (uint32_t i = 0; i < nref; i++) proxy_retain_locked(&refs[i], to);
    pend_frame(to, f, (uint32_t)total);
    for (uint32_t i = 0; i < nref; i++) proxy_sent_locked(&refs[i]);
    /* droit de réception cédé : les messages déjà en file suivent le port
     * (appleeventsd remet ainsi à une application l'ordre d'ouvrir un document) */
    for (uint32_t i = 0; i < nref; i++) {
        if ((refs[i].type & 0xff) != MT_PORT_RECEIVE) continue;
        struct port *q = P(refs[i].pid == (uint32_t)getpid() ? refs[i].name : gmap_find(refs[i].pid, refs[i].name));
        while (q && q->fwd_pid == to && q->head) {
            struct kmsg *k = q->head;
            q->head = k->next;
            if (!q->head) q->tail = NULL;
            q->count--;
            LOG(1, "pont : message en file sur %#x remis au processus %u avec le port\n", q->name, to);
            forward_locked(q, k);
        }
    }
    free(f);
    free(blob);
    free(m);
}

/* identité globale -> nom local (mandataire créé si besoin) */
static uint32_t gref_resolve(const struct gref *g)
{
    struct port *p = NULL;
    if (g->type & 0x100) { /* entrée mémoire : toujours un nouvel objet local, projetable */
        p = alloc_locked(0);
        if (!p) return 0;
        p->kobj = KOBJ_MEMENTRY;
        p->send_refs = 1;
        mig_mem_entry_import(p->name, g->shm, g->size, g->off);
        return p->name;
    }
    if ((g->type & 0x200) && g->pid != (uint32_t)getpid()) { /* extrémité d'EventLink : objet local reconstruit */
        p = alloc_locked(0);
        if (!p) return 0;
        p->kobj = KOBJ_EVENTLINK;
        p->send_refs = 1;
        if (!eventlink_import(p->name, g->shm, g->off)) p->kobj = KOBJ_NONE;
        return p->name;
    }
    if ((g->type & 0x400) && g->pid != (uint32_t)getpid()) { /* sémaphore : compteur partagé (sema.c) */
        p = alloc_locked(0);
        if (!p) return 0;
        p->kobj = KOBJ_SEMA;
        p->send_refs = 1;
        if (!sema_import(p->name, g->shm)) p->kobj = KOBJ_NONE;
        return p->name;
    }
    if ((g->type & 0x800) && g->pid != (uint32_t)getpid()) { /* objet du registre IOKit : nom local du nœud */
        uint32_t l = iokit_entry_port((int)g->off);
        p = l ? P(l) : NULL;
        if (!p || p->kobj != KOBJ_IOKIT) {
            p = alloc_locked(0);
            if (!p) return 0;
            p->kobj = KOBJ_IOKIT;
            iokit_entry_set_port((int)g->off, p->name);
        }
        p->send_refs++;
        return p->name;
    }
    if (g->pid == (uint32_t)getpid()) p = P(g->name);
    else {
        uint32_t l = gmap_find(g->pid, g->name);
        p = l ? P(l) : NULL;
        if (!p) {
            p = alloc_locked(0);
            if (!p) return 0;
            p->gpid = g->pid;
            p->gname = g->name;
            p->fwd_pid = g->pid;
            gmap_set(g->pid, g->name, p->name);
        }
    }
    if (!p) return 0;
    uint32_t t = g->type & 0xff;
    if (t == MT_PORT_RECEIVE) {
        p->receive = true;
        p->fwd_pid = 0;
        p->dead = false;
        if (g->pid != (uint32_t)getpid() && !p->remote_send) { p->remote_send = g->pid; p->send_refs++; }
    }
    else if (t == MT_PORT_SEND_ONCE) p->sonce_refs++;
    else {
        p->send_refs++;
        if (p->fwd_pid) p->rx_send++;
    }
    return p->name;
}

static int send_to_kobject(const uint8_t *msg, uint32_t size);

/* diagnostic : OPENMAC_PONT_DUMP=id affiche les mots du message d'identifiant id */
static void pont_dump(const char *quand, const struct kmsg *m)
{
    const char *e = getenv("OPENMAC_PONT_DUMP"); /* identifiant de message, ou « xpc » : contenu en clair */
    if (e && !strcmp(e, "xpc")) {
        static __thread char t[6000];
        launchd_describe(m->data, m->size, t, sizeof t);
        if (t[0] != '(') LOG(0, "xpc %s %#x : %s\n", quand, *(const uint32_t *)(m->data + 20), t);
        return;
    }
    if (!e || *(const int32_t *)(m->data + 20) != (int32_t)strtol(e, NULL, 0)) return;
    char hx[1024] = "";
    for (uint32_t i = 0; i < m->size && i < 240; i += 4)
        snprintf(hx + strlen(hx), sizeof hx - strlen(hx), " %08x", *(const uint32_t *)(m->data + i));
    LOG(0, "pont %s :%s\n", quand, hx);
}

/* Propriétés de la session graphique (réponse 29116 de WindowServer, plist
 * binaire) : sans loginwindow, kCGSessionLoginDoneKey reste faux et Réglages
 * Système quitte aussitôt. La session est bien ouverte : sa valeur devient vraie. */
static void session_ouverte(uint8_t *b, uint32_t n)
{
    if (n < 48 || memcmp(b, "bplist00", 8) || !memmem(b, n, "kCGSessionLoginDoneKey", 22)) return;
    const uint8_t *t = b + n - 32; /* fin : tailles, nombre d'objets, objet racine, table des positions */
    uint32_t so = t[6], sr = t[7];
    uint64_t v[3];
    memcpy(v, t + 8, 24);
    uint64_t no = __builtin_bswap64(v[0]), top = __builtin_bswap64(v[1]), tab = __builtin_bswap64(v[2]);
    if (!so || so > 8 || !sr || sr > 8 || tab >= n || no > n || top >= no || tab + no * so > n) return;
#define GROS(p, c) ({ uint64_t r_ = 0; for (uint32_t i_ = 0; i_ < (c); i_++) r_ = r_ << 8 | (p)[i_]; r_; })
    uint64_t d = GROS(b + tab + top * so, so);
    if (d >= tab || (b[d] & 0xf0) != 0xd0 || (b[d] & 15) == 15) return;
    uint32_t nb = b[d] & 15;
    if (d + 1 + 2 * nb * sr > tab) return;
    for (uint32_t i = 0; i < nb; i++) {
        uint64_t kr = GROS(b + d + 1 + i * sr, sr), vr = GROS(b + d + 1 + (nb + i) * sr, sr);
        if (kr >= no || vr >= no) return;
        uint64_t ko = GROS(b + tab + kr * so, so), vo = GROS(b + tab + vr * so, so);
        if (ko + 25 <= tab && b[ko] == 0x5f && b[ko + 1] == 0x10 && b[ko + 2] == 22 &&
            !memcmp(b + ko + 3, "kCGSessionLoginDoneKey", 22) && vo < tab && b[vo] == 8) b[vo] = 9;
    }
#undef GROS
}

/* Libère les mandataires sur lesquels il ne reste aucun droit. À n'appeler
 * que lorsque l'appelant ne tient aucun pointeur de port. */
static void proxy_sweep_locked(void)
{
    static unsigned calls;
    if (getenv("OPENMAC_SANS_BALAI") || ++calls % 1024) return;
    int n = 0;
    for (uint32_t i = 16; i < end_index; i++) {
        struct port *p = &ports[i];
        if (!p->used || !p->gpid || !p->fwd_pid || p->receive || p->kobj || p->send_refs || p->sonce_refs ||
            p->count || p->n_nreq || p->rx_send) continue;
        destroy_port_locked(p);
        n++;
    }
    memset(gmap, 0, sizeof gmap);
    for (uint32_t i = 1; i < end_index; i++)
        if (ports[i].used && ports[i].gpid) gmap_set(ports[i].gpid, ports[i].gname, ports[i].name);
    if (n) LOG(2, "pont : %d mandataire(s) inutilisé(s) libéré(s)\n", n);
}

/* Message reçu d'un autre processus (pont.c) */
__thread bool t_distant;
void ipc_pont_receive(const uint8_t *f, uint32_t len)
{
    struct frame_hdr h;
    if (len < sizeof h) return;
    memcpy(&h, f, sizeof h);
    size_t need = sizeof h + (size_t)h.msg_size + (size_t)h.n_gref * sizeof(struct gref) + h.blob_size;
    if (h.magic == FRAME_RELEASE || h.magic == FRAME_RETAIN) {
        pthread_mutex_lock(&ipc_lock);
        struct port *p = h.dst_gpid == (uint32_t)getpid() ? P(h.dst_gname) : P(gmap_find(h.dst_gpid, h.dst_gname));
        if (p && !p->fwd_pid && h.magic == FRAME_RETAIN) p->send_refs += h.n_gref;
        else if (p && !p->fwd_pid) {
            p->send_refs = p->send_refs > h.n_gref ? p->send_refs - h.n_gref : 0;
            LOG(2, "pont : %u droit(s) d'envoi rendu(s) par %u pour %#x (reste %u)\n", h.n_gref, h.src_pid, p->name,
                p->send_refs);
            check_no_senders_locked(p);
        }
        pthread_mutex_unlock(&ipc_lock);
        return;
    }
    if (h.magic != FRAME_MAGIC || need > len || h.msg_size < 24) return;
    const struct gref *refs = (const struct gref *)(f + sizeof h + h.msg_size);
    const uint8_t *blob = (const uint8_t *)(refs + h.n_gref);
    pthread_mutex_lock(&ipc_lock);
    proxy_sweep_locked();
    struct port *dst = h.dst_gpid == (uint32_t)getpid() ? P(h.dst_gname)
                                                        : P(gmap_find(h.dst_gpid, h.dst_gname));
    if (!dst || dst->dead) {
        LOG(1, "pont : port %u:%#x inconnu, message perdu\n", h.dst_gpid, h.dst_gname);
        pthread_mutex_unlock(&ipc_lock);
        return;
    }
    if (dst->fwd_pid) { /* réception cédée entre-temps : relais */
        pend_frame(dst->fwd_pid, f, len);
        pthread_mutex_unlock(&ipc_lock);
        pont_flush();
        return;
    }
    struct kmsg *m = malloc(sizeof *m + h.msg_size);
    m->sender = S_REMOTE;
    memcpy(m->sec, h.sec, 8);
    memcpy(m->audit, h.audit, 32);
    m->size = h.msg_size;
    memcpy(m->data, f + sizeof h, h.msg_size);
#define RES(v) ((v) == 0 || (v) == 0xffffffffu || (v) > h.n_gref ? ((v) == 0xffffffffu ? (v) : 0) : gref_resolve(&refs[(v) - 1]))
    uint32_t bits, reply;
    memcpy(&bits, m->data, 4);
    memcpy(&reply, m->data + 8, 4);
    reply = RES(reply);
    memcpy(m->data + 8, &reply, 4);
    memcpy(m->data + 12, &dst->name, 4);
    if ((bits & MACH_MSGH_BITS_COMPLEX) && m->size >= 28) {
        uint8_t *d = m->data + 28, *end = m->data + m->size;
        uint32_t n;
        memcpy(&n, m->data + 24, 4);
        for (uint32_t i = 0; i < n && d + 12 <= end; i++) {
            uint8_t type = d[11];
            if (type == 0 || type == 4) {
                uint32_t *nm = (uint32_t *)(type == 0 ? d : d + 12);
                *nm = RES(*nm);
                d += type == 0 ? 12 : 16;
                continue;
            }
            if (type != 1 && type != 2 && type != 3) break;
            uint64_t off;
            uint32_t cnt, size;
            memcpy(&off, d, 8);
            memcpy(&cnt, d + 12, 4);
            size = type == 2 ? cnt * 4 : cnt;
            uint64_t na = 0;
            if (size && off + size <= h.blob_size) {
                size_t l = (size + 4095) & ~4095ul;
                void *mm = mmap(NULL, l, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
                if (mm != MAP_FAILED) {
                    na = (uint64_t)mm;
                    if (type == 2)
                        for (uint32_t k = 0; k < cnt; k++) {
                            uint32_t v;
                            memcpy(&v, blob + off + 4 * k, 4);
                            ((uint32_t *)mm)[k] = RES(v);
                        }
                    else memcpy(mm, blob + off, size);
                    if (*(const int32_t *)(m->data + 20) == 29116 && type != 2) session_ouverte(mm, size);
                }
            }
            memcpy(d, &na, 8);
            d[8] = 0;
            d += 16;
        }
    }
#undef RES
    LOG(2, "pont : message id %d du processus %u pour %#x\n", *(int32_t *)(m->data + 20), h.src_pid, dst->name);
    pont_dump("arrivée", m);
    if (dst->kobj > 0) {
        /* objet noyau de ce processus : remis au format de l'émetteur */
        uint32_t rb = ((bits >> 8) & 0x1f) | ((bits & 0x1f) << 8) | (bits & MACH_MSGH_BITS_COMPLEX);
        uint32_t loc, rem;
        memcpy(&loc, m->data + 8, 4);
        memcpy(&rem, m->data + 12, 4);
        memcpy(m->data, &rb, 4);
        memcpy(m->data + 8, &rem, 4);
        memcpy(m->data + 12, &loc, 4);
        pthread_mutex_unlock(&ipc_lock);
        t_distant = true;
        send_to_kobject(m->data, m->size);
        t_distant = false;
        free(m);
        pont_flush();
        return;
    }
    enqueue_locked(dst, m);
    pthread_mutex_unlock(&ipc_lock);
}

/* Processus `pid` disparu : ses ports mandataires meurent (notifications
 * « nom mort » à ceux qui les ont demandées). */
void ipc_pont_process_died(uint32_t pid)
{
    pthread_mutex_lock(&ipc_lock);
    int n = 0;
    for (uint32_t i = 1; i < end_index; i++) {
        struct port *p = &ports[i];
        if (p->used && p->remote_send == pid) { /* ses émetteurs disparaissent */
            p->remote_send = 0;
            if (p->send_refs) p->send_refs--;
            check_no_senders_locked(p);
        }
        if (!p->used || p->dead || p->fwd_pid != pid) continue;
        p->fwd_pid = 0;
        destroy_port_locked(p);
        n++;
    }
    pthread_mutex_unlock(&ipc_lock);
    LOG(1, "pont : processus %u terminé, %d port(s) mort(s)\n", pid, n);
}

/* Port mandataire vers le port `name` du processus `pid` (droit d'envoi). */
uint32_t ipc_pont_proxy(uint32_t pid, uint32_t name)
{
    struct gref g = {.pid = pid, .name = name, .type = MT_PORT_SEND};
    pthread_mutex_lock(&ipc_lock);
    uint32_t l = gref_resolve(&g);
    /* droit obtenu par l'annuaire, pas par un message : le propriétaire ne
     * l'a pas compté, il ne doit donc pas lui être rendu */
    struct port *p = P(l);
    if (p && p->rx_send) p->rx_send--;
    pthread_mutex_unlock(&ipc_lock);
    return l;
}

uint32_t ipc_task_pid(uint32_t name)
{
    if (name == PORT_TASK) return (uint32_t)getpid();
    pthread_mutex_lock(&ipc_lock);
    struct port *p = P(name);
    uint32_t r = p && p->fwd_pid && p->gname == PORT_TASK ? p->fwd_pid : 0;
    pthread_mutex_unlock(&ipc_lock);
    return r;
}

/* ---- envoi ---- */

static void post_reply_locked(uint32_t reply_port, const uint8_t *msg, uint32_t len, int sender);

/* OPENMAC_PAS_DEVANT=1 : le premier « passer au premier plan » du processus
 * (SkyLight, SetFrontProcessWithInfo) est refusé, comme sur un Mac où une
 * application est déjà devant. Sinon l'agent du fond d'écran prend la place au
 * démarrage, et la première vraie application ne peut plus s'activer. */
static bool refuser_devant_locked(int32_t id, uint32_t reply)
{
    static int reste = -1;
    if (id != 30577 || !reply) return false;
    if (reste < 0) reste = getenv("OPENMAC_PAS_DEVANT") ? 1 : 0;
    if (!reste) return false;
    reste = 0;
    uint32_t r[9] = {18u << 8, 36, 0, reply, 0, 30677, 0, 1, 1000 /* kCGErrorFailure */};
    post_reply_locked(reply, (const uint8_t *)r, sizeof r, S_SELF);
    LOG(1, "premier plan : demande de ce service refusée\n");
    return true;
}

static int send_locked(const uint8_t *msg, uint32_t size)
{
    if (size < 24 || (size & 3)) return MACH_SEND_INVALID_HEADER;
    uint32_t bits, remote, local;
    memcpy(&bits, msg, 4);
    memcpy(&remote, msg + 8, 4);
    memcpy(&local, msg + 12, 4);
    struct port *dst = P(remote);
    if (!dst || dst->dead || dst->is_set) return MACH_SEND_INVALID_DEST;
    if (local && local != 0xffffffffu && !P(local)) return MACH_SEND_INVALID_REPLY;

    struct kmsg *m = malloc(sizeof *m + size);
    m->sender = S_SELF;
    m->size = size;
    memcpy(m->data, msg, size);
    int rt = carry_right_locked(local, (uint8_t)((bits >> 8) & 0x1f), false);
    int dt = carry_right_locked(remote, (uint8_t)(bits & 0x1f), true);
    if (dt < 0) { free(m); return MACH_SEND_INVALID_DEST; }
    if (bits & MACH_MSGH_BITS_COMPLEX) {
        int r = process_body_locked(m);
        if (r) { free(m); return r; }
    }
    /* En-tête tel que vu par le récepteur : remote = port de réponse,
     * local = port destinataire ; bons de voucher ignorés. */
    uint32_t rbits = (bits & MACH_MSGH_BITS_COMPLEX) | (uint32_t)(local ? rt : 0) | ((uint32_t)dt << 8);
    memcpy(m->data, &rbits, 4);
    memcpy(m->data + 8, &local, 4);
    memcpy(m->data + 12, &remote, 4);
    memset(m->data + 16, 0, 4); /* voucher */
    int32_t id;
    memcpy(&id, m->data + 20, 4);
    if (dst->fwd_pid && refuser_devant_locked(id, local)) { free(m); return MACH_MSG_SUCCESS; }
    if (dst->fwd_pid) forward_locked(dst, m);
    else enqueue_locked(dst, m);
    return MACH_MSG_SUCCESS;
}

/* Réponse fabriquée par mig.c : déjà au format du récepteur. */
static void post_reply_locked(uint32_t reply_port, const uint8_t *msg, uint32_t len, int sender)
{
    struct port *p = P(reply_port);
    if (!p || p->dead) return;
    struct kmsg *m = malloc(sizeof *m + len);
    m->sender = sender;
    m->size = len;
    memcpy(m->data, msg, len);
    memcpy(m->data + 12, &reply_port, 4); /* local = port de réponse */
    if (p->sonce_refs) p->sonce_refs--;    /* droit d'envoi unique consommé */
    if (p->fwd_pid) forward_locked(p, m);
    else enqueue_locked(p, m);
}

/* Message émis par le « noyau » (minuteries...), déjà au format du récepteur. */
void ipc_post_kernel_msg(uint32_t port, const void *msg, uint32_t len)
{
    pthread_mutex_lock(&ipc_lock);
    struct port *p = P(port);
    if (p && !p->dead) {
        struct kmsg *m = malloc(sizeof *m + len);
    m->sender = S_KERNEL;
        m->size = len;
        memcpy(m->data, msg, len);
        enqueue_locked(p, m);
        LOG(2, "message noyau mis en file sur %#x (%u en attente)\n", port, p->count);
    } else LOG(1, "message noyau pour %#x perdu (port %s)\n", port, p ? "mort" : "inconnu");
    pthread_mutex_unlock(&ipc_lock);
}

/* ---- réception ---- */

static uint32_t trailer_size(uint32_t elements)
{
    static const uint32_t sz[] = {8, 12, 20, 52, 60, 68, 68, 68, 68};
    return elements < 9 ? sz[elements] : 68;
}

static void write_trailer(uint8_t *t, uint32_t elements, uint32_t seqno, uint64_t context, const struct kmsg *m)
{
    uint32_t size = trailer_size(elements);
    memset(t, 0, size);
    uint32_t type = 0;
    memcpy(t, &type, 4);
    memcpy(t + 4, &size, 4);
    if (size >= 12) memcpy(t + 8, &seqno, 4);
    uint32_t sec[2], audit[8];
    fill_audit(m, sec, audit);
    if (size >= 20) memcpy(t + 12, sec, 8);
    if (size >= 52) memcpy(t + 20, audit, 32);
    if (size >= 60) memcpy(t + 52, &context, 8);
}

/* Reçoit sur `name` dans buf[0..cap). timeout_ns < 0 : attente infinie.
 * *out_size : taille du message reçu (avec trailer) ou nécessaire. */
static int receive_locked(uint32_t name, uint32_t option, uint8_t *buf, uint32_t cap, int64_t timeout_ns,
                          uint32_t *out_size)
{
    struct port *p = P(name);
    if (!p || !(p->receive || p->is_set)) return MACH_RCV_INVALID_NAME;
    struct timespec deadline;
    if (timeout_ns > 0) {
        clock_gettime(CLOCK_REALTIME, &deadline);
        deadline.tv_sec += timeout_ns / 1000000000;
        deadline.tv_nsec += timeout_ns % 1000000000;
        if (deadline.tv_nsec >= 1000000000) { deadline.tv_sec++; deadline.tv_nsec -= 1000000000; }
    }
    struct port *src;
    while (!(src = ready_port_locked(p))) {
        if (p->dead) return MACH_RCV_PORT_DIED;
        if (timeout_ns == 0) return MACH_RCV_TIMED_OUT;
        LOG(2, "mach_msg : attente d'un message sur %#x (délai %ld ms)\n", name, timeout_ns < 0 ? -1L : (long)(timeout_ns / 1000000));
        if (timeout_ns < 0) log_apple_backtrace("attente");
        int r = timeout_ns > 0 ? pthread_cond_timedwait(&p->cond, &ipc_lock, &deadline)
                               : pthread_cond_wait(&p->cond, &ipc_lock);
        if (r == ETIMEDOUT && !ready_port_locked(p)) return MACH_RCV_TIMED_OUT;
        p = P(name);
        if (!p) return MACH_RCV_PORT_DIED; /* détruit pendant l'attente */
    }
    struct kmsg *m = src->head;
    uint32_t elements = MACH_RCV_TRAILER_ELEMENTS(option);
    uint32_t need = m->size + trailer_size(elements);
    if (out_size) *out_size = need;
    if (need > cap) {
        if (option & MACH_RCV_LARGE) {
            /* Message laissé en file ; l'appelant apprend la taille nécessaire. */
            if (cap >= 24) {
                memcpy(buf + 4, &need, 4);
                memcpy(buf + 12, &src->name, 4);
            }
            return MACH_RCV_TOO_LARGE;
        }
        free(dequeue_locked(src));
        return MACH_RCV_TOO_LARGE;
    }
    uint32_t seqno = src->seqno;
    LOG(2, "mach_msg : reçu sur %#x (port %#x) id %u, %u octets\n", name, src->name, *(uint32_t *)(m->data + 20), m->size);
    dequeue_locked(src);
    memcpy(buf, m->data, m->size);
    write_trailer(buf + m->size, elements, seqno, src->context, m);
    free(m);
    return MACH_MSG_SUCCESS;
}

/* ---- mach_msg ---- */

/* Envoi vers un objet noyau : la réponse MIG va dans la file du port de réponse. */
static int send_to_kobject(const uint8_t *msg, uint32_t size)
{
    static __thread uint8_t reply[16384]; /* réponses MIG en ligne : jusqu'à 4096 octets de structure + en-têtes */
    uint32_t local;
    memcpy(&local, msg + 12, 4);
    uint32_t remote;
    memcpy(&remote, msg + 8, 4);
    int k = ipc_kobject_type(remote);
    int sender = k == KOBJ_BOOTSTRAP ? S_LAUNCHD : k == KOBJ_WINDOWSERVER ? S_WINDOWSERVER : S_KERNEL;
    /* Connexion XPC : le message d'enregistrement (« w00t ») remet au
     * service le droit de réception du port sur lequel le client enverra
     * ses requêtes (premier descripteur). */
    uint32_t bits, id;
    memcpy(&bits, msg, 4);
    memcpy(&id, msg + 20, 4);
    if (id == 0x77303074 && (bits & MACH_MSGH_BITS_COMPLEX) && size >= 40) {
        uint32_t conn;
        memcpy(&conn, msg + 28, 4);
        ipc_kobject_adopt(conn, k);
        LOG(1, "connexion XPC : port %#x confié au service (type %d)\n", conn, k);
        return MACH_MSG_SUCCESS;
    }
    uint32_t len = mig_handle(msg, size, reply, sizeof reply);
    if (len && local) {
        pthread_mutex_lock(&ipc_lock);
        post_reply_locked(local, reply, len, sender);
        pthread_mutex_unlock(&ipc_lock);
        pont_flush();
    }
    return MACH_MSG_SUCCESS;
}

int64_t ipc_mach_msg(void *msg, void *rcv_buf, uint32_t option, uint32_t send_size, uint32_t rcv_size,
                     uint32_t rcv_name, int64_t timeout_ms_or_neg)
{
    int r = MACH_MSG_SUCCESS;
    if (option & MACH_SEND_MSG) {
        uint32_t remote;
        memcpy(&remote, (uint8_t *)msg + 8, 4);
        int kobj = ipc_kobject_type(remote);
        if (kobj > 0) {
            r = send_to_kobject(msg, send_size);
        } else {
            pthread_mutex_lock(&ipc_lock);
            r = send_locked(msg, send_size);
            pthread_mutex_unlock(&ipc_lock);
            pont_flush();
        }
        if (r) {
            LOG(1, "mach_msg : envoi vers %#x refusé (%#x), id %d\n", remote, r, ((int32_t *)msg)[5]);
            return r;
        }
    }
    if (option & MACH_RCV_MSG) {
        int64_t t = (option & MACH_RCV_TIMEOUT) ? timeout_ms_or_neg * 1000000 : -1;
        pthread_mutex_lock(&ipc_lock);
        r = receive_locked(rcv_name, option, rcv_buf, rcv_size, t, NULL);
        pthread_mutex_unlock(&ipc_lock);
    }
    return r;
}

/* Réception non bloquante pour un knote EVFILT_MACHPORT. */
int ipc_kevent_receive(uint32_t name, uint32_t option, uint8_t *buf, uint32_t cap, uint32_t *size,
                       uint32_t *ready_name)
{
    pthread_mutex_lock(&ipc_lock);
    struct port *p = P(name), *src = p ? ready_port_locked(p) : NULL;
    if (ready_name) *ready_name = src ? src->name : 0;
    int r;
    if (!src) {
        r = MACH_RCV_TIMED_OUT;
    } else if (!(option & MACH_RCV_MSG) || !buf) {
        *size = src->head->size + trailer_size(MACH_RCV_TRAILER_ELEMENTS(option));
        r = MACH_RCV_TOO_LARGE;
    } else {
        r = receive_locked(name, option | MACH_RCV_LARGE, buf, cap, 0, size);
    }
    pthread_mutex_unlock(&ipc_lock);
    return r;
}

/* ---- opérations sur les ports (traps et routines MIG) ---- */

#define RIGHT_SEND 0
#define RIGHT_RECEIVE 1
#define RIGHT_SEND_ONCE 2
#define RIGHT_PORT_SET 3
#define RIGHT_DEAD_NAME 4

int ipc_port_allocate(int right, uint32_t *name)
{
    pthread_mutex_lock(&ipc_lock);
    struct port *p = alloc_locked(0);
    int r = KERN_SUCCESS;
    if (!p) r = 6; /* KERN_RESOURCE_SHORTAGE */
    else if (right == RIGHT_RECEIVE) p->receive = true;
    else if (right == RIGHT_PORT_SET) p->is_set = true;
    else if (right == RIGHT_DEAD_NAME) { p->dead = true; p->send_refs = 1; }
    else { p->used = false; r = KERN_INVALID_VALUE; }
    if (r == KERN_SUCCESS) *name = p->name;
    pthread_mutex_unlock(&ipc_lock);
    return r;
}

/* mach_port_construct : options {flags, qlimit, ...} */
int ipc_port_construct(const uint32_t *opts, uint64_t context, uint32_t *name)
{
    uint32_t flags = opts ? opts[0] : 0;
    pthread_mutex_lock(&ipc_lock);
    struct port *p = alloc_locked(0);
    if (!p) { pthread_mutex_unlock(&ipc_lock); return 6; }
    p->receive = true;
    p->context = context;
    if (flags & 0x2) p->qlimit = opts[1];  /* MPO_QLIMIT */
    if (flags & 0x10) { p->send_refs = 1; p->mscount = 1; } /* MPO_INSERT_SEND_RIGHT */
    *name = p->name;
    pthread_mutex_unlock(&ipc_lock);
    return KERN_SUCCESS;
}

void ipc_port_set_service(uint32_t name)
{
    pthread_mutex_lock(&ipc_lock);
    struct port *p = P(name);
    if (p) p->service = true;
    pthread_mutex_unlock(&ipc_lock);
}

/* Droit de réception libéré. Celui d'un service retourne à launchd : le port
 * et sa file survivent jusqu'au prochain enregistrement. */
static void drop_receive_locked(struct port *p)
{
    if (!p->service || !p->receive) { destroy_port_locked(p); return; }
    p->n_sets = 0;
    p->context = 0;
}

int ipc_port_destruct(uint32_t name, int32_t srdelta)
{
    pthread_mutex_lock(&ipc_lock);
    struct port *p = P(name);
    int r = KERN_SUCCESS;
    if (!p || !p->receive) r = KERN_INVALID_RIGHT;
    else {
        if (srdelta < 0 && p->send_refs >= (uint32_t)-srdelta) p->send_refs += (uint32_t)srdelta;
        drop_receive_locked(p);
    }
    pthread_mutex_unlock(&ipc_lock);
    return r;
}

int ipc_port_mod_refs(uint32_t name, int right, int32_t delta)
{
    pthread_mutex_lock(&ipc_lock);
    struct port *p = P(name);
    int r = KERN_SUCCESS;
    if (!p) {
        r = name ? KERN_INVALID_NAME : KERN_SUCCESS;
    } else if (right == RIGHT_RECEIVE || right == RIGHT_PORT_SET) {
        if (delta < 0) drop_receive_locked(p);
    } else {
        uint32_t *c = right == RIGHT_SEND_ONCE ? &p->sonce_refs : &p->send_refs;
        if (delta < 0 && *c < (uint32_t)-delta) *c = 0;
        else *c += (uint32_t)delta;
        if (delta < 0) { check_no_senders_locked(p); proxy_release_locked(p); }
        if (p->kobj == KOBJ_MEMENTRY) mem_entry_check_locked(p);
        else if (p->dead && !p->receive && p->send_refs == 0 && p->sonce_refs == 0) destroy_port_locked(p);
    }
    pthread_mutex_unlock(&ipc_lock);
    pont_flush();
    return r;
}

/* mach_port_get_refs(name, right) -> nombre de références (droit absent : 0) */
int ipc_port_get_refs(uint32_t name, int right, uint32_t *refs)
{
    pthread_mutex_lock(&ipc_lock);
    struct port *p = P(name);
    int r = KERN_SUCCESS;
    *refs = 0;
    if (!p) r = KERN_INVALID_NAME;
    else if (right == RIGHT_RECEIVE) *refs = p->receive ? 1 : 0;
    else if (right == RIGHT_PORT_SET) *refs = p->is_set ? 1 : 0;
    else if (right == RIGHT_SEND_ONCE) *refs = p->sonce_refs;
    else if (right == RIGHT_SEND) *refs = p->send_refs + (p->kobj ? 1 : 0);
    else if (right == 4) *refs = p->dead ? 1 : 0; /* MACH_PORT_RIGHT_DEAD_NAME */
    pthread_mutex_unlock(&ipc_lock);
    return r;
}

int ipc_port_deallocate(uint32_t name)
{
    pthread_mutex_lock(&ipc_lock);
    struct port *p = P(name);
    if (p && p->kobj == KOBJ_MEMENTRY) {
        if (p->send_refs) p->send_refs--;
        mem_entry_check_locked(p);
    } else if (p && !p->kobj) {
        if (p->sonce_refs && !p->send_refs) p->sonce_refs--;
        else if (p->send_refs) p->send_refs--;
        check_no_senders_locked(p);
        proxy_release_locked(p);
        if (p->dead && !p->receive && p->send_refs == 0 && p->sonce_refs == 0) destroy_port_locked(p);
    }
    pthread_mutex_unlock(&ipc_lock);
    pont_flush();
    return name && !p ? KERN_INVALID_NAME : KERN_SUCCESS;
}

int ipc_port_insert_right(uint32_t name, uint32_t poly, int disp)
{
    if (name != poly) return KERN_INVALID_VALUE; /* un seul espace : même nom */
    pthread_mutex_lock(&ipc_lock);
    int t = carry_right_locked(name, (uint8_t)disp, false);
    pthread_mutex_unlock(&ipc_lock);
    return t < 0 ? KERN_INVALID_NAME : KERN_SUCCESS;
}

/* insert (move = false) : ajoute le port à l'ensemble, sans le retirer des
 * autres. move : le retire de tous ses ensembles puis l'ajoute à `set`
 * (set == 0 : le retire seulement). */
static int member_op(uint32_t member, uint32_t set, bool move)
{
    pthread_mutex_lock(&ipc_lock);
    struct port *p = P(member), *s = set ? P(set) : NULL;
    int r = KERN_SUCCESS;
    if (!p || !p->receive) r = KERN_INVALID_RIGHT;
    else if (set && (!s || !s->is_set)) r = KERN_INVALID_RIGHT;
    else if (!move && in_set(p, set)) r = 0x11; /* KERN_ALREADY_IN_SET */
    else if (set && !in_set(p, set) && p->n_sets >= (int)(sizeof p->sets / sizeof p->sets[0])) r = KERN_NO_SPACE;
    else {
        if (move) {
            uint8_t n = p->n_sets;
            uint32_t old[MAX_SETS];
            memcpy(old, p->sets, sizeof old);
            p->n_sets = 0;
            for (int k = 0; k < n; k++) {
                struct port *o = P(old[k]);
                if (o && p->count && !set_has_messages(o->name)) efd_reset(o->efd);
            }
        }
        if (set && !in_set(p, set)) p->sets[p->n_sets++] = set;
        if (s && p->count) { efd_signal(s->efd); pthread_cond_broadcast(&s->cond); }
    }
    if (!r && p) LOG(2, "mach_port_%s_member(%#x, %#x) : %u message(s) en attente, %u ensemble(s)\n",
                     move ? "move" : "insert", member, set, p->count, p->n_sets);
    pthread_mutex_unlock(&ipc_lock);
    if (r) LOG(1, "mach_port_%s_member(%#x, %#x) : %s\n", move ? "move" : "insert", member, set,
               !p ? "nom inconnu" : !p->receive ? "pas de droit de réception" : r == 0x11 ? "déjà membre" : "pas un ensemble");
    return r;
}

int ipc_port_move_member(uint32_t member, uint32_t set) { return member_op(member, set, true); }
int ipc_port_insert_member(uint32_t member, uint32_t set) { return member_op(member, set, false); }

int ipc_port_extract_member(uint32_t member, uint32_t set)
{
    pthread_mutex_lock(&ipc_lock);
    struct port *p = P(member);
    int r = (!p || !remove_from_set(p, set)) ? KERN_NOT_IN_SET : KERN_SUCCESS;
    if (r == KERN_SUCCESS && p->count) {
        struct port *s = P(set);
        if (s && !set_has_messages(set)) efd_reset(s->efd);
    }
    pthread_mutex_unlock(&ipc_lock);
    return r;
}

/* MACH_PORT_TYPE_* */
uint32_t ipc_port_type(uint32_t name)
{
    pthread_mutex_lock(&ipc_lock);
    struct port *p = P(name);
    uint32_t t = 0;
    if (p) {
        if (p->is_set) t |= 0x80000;
        if (p->receive) t |= 0x20000;
        if (p->send_refs || p->kobj) t |= 0x10000;
        if (p->sonce_refs) t |= 0x40000;
        if (p->dead && !p->receive) t = 0x100000;
    }
    pthread_mutex_unlock(&ipc_lock);
    return t;
}

int ipc_port_context(uint32_t name, uint64_t *get, const uint64_t *set)
{
    pthread_mutex_lock(&ipc_lock);
    struct port *p = P(name);
    if (p) {
        if (get) *get = p->context;
        if (set) p->context = *set;
    }
    pthread_mutex_unlock(&ipc_lock);
    return p ? KERN_SUCCESS : KERN_INVALID_NAME;
}

/* MACH_PORT_RECEIVE_STATUS (mach_port_status_t, 10 mots) */
int ipc_port_status(uint32_t name, uint32_t out[10])
{
    pthread_mutex_lock(&ipc_lock);
    struct port *p = P(name);
    if (p) {
        memset(out, 0, 40);
        out[0] = p->n_sets ? p->sets[0] : 0; /* mps_pset */
        out[1] = p->seqno;      /* mps_seqno */
        out[2] = 0;             /* mps_mscount */
        out[3] = p->qlimit;     /* mps_qlimit */
        out[4] = p->count;      /* mps_msgcount */
        out[5] = p->sonce_refs; /* mps_sorights */
        out[6] = p->send_refs > 0; /* mps_srights */
    }
    pthread_mutex_unlock(&ipc_lock);
    return p ? KERN_SUCCESS : KERN_INVALID_NAME;
}
