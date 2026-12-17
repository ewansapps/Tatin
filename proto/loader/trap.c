/*
 * Interception des appels système XNU.
 *
 * Linux (≥ 5.11) fournit le « Syscall User Dispatch » : quand il est actif,
 * toute instruction `syscall` exécutée hors d'une zone autorisée déclenche
 * un SIGSYS au lieu d'être traitée par le noyau. La zone autorisée est le
 * code du chargeur lui-même (binaire statique). Le code Apple, partout
 * ailleurs, est donc intercepté et ses appels sont émulés ici.
 *
 * Convention XNU x86_64 : rax = (classe << 24) | numéro, arguments dans
 * rdi, rsi, rdx, r10, r8, r9 puis sur la pile. Pour la classe BSD, une
 * erreur est signalée par CF=1 et rax = errno.
 */
#include "common.h"
#include "gen/xnu_names.h"
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/mman.h>
#include <sys/uio.h>
#include <ucontext.h>
#include <pthread.h>
#include <unistd.h>

#ifndef PR_SET_SYSCALL_USER_DISPATCH
#define PR_SET_SYSCALL_USER_DISPATCH 59
#define PR_SYS_DISPATCH_ON 1
#define SYSCALL_DISPATCH_FILTER_ALLOW 0
#define SYSCALL_DISPATCH_FILTER_BLOCK 1
#endif

__thread volatile char g_sud_selector = SYSCALL_DISPATCH_FILTER_ALLOW;
extern char __executable_start[], etext[];

void allow_host(void) { g_sud_selector = SYSCALL_DISPATCH_FILTER_ALLOW; }
void block_apple(void) { g_sud_selector = SYSCALL_DISPATCH_FILTER_BLOCK; }

static const char *sc_name(int cls, int num)
{
    if (cls == 2 && num < BSD_NAMES_COUNT && bsd_names[num]) return bsd_names[num];
    if (cls == 1 && num < MACH_NAMES_COUNT && mach_names[num]) return mach_names[num];
    if (cls == 3 && num == 3) return "thread_fast_set_cthread_self";
    return "?";
}

/* Contexte Apple de l'appel système en cours (pour les traces de diagnostic). */
static __thread const greg_t *t_regs;

static bool peek(uint64_t addr, uint64_t *out);

/* Pile d'appels Apple de l'appel système en cours (diagnostic, niveau 2). */
void log_apple_backtrace(const char *why)
{
    bool toujours = getenv("OPENMAC_PILE_SURF") || !strcmp(why, "abort");
    if ((g_verbose < 2 && !toujours) || !t_regs) return;
    char buf[1024];
    int n = snprintf(buf, sizeof buf, "%s : pile Apple %#llx", why, (unsigned long long)t_regs[REG_RIP]);
    uint64_t fp = (uint64_t)t_regs[REG_RBP], ret;
    for (int i = 0; i < 24 && fp && n < (int)sizeof buf - 24; i++) {
        if (!peek(fp + 8, &ret) || !ret) break;
        n += snprintf(buf + n, sizeof buf - (size_t)n, " %#lx", ret);
        if (!peek(fp, &fp)) break;
    }
    LOG(toujours ? 1 : 2, "%s\n", buf);
}

static void on_sigsys(int sig, siginfo_t *si, void *ucv)
{
    (void)sig; (void)si;
    allow_host();
    ucontext_t *uc = ucv;
    greg_t *r = uc->uc_mcontext.gregs;
    t_regs = r;
    uint64_t nr = (uint64_t)r[REG_RAX];
    int cls = (int)(nr >> 24) & 0xff, num = (int)(nr & 0xffffff);
    struct sc s = {0};
    s.a[0] = r[REG_RDI]; s.a[1] = r[REG_RSI]; s.a[2] = r[REG_RDX];
    s.a[3] = r[REG_R10]; s.a[4] = r[REG_R8]; s.a[5] = r[REG_R9];
    /* Arguments 7 et 8 : sur la pile, après l'adresse de retour du stub. */
    const uint64_t *sp = (const uint64_t *)r[REG_RSP];
    s.a[6] = sp[1]; s.a[7] = sp[2];

    switch (cls) {
    case 2: /* BSD */
        if (num == 184) { signal_return(ucv); block_apple(); return; }
        if (num == 48 || num == 329) { proc_sigmask(&s, ucv); r[REG_RAX] = 0; r[REG_EFL] &= ~1ll; break; }
        bsd_syscall(num, &s);
        LOG(2, "bsd %3d %-24s (%#lx, %#lx, %#lx, %#lx) = %#lx err=%d\n", num, sc_name(2, num),
            s.a[0], s.a[1], s.a[2], s.a[3], s.rv, s.err);
        if (s.err) {
            r[REG_RAX] = s.err;
            r[REG_EFL] |= 1;
        } else {
            r[REG_RAX] = s.rv;
            if (s.set_rdx) r[REG_RDX] = s.rv2;
            r[REG_EFL] &= ~1ll;
        }
        break;
    case 1: /* Mach */
        r[REG_RAX] = mach_trap(num, &s);
        LOG(2, "mach %2d %-28s (%#lx, %#lx, %#lx) = %#llx\n", num, sc_name(1, num), s.a[0], s.a[1],
            s.a[2], (unsigned long long)r[REG_RAX]);
        break;
    case 3: /* dépendant de la machine */
        r[REG_RAX] = mdep_call(num, &s);
        LOG(2, "mdep %d %s(%#lx)\n", num, sc_name(3, num), s.a[0]);
        break;
    default:
        LOG(0, "classe d'appel système inconnue %#lx à rip=%#llx\n", nr,
            (unsigned long long)r[REG_RIP]);
        r[REG_RAX] = 78; /* ENOSYS */
        r[REG_EFL] |= 1;
    }
    signals_flush(ucv, nr, cls == 2 ? s.err : 0);
    block_apple();
}

/* Lecture mémoire sans risque de plantage (pour la trace de pile). */
static bool peek(uint64_t addr, uint64_t *out)
{
    struct iovec l = {out, 8}, rm = {(void *)addr, 8};
    return process_vm_readv(gettid(), &l, 1, &rm, 1, 0) == 8;
}

/* Cherche les annotations CrashReporter (struct crashreporter_annotations_t,
 * version 5 : version, message, signature, backtrace, message2...) déposées
 * dans les données du cache par une bibliothèque qui s'arrête volontairement. */
extern uint64_t g_rw_regions[64][2];
extern int g_n_rw_regions;
static bool printable(uint64_t p)
{
    char b[8];
    struct iovec l = {b, 8}, r = {(void *)p, 8};
    if (process_vm_readv(gettid(), &l, 1, &r, 1, 0) != 8) return false;
    for (int i = 0; i < 4; i++) if ((b[i] < 0x20 || b[i] > 0x7e) && b[i] != '\n') return false;
    return true;
}
/* Remonte de `pc` jusqu'à l'en-tête Mach-O de l'image qui le contient, puis
 * lit sa section __DATA*,__crash_info (annotations CrashReporter :
 * version, message, signature, backtrace, message2...). */
static void dump_crash_info(uint64_t pc)
{
    uint64_t page = pc & ~0xfffull, v;
    for (int i = 0; i < 0x4000; i++, page -= 0x1000) {
        if (!peek(page, &v)) return;
        if ((uint32_t)v != 0xfeedfacfu) continue;
        const uint32_t *mh = (const uint32_t *)page;
        uint32_t ncmds = mh[4];
        const uint8_t *lc = (const uint8_t *)page + 32;
        for (uint32_t c = 0; c < ncmds; c++, lc += ((const uint32_t *)lc)[1]) {
            if (((const uint32_t *)lc)[0] != 0x19) continue; /* LC_SEGMENT_64 */
            uint32_t nsects = ((const uint32_t *)lc)[16];
            const uint8_t *sect = lc + 72;
            for (uint32_t k = 0; k < nsects; k++, sect += 80) {
                if (strncmp((const char *)sect, "__crash_info", 16) != 0) continue;
                const uint64_t *ann = (const uint64_t *)*(const uint64_t *)(sect + 32);
                const char *m1 = (const char *)ann[1], *m2 = (const char *)ann[4];
                if (m1 && printable((uint64_t)m1)) fprintf(stderr, "  message de plantage : %s\n", m1);
                if (m2 && printable((uint64_t)m2)) fprintf(stderr, "  message de plantage (2) : %s\n", m2);
                return;
            }
        }
        return;
    }
}

static void on_fault(int sig, siginfo_t *si, void *ucv)
{
    allow_host();
    ucontext_t *uc = ucv;
    greg_t *r = uc->uc_mcontext.gregs;
    fprintf(stderr, "\n[openmac] *** %s à l'adresse %p (rip=%#llx rsp=%#llx)\n", strsignal(sig),
            si->si_addr, (unsigned long long)r[REG_RIP], (unsigned long long)r[REG_RSP]);
    fprintf(stderr, "  rax=%#llx rbx=%#llx rcx=%#llx rdx=%#llx\n  rdi=%#llx rsi=%#llx rbp=%#llx\n",
            (unsigned long long)r[REG_RAX], (unsigned long long)r[REG_RBX],
            (unsigned long long)r[REG_RCX], (unsigned long long)r[REG_RDX],
            (unsigned long long)r[REG_RDI], (unsigned long long)r[REG_RSI],
            (unsigned long long)r[REG_RBP]);
    if ((uint64_t)r[REG_RIP] < 0x10000000) { /* faute dans le chargeur : adresses de son code trouvées sur la pile */
        fprintf(stderr, "  chargeur :");
        uint64_t v;
        for (int k = 0, n = 0; k < 6000 && n < 24; k++) {
            if (!peek((uint64_t)r[REG_RSP] + 8 * (uint64_t)k, &v)) break;
            if (v > 0x401000 && v < 0x4c0000) { fprintf(stderr, " %#lx", v); n++; }
        }
        fprintf(stderr, "\n");
    }
    fprintf(stderr, "  pile d'appels (via rbp) :\n    %#llx\n", (unsigned long long)r[REG_RIP]);
    uint64_t fp = r[REG_RBP], ret;
    for (int i = 0; i < 32 && fp; i++) {
        if (!peek(fp + 8, &ret) || !ret) break;
        fprintf(stderr, "    %#lx\n", ret);
        if (!peek(fp, &fp)) break;
    }
    if (sig == SIGILL || sig == SIGTRAP) dump_crash_info((uint64_t)r[REG_RIP]);
    _exit(128 + sig);
}

void trap_fault(int sig, siginfo_t *si, void *ucv) { on_fault(sig, si, ucv); }

/* Pile de signal propre au thread : le gestionnaire SIGSYS ne s'exécute
 * jamais sur la pile du code Apple. */
void thread_altstack(void)
{
    size_t size = 1 << 18;
    void *p = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    stack_t ss = {.ss_sp = p, .ss_size = size};
    sigaltstack(&ss, NULL);
}

void trap_install(void)
{
    thread_altstack();

    struct sigaction sa = {0};
    sa.sa_sigaction = on_sigsys;
    sa.sa_flags = SA_SIGINFO | SA_ONSTACK;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGSYS, &sa, NULL);

    sa.sa_sigaction = on_fault;
    sa.sa_flags = SA_SIGINFO | SA_ONSTACK | SA_RESETHAND;
    sigaction(SIGSEGV, &sa, NULL);
    sigaction(SIGBUS, &sa, NULL);
    sigaction(SIGILL, &sa, NULL);
    sigaction(SIGFPE, &sa, NULL);
    sigaction(SIGTRAP, &sa, NULL);
}

void sud_enable(void)
{
    uintptr_t start = (uintptr_t)__executable_start, len = (uintptr_t)etext - start;
    if (prctl(PR_SET_SYSCALL_USER_DISPATCH, PR_SYS_DISPATCH_ON, start, len, &g_sud_selector))
        DIE("Syscall User Dispatch indisponible (noyau Linux ≥ 5.11 requis)\n");
}

/* Appelle une fonction Apple fn(a0, a1) depuis le gestionnaire SIGSYS du thread
 * courant (même TSD) : les appels système qu'elle fait sont de nouveau
 * interceptés (SIGSYS imbriqué, sur la même pile de signal). */
uint64_t call_apple(uint64_t fn, uint64_t a0, uint64_t a1)
{
    sigset_t s, old;
    sigemptyset(&s);
    sigaddset(&s, SIGSYS);
    pthread_sigmask(SIG_UNBLOCK, &s, &old);
    const greg_t *saved = t_regs;
    block_apple();
    uint64_t r = ((uint64_t (*)(uint64_t, uint64_t))fn)(a0, a1);
    allow_host();
    t_regs = saved;
    pthread_sigmask(SIG_SETMASK, &old, NULL);
    return r;
}
