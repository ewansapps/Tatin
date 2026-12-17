/*
 * Processus Unix : fork, execve, posix_spawn, wait4, signaux, terminaux.
 *
 * execve relance le chargeur lui-même (binaire statique, descripteur gardé
 * ouvert depuis avant le chroot) avec l'option -K : il est déjà dans la racine
 * macOS, il charge seulement le nouveau programme. Les variables macOS
 * voyagent dans l'environnement Linux, préfixées « M: ».
 *
 * Signaux : le masque Linux du thread est l'image du masque macOS. Un signal
 * reçu pendant du code Apple est remis aussitôt (cadre XNU sur la pile Apple,
 * puis _sigtramp de libsystem) ; pendant notre code, à la fin de l'appel
 * système en cours. Formats : xnu (bsd/dev/i386/unix_signal.c, spawn_internal.h,
 * ttycom.h, termios.h).
 */
#include "common.h"
#include "ipc.h"
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <linux/close_range.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <termios.h>
#include <ucontext.h>
#include <unistd.h>

#define A(i) (s->a[i])
#define SELF_FD 3010
extern char **environ;
extern char __executable_start[], etext[];
bool g_enfant; /* processus né d'un fork ou d'un exec macOS : vraie session Unix */

/* ---- numéros de signaux ---- */

static const uint8_t d2l[32] = {0, 1, 2, 3, 4, 5, 6, 0, 8, 9, 7, 11, 31, 13, 14, 15, 23, 19, 20, 18, 17, 21, 22, 29, 24, 25, 26, 27, 28, 0, 10, 12};
static int l2d(int l)
{
    for (int i = 1; i < 32; i++) if (d2l[i] == l) return i;
    return 0;
}
/* signaux gardés par le chargeur : jamais bloqués ni détournés */
static bool reserved(int l) { return !l || l == SIGSYS || l == SIGSEGV || l == SIGBUS || l == SIGILL || l == SIGFPE || l == SIGTRAP || l == SIGKILL || l == SIGSTOP; }
static void mask_to_linux(uint32_t d, sigset_t *l)
{
    sigemptyset(l);
    for (int i = 1; i < 32; i++) if ((d & (1u << (i - 1))) && !reserved(d2l[i])) sigaddset(l, d2l[i]);
}
static uint32_t mask_to_darwin(const sigset_t *l)
{
    uint32_t d = 0;
    for (int i = 1; i < 32; i++) if (d2l[i] && !reserved(d2l[i]) && sigismember(l, d2l[i]) == 1) d |= 1u << (i - 1);
    return d;
}

/* ---- signaux ---- */

static struct { uint64_t handler, tramp; uint32_t mask, flags; } acts[32];
static __thread bool t_apple;             /* thread macOS ordinaire (créé par libpthread ou principal) */
static __thread uint32_t t_pend;
static __thread siginfo_t t_info[32];
static __thread bool t_norestart;

void signals_thread_init(void) { t_apple = true; }

struct dsiginfo { int32_t signo, err, code, pid; uint32_t uid; int32_t status; uint64_t addr, value, band, pad[7]; };
struct ductx { int32_t onstack; uint32_t mask; uint64_t ss_sp, ss_size; uint32_t ss_flags, p; uint64_t link, mcsize, mc; };
struct dmctx { uint16_t trapno, cpu; uint32_t err; uint64_t vaddr; uint64_t r[21]; uint8_t fp[524]; };
static const int regs_order[18] = {REG_RAX, REG_RBX, REG_RCX, REG_RDX, REG_RDI, REG_RSI, REG_RBP, REG_RSP, REG_R8, REG_R9,
                                   REG_R10, REG_R11, REG_R12, REG_R13, REG_R14, REG_R15, REG_RIP, REG_EFL};

static size_t fp_size(const ucontext_t *uc)
{
    const uint32_t *sw = (const uint32_t *)((const uint8_t *)uc->uc_mcontext.fpregs + 464); /* _fpx_sw_bytes */
    return sw[0] == 0x46505853u ? sw[1] : 512; /* magic1, extended_size */
}

static void deliver(ucontext_t *uc, int d)
{
    greg_t *r = uc->uc_mcontext.gregs;
    if (acts[d].handler < 2) return;
    size_t fs = fp_size(uc);
    uint64_t sp = ((uint64_t)r[REG_RSP] - 128 - fs - 64) & ~63ull;
    uint8_t *fpsave = (uint8_t *)sp;
    memcpy(fpsave, uc->uc_mcontext.fpregs, fs);
    struct dmctx *mc = (void *)(sp = (sp - sizeof *mc) & ~15ull);
    memset(mc, 0, sizeof *mc);
    for (int i = 0; i < 18; i++) mc->r[i] = (uint64_t)r[regs_order[i]];
    mc->r[18] = 0x2b; /* cs */
    struct ductx *u = (void *)(sp = (sp - sizeof *u - 8) & ~15ull);
    *u = (struct ductx){.mask = mask_to_darwin(&uc->uc_sigmask), .mcsize = sizeof *mc, .mc = (uint64_t)mc,
                        .link = (uint64_t)fpsave};
    struct dsiginfo *si = (void *)(sp = (sp - sizeof *si) & ~15ull);
    const siginfo_t *li = &t_info[d];
    *si = (struct dsiginfo){.signo = d, .code = li->si_code == SI_USER ? 0x10001 : li->si_code, .pid = li->si_pid, .uid = li->si_uid};
    if (d == 20) si->status = li->si_status;
    sigset_t m;
    mask_to_linux(acts[d].mask | ((acts[d].flags & 0x10) ? 0 : 1u << (d - 1)), &m);
    for (int i = 1; i < 32; i++) if (sigismember(&m, i) == 1) sigaddset(&uc->uc_sigmask, i);
    r[REG_RDI] = (greg_t)acts[d].handler;
    r[REG_RSI] = (acts[d].flags & 0x40) ? 30 : 1; /* UC_FLAVOR, UC_TRAD */
    r[REG_RDX] = d;
    r[REG_RCX] = (greg_t)si;
    r[REG_R8] = (greg_t)u;
    r[REG_R9] = 0;
    r[REG_RSP] = (greg_t)(sp - 8);
    r[REG_RIP] = (greg_t)acts[d].tramp;
    r[REG_EFL] &= ~0x400ll;
    if (acts[d].flags & 4) acts[d].handler = 0; /* SA_RESETHAND */
}

/* sigreturn(uctx, style, jeton) */
void signal_return(void *ucv)
{
    ucontext_t *uc = ucv;
    greg_t *r = uc->uc_mcontext.gregs;
    const struct ductx *u = (const void *)r[REG_RDI];
    if (!u) { r[REG_RAX] = 0; r[REG_EFL] &= ~1ll; return; } /* longjmp : réglage de la pile de signal seulement */
    const struct dmctx *mc = (const void *)u->mc;
    memcpy(uc->uc_mcontext.fpregs, (const void *)u->link, fp_size(uc));
    sigset_t m;
    mask_to_linux(u->mask, &m);
    uc->uc_sigmask = m;
    for (int i = 0; i < 17; i++) r[regs_order[i]] = (greg_t)mc->r[i];
    r[REG_EFL] = (r[REG_EFL] & ~0xcd5ll) | (greg_t)(mc->r[17] & 0xcd5);
}

static void on_signal(int l, siginfo_t *si, void *ucv)
{
    char sel = g_sud_selector;
    allow_host();
    int e = errno, d = l2d(l);
    ucontext_t *uc = ucv;
    uint64_t rip = (uint64_t)uc->uc_mcontext.gregs[REG_RIP];
    if (!t_apple) { /* thread du chargeur ou de workqueue : un autre s'en charge */
        sigaddset(&uc->uc_sigmask, l);
        kill(getpid(), l);
    } else {
        t_info[d] = *si;
        if (sel && (rip < (uint64_t)__executable_start || rip >= (uint64_t)etext)) deliver(uc, d);
        else t_pend |= 1u << d;
    }
    errno = e;
    g_sud_selector = sel;
}

/* Fin d'un appel système : remet un signal reçu entre-temps. nr, err : pour
 * relancer l'appel interrompu (SA_RESTART). */
void signals_flush(void *ucv, uint64_t nr, int err)
{
    if (!t_apple) return;
    sigset_t all;
    sigfillset(&all);
    syscall(SYS_rt_sigprocmask, SIG_SETMASK, &all, NULL, 8); /* rendu par le retour du gestionnaire */
    bool first = true;
    for (int d = 1; d < 32 && t_pend; d++) {
        if (!(t_pend & (1u << d))) continue;
        t_pend &= ~(1u << d);
        if (!first) { raise(d2l[d]); continue; } /* bloqué ici : arrivera au retour */
        first = false;
        ucontext_t *uc = ucv;
        if (err == 4 && (acts[d].flags & 2) && !t_norestart) {
            uc->uc_mcontext.gregs[REG_RAX] = (greg_t)nr;
            uc->uc_mcontext.gregs[REG_RIP] -= 2;
        }
        deliver(uc, d);
    }
    t_norestart = false;
}

static void do_sigaction(struct sc *s)
{
    int d = (int)A(0);
    if (d < 1 || d > 31 || ((d == 9 || d == 17) && A(1))) { s->err = 22; return; }
    if (A(2)) {
        uint8_t *o = (void *)A(2);
        memcpy(o, &acts[d].handler, 8);
        memcpy(o + 8, &acts[d].mask, 4);
        memcpy(o + 12, &acts[d].flags, 4);
    }
    if (!A(1)) return;
    memcpy(&acts[d], (void *)A(1), 24);
    int l = d2l[d];
    if (reserved(l) || l == SIGPIPE) return; /* SIGPIPE reste ignoré (pont entre processus) */
    /* applications : la session doit pouvoir les arrêter */
    if (!g_enfant && (l == SIGTERM || l == SIGINT || l == SIGHUP)) return;
    struct sigaction sa = {0};
    sigfillset(&sa.sa_mask);
    sa.sa_flags = SA_SIGINFO | SA_ONSTACK | ((acts[d].flags & 8) ? SA_NOCLDSTOP : 0) | ((acts[d].flags & 0x20) ? SA_NOCLDWAIT : 0);
    if (acts[d].handler < 2) sa.sa_handler = acts[d].handler ? SIG_IGN : SIG_DFL, sa.sa_flags &= ~SA_SIGINFO;
    else sa.sa_sigaction = on_signal;
    sigaction(l, &sa, NULL);
}

/* ---- exécution ---- */

void proc_self_open(void)
{
    int fd = open("/proc/self/exe", O_RDONLY | O_CLOEXEC);
    if (fd >= 0) { dup3(fd, SELF_FD, O_CLOEXEC); close(fd); }
}

static int check_image(const char *host)
{
    struct stat st;
    if (stat(host, &st)) return errno_to_darwin(errno);
    if (!S_ISREG(st.st_mode) || access(host, X_OK)) return 13;
    uint32_t m = 0;
    int fd = open(host, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return errno_to_darwin(errno);
    ssize_t n = read(fd, &m, 4);
    close(fd);
    return n == 4 && (m == 0xfeedfacfu || m == 0xbebafecau || m == 0xbfbafecau || (m & 0xffff) == 0x2123) ? 0 : 8; /* ENOEXEC */
}

/* Ne revient qu'en cas d'échec, avec l'erreur Darwin. */
static int do_exec(const char *path, char *const *av, char *const *ev)
{
    char hb[PATH_MAX], line[512] = "", p0[PATH_MAX];
    int argc = 0, envc = 0, hostc = 0;
    while (av && av[argc]) argc++;
    while (ev && ev[envc]) envc++;
    while (environ[hostc]) hostc++;
    snprintf(p0, sizeof p0, "%s", path);
    int e = check_image(path_to_host(p0, hb, sizeof hb));
    if (e) return e;
    const char **v = calloc((size_t)argc + 12, sizeof *v), **w = calloc((size_t)(envc + hostc) + 4, sizeof *w);
    int n = 0, first = 0;
    v[n++] = "./openmac";
    v[n++] = "-K";
    const char *vb = getenv("OPENMAC_ENFANTS_V"); /* journal des programmes lancés : sinon il polluerait le terminal */
    v[n++] = "-v";
    v[n++] = vb ? vb : "0";
    const char *b = strrchr(p0, '/');
    if (!strcmp(b ? b + 1 : p0, "login") && !strcmp(p0, "/usr/bin/login")) {
        /* login exige PAM et opendirectoryd : on ouvre directement l'interpréteur de
         * commandes de l'utilisateur, qui est déjà celui de la session. */
        v[n++] = "/bin/zsh";
        v[n++] = "-zsh";
        first = argc;
        if (getenv("OPENMAC_MAISON") && chdir("/Users/mac")) {}
    } else {
        int fd = open(hb, O_RDONLY | O_CLOEXEC);
        ssize_t k = read(fd, line, sizeof line - 1);
        close(fd);
        if (k > 2 && line[0] == '#' && line[1] == '!') { /* script : « #!interpréteur [argument] » */
            line[k] = 0;
            line[strcspn(line, "\n")] = 0;
            char *i = line + 2 + strspn(line + 2, " \t"), *a = i + strcspn(i, " \t");
            if (*a) { *a++ = 0; a += strspn(a, " \t"); }
            char hi[PATH_MAX];
            e = check_image(path_to_host(i, hi, sizeof hi));
            if (e) { free(v); free(w); return e; }
            v[n++] = i;
            v[n++] = i;
            if (*a) v[n++] = a;
            v[n++] = p0;
            first = 1;
        } else v[n++] = p0;
    }
    for (int i = first; i < argc; i++) v[n++] = av[i];
    int m = 0;
    for (int i = 0; i < hostc; i++)
        if (!strncmp(environ[i], "OPENMAC_", 8) && strncmp(environ[i], "OPENMAC_SERVICES", 16) && strncmp(environ[i], "OPENMAC_XPC", 11) &&
            strncmp(environ[i], "OPENMAC_CREDS", 13) && strncmp(environ[i], "OPENMAC_TRACE", 13) && strncmp(environ[i], "OPENMAC_OSLOG", 13))
            w[m++] = environ[i];
    char cr[128];
    creds_export(cr, sizeof cr);
    w[m++] = cr;
    for (int i = 0; i < envc; i++) {
        char *x = malloc(strlen(ev[i]) + 3);
        sprintf(x, "M:%s", ev[i]);
        w[m++] = x;
    }
    syscall(SYS_execveat, SELF_FD, "", v, w, AT_EMPTY_PATH);
    return errno_to_darwin(errno);
}

static void child_after_fork(void)
{
    g_enfant = true;
    t_pend = 0;
    t_apple = true;
    t_thread_port = PORT_THREAD;
    ipc_after_fork();
    pont_after_fork();
    proc_publier();
    sud_enable(); /* non hérité par fork */
}

static void do_fork(struct sc *s)
{
    pid_t p = fork();
    if (p < 0) { s->err = errno_to_darwin(errno); return; }
    s->set_rdx = true;
    if (!p) { child_after_fork(); s->rv = getppid(); s->rv2 = 1; }
    else s->rv = p;
}

/* posix_spawn(pid*, chemin, descripteur, argv, envp) */
static int spawn_child(const uint64_t *desc, const char *path, char *const *av, char *const *ev)
{
    const uint8_t *at = desc ? (const void *)desc[1] : NULL, *fa = desc ? (const void *)desc[3] : NULL;
    char hb[PATH_MAX];
    uint16_t fl = 0;
    if (at) memcpy(&fl, at, 2);
    if (fl & 0x4000) syscall(SYS_close_range, 0, ~0u, CLOSE_RANGE_CLOEXEC);
    if (fl & 0x0400) setsid();
    if (fl & 0x0002) { int pg; memcpy(&pg, at + 12, 4); if (setpgid(0, pg)) return errno_to_darwin(errno); }
    uint32_t def = 0, mask = 0;
    if (fl & 0x0004) memcpy(&def, at + 4, 4);
    for (int i = 1; i < 32; i++)
        if ((def & (1u << (i - 1))) && !reserved(d2l[i]) && d2l[i] != SIGPIPE) signal(d2l[i], SIG_DFL);
    int na = 0;
    if (fa) memcpy(&na, fa + 4, 4);
    for (int i = 0; i < na; i++) {
        const uint8_t *a = fa + 8 + (size_t)i * 1040;
        int t, fd, x;
        memcpy(&t, a, 4); memcpy(&fd, a + 4, 4); memcpy(&x, a + 8, 4);
        int r = 0;
        switch (t) {
        case 0: { /* ouvrir */
            uint16_t mode;
            memcpy(&mode, a + 12, 2);
            r = open(path_to_host((const char *)a + 14, hb, sizeof hb), oflags_to_linux(x), mode);
            if (r >= 0 && r != fd) { int q = r; r = dup2(q, fd); close(q); }
            break;
        }
        case 1: close(fd); break;
        case 2: r = fd == x ? fcntl(fd, F_SETFD, 0) : dup2(fd, x); break;
        case 3: r = fcntl(fd, F_SETFD, 0); break;
        case 5: r = chdir(path_to_host((const char *)a + 8, hb, sizeof hb)); break;
        case 6: r = fchdir(fd); break;
        default: return 45;
        }
        if (r < 0) return errno_to_darwin(errno);
    }
    if (fl & 0x0008) {
        sigset_t m;
        memcpy(&mask, at + 8, 4);
        mask_to_linux(mask, &m);
        sigprocmask(SIG_SETMASK, &m, NULL);
    }
    return do_exec(path, av, ev);
}

static void do_spawn(struct sc *s)
{
    const uint64_t *desc = (const void *)A(2);
    uint16_t fl = 0;
    if (desc && desc[1]) memcpy(&fl, (const void *)desc[1], 2);
    LOG(1, "posix_spawn %s (drapeaux %#x)\n", (const char *)A(1), fl);
    if (fl & 0x40) { s->err = spawn_child(desc, (const char *)A(1), (char *const *)A(3), (char *const *)A(4)); return; }
    int p[2], e = 0;
    if (pipe2(p, O_CLOEXEC)) { s->err = errno_to_darwin(errno); return; }
    int hi = fcntl(p[1], F_DUPFD_CLOEXEC, 3020); /* hors d'atteinte des actions sur les descripteurs */
    close(p[1]);
    pid_t c = fork();
    if (!c) {
        g_enfant = true;
        e = spawn_child(desc, (const char *)A(1), (char *const *)A(3), (char *const *)A(4));
        if (write(hi, &e, 4)) {}
        _exit(127);
    }
    close(hi);
    if (c < 0) e = errno_to_darwin(errno);
    else {
        ssize_t n;
        while ((n = read(p[0], &e, 4)) < 0 && errno == EINTR) {}
        if (n == 4) waitpid(c, NULL, 0);
        else e = 0;
    }
    close(p[0]);
    if (e) { s->err = e; LOG(1, "posix_spawn %s : erreur %d\n", (const char *)A(1), e); return; }
    if (A(0)) *(int32_t *)A(0) = c;
}

static void do_wait4(struct sc *s)
{
    int st = 0, o = (int)A(2);
    struct rusage ru;
    pid_t p = wait4((int)A(0), &st, (o & 3) | ((o & 0x10) ? WCONTINUED : 0), &ru);
    if (p < 0) { s->err = errno_to_darwin(errno); return; }
    s->rv = p;
    if (!p) return;
    int d = st;
    if (WIFCONTINUED(st)) d = 0x137f;
    else if (WIFSTOPPED(st)) d = l2d(WSTOPSIG(st)) << 8 | 0x7f;
    else if (WIFSIGNALED(st)) d = l2d(WTERMSIG(st)) | (WCOREDUMP(st) ? 0x80 : 0);
    if (A(1)) *(int *)A(1) = d;
    if (A(3)) memcpy((void *)A(3), &ru, 144); /* même disposition (timeval : 8 + 4 utiles) */
}

/* ---- terminaux ---- */

/* bits {Darwin, Linux} des drapeaux termios */
static const uint32_t ibits[][2] = {{1, IGNBRK}, {2, BRKINT}, {4, IGNPAR}, {8, PARMRK}, {0x10, INPCK}, {0x20, ISTRIP}, {0x40, INLCR}, {0x80, IGNCR},
    {0x100, ICRNL}, {0x200, IXON}, {0x400, IXOFF}, {0x800, IXANY}, {0x2000, IMAXBEL}, {0x4000, IUTF8}, {0, 0}};
static const uint32_t obits[][2] = {{1, OPOST}, {2, ONLCR}, {0x10, OCRNL}, {0x20, ONOCR}, {0x40, ONLRET}, {0, 0}};
static const uint32_t cbits[][2] = {{0x400, CSTOPB}, {0x800, CREAD}, {0x1000, PARENB}, {0x2000, PARODD}, {0x4000, HUPCL}, {0x8000, CLOCAL}, {0, 0}};
static const uint32_t lbits[][2] = {{1, ECHOKE}, {2, ECHOE}, {4, ECHOK}, {8, ECHO}, {0x10, ECHONL}, {0x20, ECHOPRT}, {0x40, ECHOCTL}, {0x80, ISIG},
    {0x100, ICANON}, {0x400, IEXTEN}, {0x400000, TOSTOP}, {0x80000000, NOFLSH}, {0, 0}};
/* indices c_cc de Darwin -> Linux (255 : absent) */
static const uint8_t ccs[20] = {VEOF, VEOL, VEOL2, VERASE, VWERASE, VKILL, VREPRINT, 255, VINTR, VQUIT, VSUSP, 255, VSTART, VSTOP, VLNEXT, VDISCARD, VMIN, VTIME, 255, 255};
static const struct { uint32_t n; speed_t s; } speeds[] = {{0, B0}, {1200, B1200}, {2400, B2400}, {4800, B4800}, {9600, B9600}, {19200, B19200}, {38400, B38400}, {57600, B57600}, {115200, B115200}, {230400, B230400}};

static uint64_t bits(const uint32_t t[][2], uint32_t v, int from)
{
    uint64_t r = 0;
    for (int i = 0; t[i][0]; i++) if (v & t[i][from]) r |= t[i][!from];
    return r;
}

struct dtermios { uint64_t i, o, c, l; uint8_t cc[20]; uint32_t pad; uint64_t is, os; };

static void termios_get(const struct termios *t, struct dtermios *d)
{
    memset(d, 0, sizeof *d);
    d->i = bits(ibits, t->c_iflag, 1);
    d->o = bits(obits, t->c_oflag, 1);
    if ((t->c_oflag & TABDLY) == XTABS) d->o |= 4;
    d->c = bits(cbits, t->c_cflag, 1) | (uint64_t)((t->c_cflag & CSIZE) / CS6) << 8;
    d->l = bits(lbits, t->c_lflag, 1);
    for (int i = 0; i < 20; i++) d->cc[i] = ccs[i] == 255 ? 0xff : t->c_cc[ccs[i]] || ccs[i] == VMIN || ccs[i] == VTIME ? t->c_cc[ccs[i]] : 0xff;
    d->is = d->os = 9600;
    for (size_t i = 0; i < sizeof speeds / sizeof *speeds; i++) if (cfgetospeed(t) == speeds[i].s) d->is = d->os = speeds[i].n;
}

static void termios_set(const struct dtermios *d, struct termios *t)
{
    t->c_iflag = (tcflag_t)bits(ibits, (uint32_t)d->i, 0);
    t->c_oflag = (tcflag_t)bits(obits, (uint32_t)d->o, 0) | ((d->o & 4) ? XTABS : 0);
    t->c_cflag = (t->c_cflag & CBAUD) | (tcflag_t)bits(cbits, (uint32_t)d->c, 0) | (tcflag_t)((d->c >> 8 & 3) * CS6);
    t->c_lflag = (tcflag_t)bits(lbits, (uint32_t)d->l, 0);
    for (int i = 0; i < 20; i++)
        if (ccs[i] != 255) t->c_cc[ccs[i]] = d->cc[i] == 0xff && ccs[i] != VMIN && ccs[i] != VTIME ? 0 : d->cc[i];
    for (size_t i = 0; i < sizeof speeds / sizeof *speeds; i++) if (d->os == speeds[i].n && d->os) cfsetspeed(t, speeds[i].s);
}

/* Renvoie false si la demande ne concerne pas un terminal. */
bool tty_ioctl(int fd, uint32_t req, void *arg, struct sc *s)
{
    unsigned long l;
    uintptr_t v = (uintptr_t)arg;
    struct termios t;
    switch (req) {
    case 0x40487413: /* TIOCGETA */
        if (tcgetattr(fd, &t)) { s->err = errno_to_darwin(errno); return true; }
        termios_get(&t, arg);
        return true;
    case 0x80487414: case 0x80487415: case 0x80487416: /* TIOCSETA, SETAW, SETAF */
        if (tcgetattr(fd, &t)) { s->err = errno_to_darwin(errno); return true; }
        termios_set(arg, &t);
        if (tcsetattr(fd, req == 0x80487414 ? TCSANOW : req == 0x80487415 ? TCSADRAIN : TCSAFLUSH, &t)) s->err = errno_to_darwin(errno);
        return true;
    case 0x20007454: return true;                          /* TIOCPTYGRANT */
    case 0x20007452: { int z = 0; l = TIOCSPTLCK; s->rv = ioctl(fd, l, &z); if (s->rv < 0) s->err = errno_to_darwin(errno); return true; }
    case 0x40807453: { /* TIOCPTYGNAME */
        unsigned n;
        if (ioctl(fd, TIOCGPTN, &n)) { s->err = errno_to_darwin(errno); return true; }
        snprintf(arg, 128, "/dev/ttys%03u", n);
        return true;
    }
    case 0x40087468: l = TIOCGWINSZ; break;
    case 0x80087467: l = TIOCSWINSZ; break;
    case 0x40047477: l = TIOCGPGRP; break;
    case 0x80047476: l = TIOCSPGRP; break;
    case 0x20007461: l = TIOCSCTTY; v = 0; break;
    case 0x20007471: l = TIOCNOTTY; break;
    case 0x4004667f: l = FIONREAD; break;
    case 0x40047473: l = TIOCOUTQ; break;
    case 0x80047470: l = TIOCPKT; break;
    case 0x2000740d: case 0x2000740e: return true;         /* TIOCEXCL, TIOCNXCL */
    case 0x8004741b: return true;                          /* TIOCSETD */
    case 0x4004667a: if (!isatty(fd)) return false; *(int *)arg = 3; return true; /* FIODTYPE : D_TTY */
    case 0x4004741a: *(int *)arg = 0; return true;         /* TIOCGETD : discipline standard */
    case 0x2000745e: l = TCSBRK; v = 1; break;             /* TIOCDRAIN */
    case 0x80047410: { int q = *(int *)arg; l = TCFLSH; v = q == 1 ? TCIFLUSH : q == 2 ? TCOFLUSH : TCIOFLUSH; break; }
    default: return false;
    }
    if (ioctl(fd, l, v) < 0) s->err = errno_to_darwin(errno);
    return true;
}

/* ---- appels BSD ---- */

#define RET(x) do { long r_ = (x); if (r_ < 0) s->err = errno_to_darwin(errno); else s->rv = r_; } while (0)

/* Un programme macOS ne peut viser que des processus openmac, jamais ceux de
 * Linux (« kill -9 -1 » fermerait toute la session de l'utilisateur). */
static bool kill_allowed(pid_t p)
{
    if (p == -1) return false;
    if (p == 0 || p == -getpgrp()) return g_enfant; /* le groupe d'une application est celui du script qui l'a lancée */
    pid_t q = p < 0 ? -p : p;
    if (q == getpid() || pont_alive((uint32_t)q)) return true;
    struct stat a, b;
    char f[40];
    snprintf(f, sizeof f, "/proc/%d/exe", q);
    return !fstat(SELF_FD, &a) && !stat(f, &b) && a.st_dev == b.st_dev && a.st_ino == b.st_ino;
}

bool proc_syscall(int num, struct sc *s)
{
    switch (num) {
    case 2: case 66: do_fork(s); return true;
    case 59: s->err = do_exec((const char *)A(0), (char *const *)A(1), (char *const *)A(2)); return true;
    case 244: do_spawn(s); return true;
    case 7: case 400: do_wait4(s); return true;
    case 37: {
        pid_t p = (pid_t)A(0);
        if (!kill_allowed(p)) { s->err = p == -1 ? 1 : 3; return true; } /* EPERM, ESRCH */
        RET(A(1) && !d2l[A(1) & 31] ? 0 : kill(p, d2l[A(1) & 31]));
        return true;
    }
    case 328: /* __pthread_kill(port, sig) */
        if (s->a[1] == 6) log_apple_backtrace("abort");
        if ((uint32_t)A(0) == t_thread_port) raise(d2l[A(1) & 31]); /* sinon : thread inconnu de Linux */
        else if (A(1)) kill(getpid(), d2l[A(1) & 31]);
        return true;
    case 46: do_sigaction(s); return true;
    case 52: { sigset_t p; sigpending(&p); *(uint32_t *)A(0) = mask_to_darwin(&p); return true; }
    case 111: case 410: { /* sigsuspend(masque) */
        sigset_t m;
        mask_to_linux((uint32_t)A(0), &m);
        if (!t_pend) sigsuspend(&m);
        s->err = 4;
        t_norestart = true;
        return true;
    }
    case 93: case 407: case 394: case 395: { /* select, pselect : mêmes ensembles de bits que Linux */
        struct timespec ts, *tp = NULL;
        if (A(4)) {
            const int64_t *tv = (const int64_t *)A(4);
            ts.tv_sec = tv[0];
            ts.tv_nsec = num == 93 || num == 407 ? (long)(int32_t)tv[1] * 1000 : (long)tv[1];
            tp = &ts;
        }
        sigset_t m;
        bool pm = (num == 394 || num == 395) && A(5);
        if (pm) mask_to_linux(*(const uint32_t *)A(5), &m);
        struct { const void *p; size_t n; } ms = {&m, 8};
        RET(syscall(SYS_pselect6, (int)A(0), A(1), A(2), A(3), tp, pm ? &ms : NULL));
        t_norestart = true;
        return true;
    }
    case 96: if (A(0) < 3) RET(setpriority((int)A(0), (id_t)A(1), (int)A(2))); return true;
    case 100: if (A(0) < 3) { errno = 0; int q = getpriority((int)A(0), (id_t)A(1)); if (errno) s->err = errno_to_darwin(errno); else s->rv = q; } return true;
    case 81: s->rv = getpgrp(); return true;
    case 82: RET(setpgid((pid_t)A(0), (pid_t)A(1))); return true;
    case 151: RET(getpgid((pid_t)A(0))); return true;
    case 310: RET(getsid((pid_t)A(0))); return true;
    case 147: if (g_enfant) RET(setsid()); else s->rv = getpid(); return true; /* démon : déjà chef de session (fictif) */
    default: return false;
    }
}

/* sigprocmask / __pthread_sigmask : agit sur le masque rendu au retour */
void proc_sigmask(struct sc *s, void *ucv)
{
    ucontext_t *uc = ucv;
    uint32_t cur = mask_to_darwin(&uc->uc_sigmask), set = 0;
    if (A(1)) memcpy(&set, (void *)A(1), 4);
    if (A(2)) memcpy((void *)A(2), &cur, 4);
    if (!A(1)) return;
    uint32_t n = A(0) == 1 ? cur | set : A(0) == 2 ? cur & ~set : set;
    mask_to_linux(n, &uc->uc_sigmask);
    sigset_t h = uc->uc_sigmask;
    sigaddset(&h, SIGSYS);
    sigprocmask(SIG_SETMASK, &h, NULL);
}
