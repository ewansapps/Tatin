/*
 * Services du noyau XNU pour kern_synch.c (voir ksyn_shim.h), et entrée des
 * appels psynch (301-309, 312, 297-298).
 */
#define _GNU_SOURCE
#include "../common.h"
#include "ksyn_shim.h"
#include <linux/futex.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/syscall.h>
#include <unistd.h>

/* ---------------- threads ---------------- */

struct uthread {
    struct ksyn_waitq_element kwe; /* élément d'attente du thread (uu_kwe) */
    struct ksyn_thread *th;
    int rval;                      /* valeur de retour fixée par la continuation */
};

enum { W_IDLE, W_WAITING, W_AWAKENED, W_TIMED_OUT };

struct ksyn_thread {
    struct uthread uth;
    uint64_t tid;           /* identifiant (thread_selfid = tid Linux) */
    uint32_t port;          /* port Mach du thread */
    uint32_t state;         /* W_* ; futex d'attente */
    uint64_t deadline;      /* échéance de l'attente (ns, CLOCK_MONOTONIC), 0 : aucune */
    void *jb[5];            /* retour à l'entrée de l'appel (__builtin_setjmp) */
    int error;
    struct ksyn_thread *next;
};

static struct ksyn_thread *threads;
static pthread_mutex_t threads_lock = PTHREAD_MUTEX_INITIALIZER;
static __thread struct ksyn_thread *self;

static long futex(uint32_t *a, int op, uint32_t v, const struct timespec *ts)
{
    return syscall(SYS_futex, a, op | FUTEX_PRIVATE_FLAG, v, ts, NULL, 0);
}

static struct ksyn_thread *ksyn_self(void)
{
    if (!self) {
        self = calloc(1, sizeof *self);
        self->uth.th = self;
        self->tid = (uint64_t)syscall(SYS_gettid);
        self->port = t_thread_port;
        pthread_mutex_lock(&threads_lock);
        self->next = threads;
        threads = self;
        pthread_mutex_unlock(&threads_lock);
    }
    return self;
}

thread_t current_thread(void) { return ksyn_self(); }
struct uthread *current_uthread(void) { return &ksyn_self()->uth; }
proc_t current_proc(void) { return (proc_t)1; }
task_t current_task(void) { return (task_t)1; }
uint64_t thread_tid(thread_t t) { return t ? t->tid : 0; }
void thread_reference(thread_t t) { (void)t; } /* jamais libérés */
void thread_deallocate(thread_t t) { (void)t; }

static thread_t find_thread(bool by_port, uint64_t key)
{
    pthread_mutex_lock(&threads_lock);
    struct ksyn_thread *t = threads;
    while (t && (by_port ? t->port != key : t->tid != key)) t = t->next;
    pthread_mutex_unlock(&threads_lock);
    return t;
}

/* Seuls les threads ayant déjà fait un appel psynch sont connus : un thread
 * inconnu est traité comme absent (cvsignal ciblé : réveil ordinaire). */
thread_t port_name_to_thread(mach_port_name_t port) { return find_thread(true, port); }

/* ---------------- horloge (unités absolues = ns) ---------------- */

static uint64_t now_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * NSEC_PER_SEC + (uint64_t)ts.tv_nsec;
}

void nanoseconds_to_absolutetime(uint64_t ns, uint64_t *abstime) { *abstime = ns; }
void clock_absolutetime_interval_to_deadline(uint64_t abstime, uint64_t *deadline)
{
    uint64_t n = now_ns();
    *deadline = abstime > UINT64_MAX - n ? UINT64_MAX : n + abstime;
}
void microuptime(struct timeval *tv)
{
    uint64_t n = now_ns();
    tv->tv_sec = (time_t)(n / NSEC_PER_SEC);
    tv->tv_usec = (suseconds_t)(n % NSEC_PER_SEC / 1000);
}
uint64_t tvtoabstime(struct timeval *tv) { return (uint64_t)tv->tv_sec * NSEC_PER_SEC + (uint64_t)tv->tv_usec * 1000; }

/* ---------------- verrous ---------------- */

/* verrou futex à trois états (0 libre, 1 pris, 2 pris avec attente) */
static void lk(struct ksyn_lock *l)
{
    uint32_t c = 0;
    if (__atomic_compare_exchange_n(&l->word, &c, 1, false, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) return;
    if (c != 2) c = __atomic_exchange_n(&l->word, 2, __ATOMIC_ACQUIRE);
    while (c != 0) {
        futex(&l->word, FUTEX_WAIT, 2, NULL);
        c = __atomic_exchange_n(&l->word, 2, __ATOMIC_ACQUIRE);
    }
}
static void unlk(struct ksyn_lock *l)
{
    if (__atomic_exchange_n(&l->word, 0, __ATOMIC_RELEASE) == 2) futex(&l->word, FUTEX_WAKE, 1, NULL);
}

void lck_mtx_lock(lck_mtx_t *l) { lk(l); }
void lck_mtx_lock_spin(lck_mtx_t *l) { lk(l); }
void lck_mtx_unlock(lck_mtx_t *l) { unlk(l); }
void lck_spin_init(lck_spin_t *l, lck_grp_t *g, lck_attr_t *a) { (void)g; (void)a; l->word = 0; }
void lck_spin_destroy(lck_spin_t *l, lck_grp_t *g) { (void)l; (void)g; }
void lck_spin_lock(lck_spin_t *l) { lk(l); }
void lck_spin_unlock(lck_spin_t *l) { unlk(l); }

static lck_mtx_t list_lock; /* pthread_list_mlock (défini par kern_synch.c, fixé à l'initialisation) */
lck_grp_t *pthread_lck_grp;
lck_attr_t *pthread_lck_attr;

/* msleep/wakeup : une génération globale (les attentes sont rares : file
 * d'attente en cours de libération) */
static uint32_t sleep_gen;
int msleep(void *chan, lck_mtx_t *mtx, int pri, const char *wmesg, struct timespec *ts)
{
    (void)chan; (void)wmesg; (void)ts;
    uint32_t g = __atomic_load_n(&sleep_gen, __ATOMIC_ACQUIRE);
    unlk(mtx);
    futex(&sleep_gen, FUTEX_WAIT, g, NULL);
    if (!(pri & PDROP)) lk(mtx);
    return 0;
}
void wakeup(void *chan)
{
    (void)chan;
    __atomic_add_fetch(&sleep_gen, 1, __ATOMIC_RELEASE);
    futex(&sleep_gen, FUTEX_WAKE, 0x7fffffff, NULL);
}

/* ---------------- mémoire ---------------- */

struct ksyn_zone { size_t size; };
zone_t zinit(size_t size, size_t max, size_t alloc, const char *name)
{
    (void)max; (void)alloc; (void)name;
    struct ksyn_zone *z = malloc(sizeof *z);
    z->size = size;
    return z;
}
/* Les éléments ne sont jamais rendus au système : un thread peut encore lire
 * un élément trouvé dans une file (comme les zones du noyau). */
void *zalloc(zone_t z) { return calloc(1, z->size); }
void zfree(zone_t z, void *p) { (void)z; (void)p; }

void *hashinit(int elements, int type, unsigned long *hashmask)
{
    (void)type;
    unsigned long n = 1;
    while (n * 2 <= (unsigned long)elements) n *= 2;
    *hashmask = n - 1;
    return calloc(n, sizeof(void *)); /* LIST_HEAD : un pointeur */
}
void ksyn_free_hash(void *p) { free(p); }

/* ---------------- nettoyage différé (thread_call) ---------------- */

static pthread_mutex_t call_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t call_cv;
static uint64_t call_deadline;
static bool call_started;

static void *cleanup_thread(void *arg)
{
    (void)arg;
    pthread_mutex_lock(&call_lock);
    for (;;) {
        if (!call_deadline) { pthread_cond_wait(&call_cv, &call_lock); continue; }
        uint64_t d = call_deadline, n = now_ns();
        if (n < d) {
            struct timespec ts = {(time_t)(d / NSEC_PER_SEC), (long)(d % NSEC_PER_SEC)};
            pthread_cond_timedwait(&call_cv, &call_lock, &ts);
            continue;
        }
        call_deadline = 0;
        pthread_mutex_unlock(&call_lock);
        psynch_wq_cleanup(NULL, NULL);
        pthread_mutex_lock(&call_lock);
    }
    return NULL;
}

void thread_call_enter_delayed(thread_call_t call, uint64_t deadline)
{
    (void)call;
    pthread_mutex_lock(&call_lock);
    if (!call_started) {
        pthread_condattr_t a;
        pthread_condattr_init(&a);
        pthread_condattr_setclock(&a, CLOCK_MONOTONIC);
        pthread_cond_init(&call_cv, &a);
        pthread_t t;
        pthread_attr_t at;
        pthread_attr_init(&at);
        pthread_attr_setdetachstate(&at, PTHREAD_CREATE_DETACHED);
        pthread_create(&t, &at, cleanup_thread, NULL);
        call_started = true;
    }
    if (!call_deadline || deadline < call_deadline) call_deadline = deadline;
    pthread_cond_signal(&call_cv);
    pthread_mutex_unlock(&call_lock);
}

/* ---------------- attente et réveil ---------------- */

static wait_result_t sh_wait_prepare(uintptr_t kwq, struct turnstile **ts, thread_t owner, block_hint_t hint,
                                     uint64_t deadline)
{
    (void)kwq; (void)ts; (void)owner; (void)hint;
    struct ksyn_thread *t = ksyn_self();
    t->deadline = deadline;
    __atomic_store_n(&t->state, W_WAITING, __ATOMIC_RELEASE);
    return 0;
}

void thread_block_parameter(thread_continue_t cont, void *param)
{
    struct ksyn_thread *t = ksyn_self();
    for (;;) {
        uint32_t s = __atomic_load_n(&t->state, __ATOMIC_ACQUIRE);
        if (s != W_WAITING) break;
        if (t->deadline) {
            uint64_t n = now_ns();
            if (n >= t->deadline) {
                uint32_t w = W_WAITING;
                if (__atomic_compare_exchange_n(&t->state, &w, W_TIMED_OUT, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
                    break;
                continue;
            }
            uint64_t r = t->deadline - n;
            struct timespec ts = {(time_t)(r / NSEC_PER_SEC), (long)(r % NSEC_PER_SEC)};
            futex(&t->state, FUTEX_WAIT, W_WAITING, &ts);
        } else {
            futex(&t->state, FUTEX_WAIT, W_WAITING, NULL);
        }
    }
    wait_result_t res = __atomic_load_n(&t->state, __ATOMIC_ACQUIRE) == W_AWAKENED ? THREAD_AWAKENED : THREAD_TIMED_OUT;
    __atomic_store_n(&t->state, W_IDLE, __ATOMIC_RELEASE);
    cont(param, res);
    __builtin_unreachable();
}

static kern_return_t sh_wait_wakeup(void *kwq, struct ksyn_waitq_element *kwe, struct turnstile **ts)
{
    (void)kwq; (void)ts;
    struct ksyn_thread *t = kwe->kwe_thread;
    uint32_t w = W_WAITING;
    if (!t || !__atomic_compare_exchange_n(&t->state, &w, W_AWAKENED, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
        return KERN_NOT_WAITING;
    futex(&t->state, FUTEX_WAKE, 1, NULL);
    return KERN_SUCCESS;
}

/* ---------------- autres services ---------------- */

static struct ksyn_waitq_element *sh_get_uukwe(struct uthread *u) { return &u->kwe; }
static struct uthread *sh_get_bsdthread_info(thread_t t) { return t ? &t->uth : NULL; }
static void sh_set_returnval(struct uthread *u, int v) { u->rval = v; }
static void __attribute__((noreturn)) sh_syscall_return(int error)
{
    struct ksyn_thread *t = ksyn_self();
    t->error = error;
    __builtin_longjmp(t->jb, 1);
}
static void sh_nop(void) {}
static void sh_wait_complete(void *kwq, struct turnstile **ts) { (void)kwq; (void)ts; }
static void sh_thread_deallocate_safe(thread_t t) { (void)t; }
static thread_t sh_task_findtid(task_t task, uint64_t tid) { (void)task; return find_thread(false, tid); }
static void sh_update_owner(void *kwq, thread_t owner, struct turnstile **ts) { (void)kwq; (void)owner; (void)ts; }
static int sh_is_cancelled(struct uthread *u) { (void)u; return 0; }
/* Objets partagés entre processus : un seul processus ici, l'adresse suffit. */
static kern_return_t sh_page_info(vm_map_t m, user_addr_t a, int flavor, vm_page_info_t info,
                                  mach_msg_type_number_t *count)
{
    (void)m; (void)flavor; (void)count;
    vm_page_info_basic_data_t *b = (vm_page_info_basic_data_t *)info;
    memset(b, 0, sizeof *b);
    b->object_id = a & ~0xfffull;
    b->offset = a & 0xfff;
    return KERN_SUCCESS;
}
static vm_map_t sh_current_map(void) { return (vm_map_t)1; }
static void sh_update_complete(struct turnstile *ts) { (void)ts; }
static void *pthhash;
static void *sh_get_pthhash(proc_t p) { (void)p; return pthhash; }
static void sh_set_pthhash(proc_t p, void *h) { (void)p; pthhash = h; }
static void sh_testcancel(int pre) { (void)pre; }
static uint32_t sh_threadmax(void) { return 4096; }

static const ksyn_callbacks_t callbacks = {
    .uthread_get_uukwe = sh_get_uukwe,
    .get_bsdthread_info = sh_get_bsdthread_info,
    .unix_syscall_return = sh_syscall_return,
    .uthread_set_returnval = sh_set_returnval,
    .psynch_wait_cleanup = sh_nop,
    .psynch_wait_complete = sh_wait_complete,
    .thread_deallocate_safe = sh_thread_deallocate_safe,
    .task_findtid = sh_task_findtid,
    .psynch_wait_update_owner = sh_update_owner,
    .uthread_is_cancelled = sh_is_cancelled,
    .vm_map_page_info = sh_page_info,
    .current_map = sh_current_map,
    .psynch_wait_wakeup = sh_wait_wakeup,
    .psynch_wait_update_complete = sh_update_complete,
    .psynch_wait_prepare = (wait_result_t(*)(uintptr_t, struct turnstile **, thread_t, block_hint_t, uint64_t))
        sh_wait_prepare,
    .proc_get_pthhash = sh_get_pthhash,
    .proc_set_pthhash = sh_set_pthhash,
    .__pthread_testcancel = sh_testcancel,
    .get_task_threadmax = sh_threadmax,
};
const ksyn_callbacks_t *pthread_kern = &callbacks;

void ksyn_log(const char *fmt, ...)
{
    if (g_verbose < 1) return;
    va_list ap;
    va_start(ap, fmt);
    fprintf(stderr, "[openmac %x] psynch : ", t_thread_port);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
}

void ksyn_panic(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    fprintf(stderr, "[openmac] psynch : PANIQUE : ");
    vfprintf(stderr, fmt, ap);
    fprintf(stderr, "\n");
    va_end(ap);
    abort();
}

/* ---------------- entrée des appels ---------------- */

static pthread_once_t once = PTHREAD_ONCE_INIT;
static void init(void)
{
    pthread_list_mlock = &list_lock;
    psynch_thcall = (thread_call_t)1;
    psynch_zoneinit();
    pth_global_hashinit();
    _pth_proc_hashinit(current_proc());
}

void psynch_syscall(int num, struct sc *s)
{
    pthread_once(&once, init);
    struct ksyn_thread *t = ksyn_self();
    const uint64_t *a = s->a;
    proc_t p = current_proc();
    uint32_t rv = 0;
    int err;
    /* appels imbriqués (gestionnaire de signal pendant une attente) : le point
     * de retour du niveau précédent est conservé */
    void *saved[5];
    memcpy(saved, t->jb, sizeof saved);
    if (__builtin_setjmp(t->jb)) {
        /* fin d'une attente : continuation -> unix_syscall_return(erreur) */
        err = t->error;
        rv = (uint32_t)t->uth.rval;
    } else {
        switch (num) {
        case 301: err = _psynch_mutexwait(p, a[0], (uint32_t)a[1], (uint32_t)a[2], a[3], (uint32_t)a[4], &rv); break;
        case 302: err = _psynch_mutexdrop(p, a[0], (uint32_t)a[1], (uint32_t)a[2], a[3], (uint32_t)a[4], &rv); break;
        case 303: err = _psynch_cvbroad(p, a[0], a[1], a[2], (uint32_t)a[3], a[4], a[5], a[6], &rv); break;
        case 304:
            err = _psynch_cvsignal(p, a[0], a[1], (uint32_t)a[2], (int)a[3], a[4], a[5], a[6], (uint32_t)a[7], &rv);
            break;
        case 305:
            err = _psynch_cvwait(p, a[0], a[1], (uint32_t)a[2], a[3], a[4], (uint32_t)a[5], (int64_t)a[6], (uint32_t)a[7],
                                 &rv);
            break;
        case 306: err = _psynch_rw_rdlock(p, a[0], (uint32_t)a[1], (uint32_t)a[2], (uint32_t)a[3], (int)a[4], &rv); break;
        case 307: err = _psynch_rw_wrlock(p, a[0], (uint32_t)a[1], (uint32_t)a[2], (uint32_t)a[3], (int)a[4], &rv); break;
        case 308: err = _psynch_rw_unlock(p, a[0], (uint32_t)a[1], (uint32_t)a[2], (uint32_t)a[3], (int)a[4], &rv); break;
        case 297:
            err = _psynch_rw_longrdlock(p, a[0], (uint32_t)a[1], (uint32_t)a[2], (uint32_t)a[3], (int)a[4], &rv);
            break;
        case 298:
            err = _psynch_rw_yieldwrlock(p, a[0], (uint32_t)a[1], (uint32_t)a[2], (uint32_t)a[3], (int)a[4], &rv);
            break;
        case 312: {
            int r = 0;
            err = _psynch_cvclrprepost(p, a[0], (uint32_t)a[1], (uint32_t)a[2], (uint32_t)a[3], (uint32_t)a[4],
                                       (uint32_t)a[5], (uint32_t)a[6], &r);
            rv = (uint32_t)r;
            break;
        }
        default: err = 78; /* ENOSYS (309 : psynch_rw_unlock2) */
        }
    }
    memcpy(t->jb, saved, sizeof saved);
    if (err) s->err = err;
    else s->rv = rv;
}
