/*
 * Threads BSD (bsdthread_register / bsdthread_create / bsdthread_terminate).
 *
 * Chaque thread macOS est porté par un thread Linux créé via la glibc (pour
 * que notre propre code, exécuté dans le gestionnaire SIGSYS, dispose d'un
 * TLS glibc valide). Ce thread active son propre Syscall User Dispatch,
 * règle %gs sur la zone TSD du pthread Apple, puis saute au point d'entrée
 * enregistré par libpthread avec les registres que fournirait XNU :
 *   rdi = pthread, rsi = port du thread, rdx = fonction, rcx = argument,
 *   r8 = pile, r9 = drapeaux, rsp = pile.
 * Sources : pthread_kern (kern_support.c) du projet open source libpthread,
 * <pthread/workqueue_syscalls.h>.
 */
#include "common.h"
#include "ipc.h"
#include <asm/prctl.h>
#include <pthread.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <unistd.h>

__thread uint32_t t_thread_port = PORT_THREAD;

/* Données d'enregistrement de libpthread (struct _pthread_registration_data,
 * « packed ») : seules les valeurs utiles sont conservées. */
static uint64_t reg_threadstart;
uint64_t reg_wqthread;
uint32_t reg_tsd_offset, reg_pthread_size;
static uint32_t reg_mach_thread_self_offset;

void bsdthread_register(struct sc *s)
{
    reg_threadstart = s->a[0];
    reg_wqthread = s->a[1];
    reg_pthread_size = (uint32_t)s->a[2];
    const uint8_t *data = (const uint8_t *)s->a[3];
    size_t size = s->a[4];
    if (data && size >= 36) {
        memcpy(&reg_tsd_offset, data + 24, 4);
        memcpy(&reg_mach_thread_self_offset, data + 32, 4);
        uint64_t zero = 0;
        memcpy((uint8_t *)data + 16, &zero, 8); /* main_qos (copy-out) */
        if (size >= 48) {
            /* mutex_default_policy (copy-out) : _PTHREAD_REG_DEFAULT_USE_ULOCK.
             * Mutex et variables de condition passent alors par ulock_wait /
             * ulock_wake (futex) plutôt que par les appels psynch. */
            uint32_t policy = 0x100;
            memcpy((uint8_t *)data + 44, &policy, 4);
        }
    }
    LOG(1, "libpthread enregistré : start %#lx, TSD +%#x, port +%#x\n", reg_threadstart, reg_tsd_offset,
        reg_mach_thread_self_offset);
    /* Fonctionnalités annoncées (PTHREAD_FEATURE_*) : DISPATCHFUNC, FINEPRIO,
     * BSDTHREADCTL, SETSELF, QOS_MAINTENANCE, KEVENT, QOS_DEFAULT. Pas encore
     * de workloops. */
    s->rv = 0x01 | 0x02 | 0x04 | 0x08 | 0x10 | 0x40 | 0x80 | 0x40000000; /* dont KEVENT et WORKLOOP */
}

struct start_args {
    uint64_t pthread, func, arg, stack, flags;
    uint64_t port;  /* +40 */
    uint64_t entry; /* +48 : point d'entrée _thread_start de libpthread */
};

static __attribute__((noreturn)) void jump_thread(const struct start_args *a)
{
    block_apple();
    /* Un seul opérande, imposé dans r11 : aucun des registres écrits
     * ensuite ne peut contenir une entrée de l'asm. */
    register const struct start_args *r11 __asm__("r11") = a;
    __asm__ volatile("mov 0(%%r11), %%rdi\n\t"   /* pthread */
                     "mov 8(%%r11), %%rdx\n\t"   /* fonction */
                     "mov 16(%%r11), %%rcx\n\t"  /* argument */
                     "mov 24(%%r11), %%r8\n\t"   /* pile */
                     "mov 32(%%r11), %%r9\n\t"   /* drapeaux */
                     "mov 40(%%r11), %%rsi\n\t"  /* port */
                     "mov %%r8, %%rsp\n\t"
                     "mov 48(%%r11), %%r11\n\t"  /* point d'entrée */
                     "xor %%eax, %%eax\n\txor %%ebx, %%ebx\n\txor %%ebp, %%ebp\n\t"
                     "xor %%r10d, %%r10d\n\txor %%r12d, %%r12d\n\txor %%r13d, %%r13d\n\t"
                     "xor %%r14d, %%r14d\n\txor %%r15d, %%r15d\n\t"
                     "jmp *%%r11\n\t" ::"r"(r11) : "memory");
    __builtin_unreachable();
}

static void *host_thread(void *p)
{
    /* Copie sur notre pile : la structure allouée est libérée tout de suite. */
    static __thread struct start_args a;
    a = *(struct start_args *)p;
    free(p);
    t_thread_port = (uint32_t)a.port;
    /* Créé depuis le gestionnaire SIGSYS du parent, le thread hérite d'un
     * masque où SIGSYS est bloqué : le Syscall User Dispatch le tuerait. */
    sigset_t none;
    sigemptyset(&none);
    pthread_sigmask(SIG_SETMASK, &none, NULL);
    thread_altstack();
    syscall(SYS_arch_prctl, ARCH_SET_GS, a.pthread + reg_tsd_offset);
    signals_thread_init();
    sud_enable();
    jump_thread(&a);
}

/* bsdthread_create(func, func_arg, stack, pthread, flags) */
void bsdthread_create(struct sc *s)
{
    if (!reg_threadstart) { s->err = 22; return; }
    struct start_args *a = malloc(sizeof *a);
    a->func = s->a[0];
    a->arg = s->a[1];
    a->stack = s->a[2];
    a->pthread = s->a[3];
    /* PTHREAD_START_TSD_BASE_SET : le « noyau » a réglé la base TSD (%gs). */
    a->flags = s->a[4] | 0x10000000;
    a->port = ipc_kobject_new(KOBJ_THREAD);
    a->entry = reg_threadstart;
    /* Le port du thread est rangé dans l'emplacement TSD MACH_THREAD_SELF :
     * le décalage enregistré est relatif à la zone TSD du pthread. */
    if (reg_mach_thread_self_offset) {
        uint64_t port = a->port;
        memcpy((uint8_t *)a->pthread + reg_tsd_offset + reg_mach_thread_self_offset, &port, 8);
    }
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    pthread_attr_setstacksize(&attr, 1 << 18);
    pthread_t t;
    int r = pthread_create(&t, &attr, host_thread, a);
    pthread_attr_destroy(&attr);
    if (r) { free(a); s->err = 35; return; } /* EAGAIN */
    LOG(2, "thread créé : pthread %#lx, port %#lx\n", s->a[3], a->port);
    s->rv = (int64_t)s->a[3];
}

/* bsdthread_terminate(stackaddr, freesize, port, sem) : ne revient pas. */
void bsdthread_terminate(struct sc *s)
{
    if (s->a[0] && s->a[1]) munmap((void *)s->a[0], s->a[1]);
    if (s->a[3]) {
        struct sc sig = {.a = {s->a[3]}};
        sema_trap(33, &sig); /* semaphore_signal */
    }
    LOG(2, "fin du thread de port %#x\n", t_thread_port);
    /* Sortie brute du thread Linux : on est dans un gestionnaire de signal,
     * un pthread_exit() tenterait de dérouler la pile Apple. */
    syscall(SYS_exit, 0);
    __builtin_unreachable();
}
