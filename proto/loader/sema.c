/*
 * Sémaphores Mach (semaphore_create / semaphore_wait / semaphore_signal),
 * implémentés par des compteurs atomiques et des futex Linux.
 * Sémantique : <mach/semaphore.h> et task.defs (documentation publique).
 */
#include "common.h"
#include "ipc.h"
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <linux/futex.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

#define KERN_SUCCESS 0
#define KERN_INVALID_ARGUMENT 4
#define KERN_OPERATION_TIMED_OUT 49
#define KERN_ABORTED 14

#define KERN_TERMINATED 37

/* Une case par nom de port (nom >> 8, comme ipc.c) : recherche immédiate,
 * pas de limite propre, pas de course entre créations. `port` change à la
 * destruction : un thread en attente s'en aperçoit à son réveil.
 *
 * Un sémaphore envoyé à un autre processus (WebKit synchronise ainsi la page
 * et le processus graphique) déménage dans un petit fichier de /dev/shm que
 * chacun projette : `sh` remplace alors `value`. L'ancienne valeur devient
 * PARTI, ce qui fait échouer toute attente sur le point de commencer dessus. */
#define MAX_SEMA 65536
#define PARTI (-1000000)
struct partage { int32_t value; uint32_t dead; };
static struct sema { uint32_t port; int32_t value; struct partage *sh; char shm[48]; } semas[MAX_SEMA];
static unsigned serial;

uint32_t sema_create(int32_t value)
{
    uint32_t p = ipc_kobject_new(KOBJ_SEMA);
    if (!p) return 0;
    struct sema *x = &semas[(p >> 8) % MAX_SEMA];
    __atomic_store_n(&x->sh, NULL, __ATOMIC_SEQ_CST);
    x->shm[0] = 0;
    __atomic_store_n(&x->value, value, __ATOMIC_SEQ_CST);
    __atomic_store_n(&x->port, p, __ATOMIC_SEQ_CST);
    return p;
}

static struct sema *find(uint32_t port)
{
    struct sema *x = &semas[(port >> 8) % MAX_SEMA];
    return port && __atomic_load_n(&x->port, __ATOMIC_SEQ_CST) == port ? x : NULL;
}

static void wake(int32_t *v, int n, bool shared)
{
    syscall(SYS_futex, v, shared ? FUTEX_WAKE : FUTEX_WAKE_PRIVATE, n, 0, 0, 0);
}

static struct partage *projette(const char *name, bool create)
{
    char path[80];
    snprintf(path, sizeof path, "/dev/shm/%s", name);
    int fd = open(path, O_RDWR | (create ? O_CREAT | O_EXCL : 0) | O_CLOEXEC, 0600);
    if (fd < 0) return NULL;
    if (create && ftruncate(fd, 4096)) { close(fd); return NULL; }
    void *p = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    close(fd);
    return p == MAP_FAILED ? NULL : p;
}

/* signaux arrivés sur l'ancienne valeur pendant le déménagement */
static void reporte(struct sema *x, struct partage *sh)
{
    int32_t n = __atomic_exchange_n(&x->value, PARTI, __ATOMIC_SEQ_CST);
    if (n < 0) n -= PARTI;
    if (n > 0) {
        __atomic_add_fetch(&sh->value, n, __ATOMIC_SEQ_CST);
        wake(&sh->value, INT_MAX, true);
    }
}

/* Pont (verrou IPC tenu) : départ vers un autre processus, puis arrivée */
bool sema_export(uint32_t port, char shm[48])
{
    struct sema *x = find(port);
    if (!x) return false;
    if (!x->sh) {
        snprintf(x->shm, sizeof x->shm, "openmac.sem.%d.%u", getpid(), __atomic_add_fetch(&serial, 1, __ATOMIC_SEQ_CST));
        struct partage *sh = projette(x->shm, true);
        if (!sh) return false;
        __atomic_store_n(&x->sh, sh, __ATOMIC_SEQ_CST);
        reporte(x, sh);
        wake(&x->value, INT_MAX, false);
    }
    memcpy(shm, x->shm, 48);
    return true;
}

bool sema_import(uint32_t port, const char shm[48])
{
    char name[48];
    memcpy(name, shm, 48);
    name[47] = 0;
    if (strncmp(name, "openmac.sem.", 12) || strchr(name, '/')) return false;
    struct partage *sh = projette(name, false);
    if (!sh) return false;
    struct sema *x = &semas[(port >> 8) % MAX_SEMA];
    memcpy(x->shm, name, 48);
    __atomic_store_n(&x->value, PARTI, __ATOMIC_SEQ_CST);
    __atomic_store_n(&x->sh, sh, __ATOMIC_SEQ_CST);
    __atomic_store_n(&x->port, port, __ATOMIC_SEQ_CST);
    return true;
}

/* semaphore_destroy : les threads en attente reçoivent KERN_TERMINATED
 * (la projection partagée reste : un thread peut encore la lire) */
int sema_destroy(uint32_t port)
{
    struct sema *x = find(port);
    if (!x) return KERN_INVALID_ARGUMENT;
    struct partage *sh = __atomic_load_n(&x->sh, __ATOMIC_SEQ_CST);
    __atomic_store_n(&x->port, 0, __ATOMIC_SEQ_CST);
    __atomic_add_fetch(&x->value, 1, __ATOMIC_SEQ_CST); /* fait échouer les futex sur le point d'attendre */
    wake(&x->value, INT_MAX, false);
    if (sh) {
        char path[80];
        __atomic_store_n(&sh->dead, 1, __ATOMIC_SEQ_CST);
        __atomic_add_fetch(&sh->value, 1, __ATOMIC_SEQ_CST);
        wake(&sh->value, INT_MAX, true);
        snprintf(path, sizeof path, "/dev/shm/%s", x->shm);
        unlink(path);
    }
    ipc_kobject_free(port);
    return KERN_SUCCESS;
}

static int64_t sema_signal(uint32_t port, bool all)
{
    struct sema *x = find(port);
    if (!x) return KERN_INVALID_ARGUMENT;
    struct partage *sh = __atomic_load_n(&x->sh, __ATOMIC_SEQ_CST);
    if (sh) {
        if (__atomic_load_n(&sh->dead, __ATOMIC_SEQ_CST)) return KERN_TERMINATED;
        __atomic_add_fetch(&sh->value, 1, __ATOMIC_SEQ_CST);
        wake(&sh->value, all ? INT_MAX : 1, true);
        return KERN_SUCCESS;
    }
    __atomic_add_fetch(&x->value, 1, __ATOMIC_SEQ_CST);
    if ((sh = __atomic_load_n(&x->sh, __ATOMIC_SEQ_CST))) reporte(x, sh);
    else wake(&x->value, all ? INT_MAX : 1, false);
    return KERN_SUCCESS;
}

/* Attend que la valeur soit positive puis la décrémente. timeout_ns < 0 : infini. */
static int64_t sema_wait(uint32_t port, int64_t timeout_ns)
{
    struct sema *x = find(port);
    if (!x) return KERN_INVALID_ARGUMENT;
    struct timespec deadline;
    clock_gettime(CLOCK_MONOTONIC, &deadline);
    if (timeout_ns >= 0) {
        deadline.tv_sec += timeout_ns / 1000000000;
        deadline.tv_nsec += timeout_ns % 1000000000;
        if (deadline.tv_nsec >= 1000000000) { deadline.tv_sec++; deadline.tv_nsec -= 1000000000; }
    }
    for (;;) {
        struct partage *sh = __atomic_load_n(&x->sh, __ATOMIC_SEQ_CST);
        int32_t *v = sh ? &sh->value : &x->value;
        int32_t cur = __atomic_load_n(v, __ATOMIC_SEQ_CST);
        if (find(port) != x || (sh && __atomic_load_n(&sh->dead, __ATOMIC_SEQ_CST))) return KERN_TERMINATED;
        if (cur > 0 && __atomic_compare_exchange_n(v, &cur, cur - 1, false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST))
            return KERN_SUCCESS;
        if (cur > 0 || (!sh && cur < 0)) continue;
        if (timeout_ns == 0) return KERN_OPERATION_TIMED_OUT;
        long r = syscall(SYS_futex, v, sh ? FUTEX_WAIT_BITSET : FUTEX_WAIT_BITSET_PRIVATE, cur,
                         timeout_ns > 0 ? &deadline : NULL, 0, FUTEX_BITSET_MATCH_ANY);
        if (r == -1 && errno == ETIMEDOUT) return KERN_OPERATION_TIMED_OUT;
        if (r == -1 && errno == EINTR) return KERN_ABORTED;
    }
}

int64_t sema_trap(int num, struct sc *s)
{
    switch (num) {
    case 33: return sema_signal((uint32_t)s->a[0], false);
    case 34: return sema_signal((uint32_t)s->a[0], true);
    case 36: return sema_wait((uint32_t)s->a[0], -1);
    case 37: /* wait_signal(wait, signal) */
        sema_signal((uint32_t)s->a[1], false);
        return sema_wait((uint32_t)s->a[0], -1);
    case 38: /* timedwait(sema, sec, nsec) */
        return sema_wait((uint32_t)s->a[0], (int64_t)(uint32_t)s->a[1] * 1000000000 + (uint32_t)s->a[2]);
    default:
        return KERN_INVALID_ARGUMENT;
    }
}

/* __semwait_signal(cond_sem, mutex_sem, timeout, relative, tv_sec, tv_nsec) :
 * signale mutex_sem, puis attend cond_sem (ou dort simplement si cond_sem est
 * nul, cas de nanosleep). Renvoie un errno Darwin : ETIMEDOUT à l'échéance. */
int semwait_signal(struct sc *s)
{
    uint32_t cond = (uint32_t)s->a[0], mutex = (uint32_t)s->a[1];
    int has_timeout = (int)s->a[2], relative = (int)s->a[3];
    int64_t ns = (int64_t)s->a[4] * 1000000000 + (int32_t)s->a[5];
    if (has_timeout && !relative) {
        struct timespec now;
        clock_gettime(CLOCK_REALTIME, &now);
        ns -= (int64_t)now.tv_sec * 1000000000 + now.tv_nsec;
        if (ns < 0) ns = 0;
    }
    if (mutex) sema_signal(mutex, false);
    if (!cond) {
        if (!has_timeout) return 22; /* EINVAL : attente infinie sans sémaphore */
        struct timespec t = {(time_t)(ns / 1000000000), (long)(ns % 1000000000)};
        while (nanosleep(&t, &t) == -1 && errno == EINTR) {}
        return 60; /* ETIMEDOUT */
    }
    int64_t kr = sema_wait(cond, has_timeout ? ns : -1);
    return kr == KERN_SUCCESS ? 0 : kr == KERN_OPERATION_TIMED_OUT ? 60 : kr == KERN_ABORTED ? 4 : 22;
}
