/*
 * EventLink Mach (mach_eventlink_create / _signal / _wait_until /
 * _signal_wait_until), d'après la sémantique publique de
 * <mach/mach_eventlink_types.h> et mach_eventlink.defs.
 *
 * Une paire = deux extrémités. Signaler une extrémité incrémente le compteur
 * de l'AUTRE extrémité et réveille qui l'attend ; attendre sur une extrémité
 * avec la valeur c revient dès que son compteur dépasse c et rend le compteur.
 *
 * Les deux extrémités vivent souvent dans deux processus (coreaudiod et le
 * service de pilote) : l'état est un petit fichier de /dev/shm projeté par
 * chacun, et l'attente utilise des futex partagés (pas _PRIVATE).
 */
#include "common.h"
#include "ipc.h"
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <linux/futex.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

#define KERN_SUCCESS 0
#define KERN_INVALID_ARGUMENT 4
#define KERN_INVALID_NAME 15
#define KERN_TERMINATED 37
#define KERN_OPERATION_TIMED_OUT 49
#define MELSW_OPTION_NO_WAIT 1

struct shared { uint32_t count[2]; uint32_t dead; };
/* une case par nom de port (nom >> 8), comme sema.c */
#define MAX_EL 16384
static struct { uint32_t port; int end; struct shared *sh; char shm[48]; } links[MAX_EL];
static unsigned serial;

static struct shared *map_shm(const char *name, bool create)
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

static uint32_t new_end(struct shared *sh, const char *shm, int end)
{
    uint32_t p = ipc_kobject_new(KOBJ_EVENTLINK);
    if (!p) return 0;
    unsigned i = (p >> 8) % MAX_EL;
    links[i].sh = sh;
    links[i].end = end;
    snprintf(links[i].shm, sizeof links[i].shm, "%s", shm);
    __atomic_store_n(&links[i].port, p, __ATOMIC_SEQ_CST);
    return p;
}

static int find(uint32_t port)
{
    unsigned i = (port >> 8) % MAX_EL;
    return port && __atomic_load_n(&links[i].port, __ATOMIC_SEQ_CST) == port ? (int)i : -1;
}

/* mach_eventlink_create : les deux ports de la paire, 0 en cas d'échec */
bool eventlink_create(uint32_t out[2])
{
    char shm[48];
    snprintf(shm, sizeof shm, "openmac.evl.%d.%u", getpid(), __atomic_add_fetch(&serial, 1, __ATOMIC_SEQ_CST));
    struct shared *sh = map_shm(shm, true);
    if (!sh) return false;
    out[0] = new_end(sh, shm, 0);
    out[1] = new_end(sh, shm, 1);
    LOG(1, "eventlink : paire %#x / %#x (%s)\n", out[0], out[1], shm);
    return out[0] && out[1];
}

/* Pont : identité d'une extrémité (fichier, numéro) et reconstruction */
bool eventlink_export(uint32_t port, char shm[48], uint64_t *end)
{
    int i = find(port);
    if (i < 0) return false;
    memcpy(shm, links[i].shm, 48);
    *end = (uint64_t)links[i].end;
    return true;
}

/* port déjà créé par le pont (verrou IPC tenu) : on y attache l'extrémité */
bool eventlink_import(uint32_t port, const char shm[48], uint64_t end)
{
    char name[48];
    memcpy(name, shm, 48);
    name[47] = 0;
    if (strncmp(name, "openmac.evl.", 12) || strchr(name, '/')) return false;
    struct shared *sh = map_shm(name, false);
    if (!sh) return false;
    unsigned i = (port >> 8) % MAX_EL;
    links[i].sh = sh;
    links[i].end = (int)(end & 1);
    snprintf(links[i].shm, sizeof links[i].shm, "%s", name);
    __atomic_store_n(&links[i].port, port, __ATOMIC_SEQ_CST);
    LOG(1, "eventlink : extrémité %d reçue (%s) -> %#x\n", (int)(end & 1), name, port);
    return true;
}

int eventlink_destroy(uint32_t port)
{
    int i = find(port);
    if (i < 0) return KERN_INVALID_NAME;
    struct shared *sh = links[i].sh;
    __atomic_store_n(&sh->dead, 1, __ATOMIC_SEQ_CST);
    for (int e = 0; e < 2; e++) {
        __atomic_add_fetch(&sh->count[e], 0, __ATOMIC_SEQ_CST);
        syscall(SYS_futex, &sh->count[e], FUTEX_WAKE, INT_MAX, 0, 0, 0);
    }
    __atomic_store_n(&links[i].port, 0, __ATOMIC_SEQ_CST);
    char path[80]; /* plus de transfert possible : le fichier peut disparaître (projections gardées) */
    snprintf(path, sizeof path, "/dev/shm/%s", links[i].shm);
    unlink(path);
    ipc_kobject_free(port);
    return KERN_SUCCESS;
}

static uint64_t now_ns(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC_RAW, &t); /* horloge de mach_absolute_time ici */
    return (uint64_t)t.tv_sec * 1000000000ull + (uint64_t)t.tv_nsec;
}

/* valeur rendue : compteur sur 56 bits, code d'erreur dans l'octet du haut
 * (la bibliothèque rend les 56 bits bas comme compteur, observé à l'exécution) */
static uint64_t ret(uint64_t count, int kr) { return (count & 0xffffffffffffffull) | ((uint64_t)(kr & 0xff) << 56); }

static uint64_t signal_wait_(uint32_t port, bool do_signal, uint64_t signal_count, bool do_wait, uint64_t wait_count,
                            uint64_t option, uint64_t deadline)
{
    (void)signal_count;
    int i = find(port);
    if (i < 0) return ret(0, KERN_INVALID_NAME);
    struct shared *sh = links[i].sh;
    int me = links[i].end, other = 1 - me;
    if (__atomic_load_n(&sh->dead, __ATOMIC_SEQ_CST)) return ret(0, KERN_TERMINATED);
    if (do_signal) {
        __atomic_add_fetch(&sh->count[other], 1, __ATOMIC_SEQ_CST);
        syscall(SYS_futex, &sh->count[other], FUTEX_WAKE, INT_MAX, 0, 0, 0);
    }
    if (!do_wait) return ret(0, KERN_SUCCESS);
    for (;;) {
        uint32_t c = __atomic_load_n(&sh->count[me], __ATOMIC_SEQ_CST);
        if ((uint64_t)c > wait_count) return ret(c, KERN_SUCCESS);
        if (__atomic_load_n(&sh->dead, __ATOMIC_SEQ_CST)) return ret(c, KERN_TERMINATED);
        if (option & MELSW_OPTION_NO_WAIT) return ret(c, KERN_OPERATION_TIMED_OUT);
        struct timespec rel, *tp = NULL;
        if (deadline && deadline != UINT64_MAX) {
            uint64_t n = now_ns();
            if (n >= deadline) return ret(c, KERN_OPERATION_TIMED_OUT);
            uint64_t d = deadline - n;
            rel.tv_sec = (time_t)(d / 1000000000ull);
            rel.tv_nsec = (long)(d % 1000000000ull);
            tp = &rel;
        }
        syscall(SYS_futex, &sh->count[me], FUTEX_WAIT, c, tp, 0, 0);
        if (find(port) != i) return ret(c, KERN_TERMINATED);
    }
}

static uint64_t signal_wait(uint32_t port, bool do_signal, uint64_t signal_count, bool do_wait, uint64_t wait_count,
                            uint64_t option, uint64_t deadline)
{
    static int trace = -1;
    if (trace < 0) trace = getenv("OPENMAC_EVL_TRACE") != NULL;
    uint64_t t0 = trace ? now_ns() : 0;
    uint64_t r = signal_wait_(port, do_signal, signal_count, do_wait, wait_count, option, deadline);
    if (trace) {
        int i = find(port);
        LOG(0, "eventlink %#x%s%s attendu %lu option %lu échéance %+ld ms -> compteur %lu code %lu (%lu µs) [%u %u]\n", port,
            do_signal ? " signal" : "", do_wait ? " attente" : "", wait_count, option,
            deadline ? (long)((int64_t)(deadline - t0) / 1000000) : 0L, r & 0xffffffffffffffull, r >> 56, (now_ns() - t0) / 1000,
            i >= 0 ? links[i].sh->count[0] : 0, i >= 0 ? links[i].sh->count[1] : 0);
    }
    return r;
}

/* Pièges : signal(port, nombre), wait_until(port, attendu, option, horloge,
 * échéance), signal_wait_until(port, attendu, nombre, option, horloge, échéance) */
uint64_t eventlink_signal(uint32_t port, uint64_t n) { return signal_wait(port, true, n, false, 0, 0, 0); }
uint64_t eventlink_wait_until(uint32_t port, uint64_t count, uint64_t option, uint64_t clock, uint64_t deadline)
{
    (void)clock;
    return signal_wait(port, false, 0, true, count, option, deadline);
}
uint64_t eventlink_signal_wait_until(uint32_t port, uint64_t count, uint64_t n, uint64_t option, uint64_t clock,
                                     uint64_t deadline)
{
    (void)clock;
    return signal_wait(port, true, n, true, count, option, deadline);
}
