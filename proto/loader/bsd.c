/*
 * Émulation des appels système BSD de XNU au-dessus de Linux.
 * Numéros : bsd/kern/syscalls.master (XNU). Structures : en-têtes publics
 * du SDK macOS (<sys/stat.h>, <sys/sysctl.h>...).
 */
#include "common.h"
#include "activite.h"
#include "ipc.h"
#include "sysctl_tab.h"
#include "kqueue.h"
#include <sys/eventfd.h>
#include <stdatomic.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/falloc.h>
#include <limits.h>
#include <linux/futex.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/random.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/file.h>
#include <sys/xattr.h>
#include <sys/syscall.h>
#include <sys/sysmacros.h>
#include <sys/time.h>
#include <sys/uio.h>
#include <sys/socket.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>

extern uint64_t g_dsc_base;

#define A(i) (s->a[i])
#define PTR(i) ((void *)s->a[i])
#define STR(i) ((const char *)s->a[i])
/* Exécute un appel Linux et range résultat ou errno traduit. */
#define SYS(expr) do { long _r = (long)(expr); \
    if (_r == -1) s->err = errno_to_darwin(errno); else s->rv = _r; } while (0)

/* struct stat64 Darwin (variante « INODE64 », 144 octets). */
struct dstat64 {
    int32_t dev;
    uint16_t mode, nlink;
    uint64_t ino;
    uint32_t uid, gid;
    int32_t rdev, pad;
    struct { int64_t s, ns; } atime, mtime, ctime, btime;
    int64_t size, blocks;
    int32_t blksize;
    uint32_t flags, gen;
    int32_t lspare;
    int64_t qspare[2];
};
_Static_assert(sizeof(struct dstat64) == 144, "struct stat64 Darwin");

static int32_t dev_to_darwin(dev_t d) { (void)d; return VOL_DEV; }

static void stat_to_darwin(const struct stat *st, struct dstat64 *o)
{
    memset(o, 0, sizeof *o);
    o->dev = dev_to_darwin(st->st_dev);
    o->mode = (uint16_t)st->st_mode;
    o->nlink = (uint16_t)(st->st_nlink > 0xffff ? 0xffff : st->st_nlink);
    o->ino = mac_ino(st);
    o->uid = st->st_uid;
    o->gid = st->st_gid;
    /* terminaux /dev/pts/N : périphérique 16,N comme les ttysN de macOS (ttyname) */
    o->rdev = S_ISCHR(st->st_mode) && major(st->st_rdev) == 136 ? (int32_t)(0x10000000 | minor(st->st_rdev)) : dev_to_darwin(st->st_rdev);
    o->atime.s = st->st_atim.tv_sec; o->atime.ns = st->st_atim.tv_nsec;
    o->mtime.s = st->st_mtim.tv_sec; o->mtime.ns = st->st_mtim.tv_nsec;
    o->ctime.s = st->st_ctim.tv_sec; o->ctime.ns = st->st_ctim.tv_nsec;
    o->btime = o->ctime;
    o->size = st->st_size;
    o->blocks = st->st_blocks;
    o->blksize = (int32_t)st->st_blksize;
}

/* Drapeaux BSD d'un fichier (chflags : caché 0x8000, coffre 0x80...), gardés
 * dans l'attribut Linux user.openmac.flags. path nul : descripteur fd. */
uint32_t mac_flags(int fd, const char *path)
{
    uint32_t v = 0;
    char b[PATH_MAX + 64];
    if (path && path[0] != '/' && fd != AT_FDCWD) {
        snprintf(b, sizeof b, "/proc/thread-self/fd/%d/%s", fd, path);
        path = b;
    }
    ssize_t n = path ? lgetxattr(path, "user.openmac.flags", &v, 4) : fgetxattr(fd, "user.openmac.flags", &v, 4);
    return n == 4 ? v : 0;
}

static void do_fstatat(struct sc *s, int dfd, const char *path, void *out, int flags)
{
    char hb[PATH_MAX];
    struct stat st;
    int r = fstatat(dfd, path_to_host(path, hb, sizeof hb), &st, flags);
    if (r) { s->err = errno_to_darwin(errno); return; }
    stat_to_darwin(&st, out);
    if (S_ISDIR(st.st_mode) || S_ISREG(st.st_mode))
        ((struct dstat64 *)out)->flags = mac_flags(dfd, path_to_host(path, hb, sizeof hb));
}

static int mmap_flags_to_linux(int d)
{
    int l = 0;
    if (d & 0x1) l |= MAP_SHARED;
    if (d & 0x2) l |= MAP_PRIVATE;
    if (d & 0x10) l |= MAP_FIXED;
    if (d & 0x40) l |= MAP_NORESERVE;
    if (d & 0x1000) l |= MAP_ANONYMOUS | MAP_NORESERVE; /* XNU ne réserve jamais : WebKit demande 64 Go d'adresses d'un coup */
    if (d & 0x8000) l |= MAP_32BIT;
    if (!(l & (MAP_SHARED | MAP_PRIVATE))) l |= MAP_PRIVATE;
    return l;
}

static int rlimit_to_linux(int r)
{
    static const int map[] = {RLIMIT_CPU, RLIMIT_FSIZE, RLIMIT_DATA, RLIMIT_STACK, RLIMIT_CORE,
                              RLIMIT_AS, RLIMIT_MEMLOCK, RLIMIT_NPROC, RLIMIT_NOFILE};
    r &= 0xfff; /* _RLIMIT_POSIX_FLAG */
    return r < 9 ? map[r] : -1;
}

static void do_fcntl(struct sc *s)
{
    int fd = (int)A(0), cmd = (int)A(1);
    switch (cmd) {
    case 0: case 1: case 2: SYS(fcntl(fd, cmd, (long)A(2))); break; /* DUPFD, GETFD, SETFD */
    case 3: SYS(fcntl(fd, F_GETFL)); if (!s->err) s->rv = oflags_to_darwin((int)s->rv); break;
    case 4: SYS(fcntl(fd, F_SETFL, oflags_to_linux((int)A(2)))); break;
    case 67: SYS(fcntl(fd, F_DUPFD_CLOEXEC, (long)A(2))); break;
    case 44: /* F_RDADVISE */ case 48: /* F_NOCACHE */ case 98: /* F_CHECK_LV */ s->rv = 0; break;
    case 51: case 85: /* F_FULLFSYNC, F_BARRIERFSYNC */ SYS(fsync(fd)); break;
    case 50: { /* F_GETPATH */
        char lk[64], host[PATH_MAX];
        snprintf(lk, sizeof lk, "/proc/thread-self/fd/%d", fd);
        ssize_t n = readlink(lk, host, sizeof host - 1);
        if (n < 0) { s->err = errno_to_darwin(errno); break; }
        host[n] = 0;
        path_to_mac(host, PTR(2), 1024);
        break;
    }
    case 7: case 8: case 9: case 90: case 91: case 92: case 10: case 93: {
        /* F_GETLK / F_SETLK / F_SETLKW et variantes OFD (verrous de SQLite).
         * struct flock Darwin {off_t start, len; pid_t pid; short type, whence}
         * ; types Darwin F_RDLCK 1, F_UNLCK 2, F_WRLCK 3. */
        uint8_t *d = PTR(2);
        struct flock l = {0};
        int16_t ty, wh;
        int32_t pid;
        memcpy(&l.l_start, d, 8);
        memcpy(&l.l_len, d + 8, 8);
        memcpy(&pid, d + 16, 4);
        memcpy(&ty, d + 20, 2);
        memcpy(&wh, d + 22, 2);
        l.l_type = ty == 1 ? F_RDLCK : ty == 3 ? F_WRLCK : F_UNLCK;
        l.l_whence = wh;
        l.l_pid = cmd >= 90 ? 0 : pid;
        int lc = cmd == 7 ? F_GETLK : cmd == 8 ? F_SETLK : cmd == 9 ? F_SETLKW
               : cmd == 10 ? F_SETLK : cmd == 90 || cmd == 93 ? F_OFD_SETLK : cmd == 91 ? F_OFD_SETLKW : F_OFD_GETLK;
        if (cmd == 10 || cmd == 93) { /* F_(OFD_)SETLKWTIMEOUT : délai (timespec) après struct flock */
            int64_t to[2];
            memcpy(to, d + 24, 16);
            int64_t left = to[0] * 1000 + to[1] / 1000000;
            while (fcntl(fd, lc, &l)) {
                if (errno != EAGAIN && errno != EACCES) { s->err = errno_to_darwin(errno); break; }
                if (left-- <= 0) { s->err = 60; break; } /* ETIMEDOUT */
                usleep(1000);
            }
            break;
        }
        SYS(fcntl(fd, lc, &l));
        if (!s->err && (cmd == 7 || cmd == 92)) {
            ty = l.l_type == F_RDLCK ? 1 : l.l_type == F_WRLCK ? 3 : 2;
            pid = l.l_pid;
            memcpy(d, &l.l_start, 8);
            memcpy(d + 8, &l.l_len, 8);
            memcpy(d + 16, &pid, 4);
            memcpy(d + 20, &ty, 2);
        }
        break;
    }
    case 63: s->rv = 4; break; /* F_GETPROTECTIONCLASS : classe D (sans chiffrement) */
    case 76: s->rv = 0; break; /* F_SINGLE_WRITER : simple indication */
    case 42: { /* F_PREALLOCATE (fstore_t) : réservation sans changer la taille ; toujours « accordée » */
        struct { uint32_t flags; int32_t posmode; int64_t offset, length, bytesalloc; } *fs = PTR(2);
        if (!fs) { s->err = 22; break; }
        struct stat st;
        int64_t from = fs->offset;
        if (fs->posmode == 3 && !fstat(fd, &st)) from += st.st_size; /* F_PEOFPOSMODE : depuis la fin */
        if (fs->length > 0 && from >= 0) fallocate(fd, FALLOC_FL_KEEP_SIZE, from, fs->length);
        fs->bytesalloc = fs->length;
        s->rv = 0;
        break;
    }
    case 64: s->rv = 0; break; /* F_SETPROTECTIONCLASS */
    case 95: case 96: s->rv = 0; break; /* F_SETCONFINED / F_GETCONFINED */
    case 97: { /* F_ADDFILESIGS_RETURN : toute la plage du fichier est « signée » */
        int64_t *fs_file_start = PTR(2);
        *fs_file_start = INT64_MAX;
        break;
    }
    default:
        LOG(1, "fcntl : commande %d non gérée\n", cmd);
        s->err = EINVAL;
    }
}

static void do_ioctl(struct sc *s)
{
    int fd = (int)A(0);
    uint32_t req = (uint32_t)A(1);
    if (tty_ioctl(fd, req, PTR(2), s) || net_ioctl(fd, req, PTR(2), s)) return;
    switch (req) {
    case 0x20006602: SYS(fcntl(fd, F_SETFD, 0)); break;          /* FIONCLEX */
    case 0x20006601: SYS(fcntl(fd, F_SETFD, FD_CLOEXEC)); break; /* FIOCLEX */
    case 0x8004667e: SYS(ioctl(fd, FIONBIO, PTR(2))); break;     /* FIONBIO */
    case 0x80187301: { /* FSEVENTS_CLONE{liste, nombre, profondeur, *fd} */
        int n = eventfd(0, 0);
        if (n < 0) { s->err = errno_to_darwin(errno); break; }
        memcpy(*(void **)((uint8_t *)PTR(2) + 16), &n, 4);
        break;
    }
    case 0x40087367: *(uint64_t *)PTR(2) = 1; break; /* FSEVENTS_GET_CURRENT_ID */
    case 0x20007365: case 0x20007366: break;         /* événements compacts, étendus */
    default:
        if ((req & 0xffff) == 0x7364 || (req & 0xffff) == 0x7368) break; /* filtre de périphériques, accusé de démontage */
        LOG(1, "ioctl %#x non géré\n", req);
        s->err = 25; /* ENOTTY */
    }
}

/* ulock_wait(op, addr, value, timeout_us) / ulock_wake(op, addr, wake_value).
 * op : type en bits 0-7 (1 = compare-and-wait 32 bits, 2 = verrou équitable,
 * 5 = compare-and-wait 64 bits...), ULF_NO_ERRNO (0x01000000) : l'erreur est
 * renvoyée négative dans rax au lieu de positionner errno. */
#define ULF_NO_ERRNO 0x01000000u
#define UL_UNFAIR_LOCK 2

static void ulock_result(struct sc *s, int err)
{
    if (err && (A(0) & ULF_NO_ERRNO)) { s->rv = -err; return; }
    s->err = err;
}

/* Threads en attente par adresse de verrou : XNU renvoie à celui qu'il réveille
 * s'il en reste d'autres. Répondre « oui » à tort fait planter libdispatch
 * (attente de la file principale), répondre « non » à tort endort les autres. */
static struct { _Atomic uint32_t verrou; struct { uintptr_t adr; int n; } e[16]; } attentes[256];
static int attente_compte(uintptr_t a, int delta)
{
    unsigned h = (unsigned)((a >> 2) * 2654435761u >> 24) & 255;
    while (atomic_exchange_explicit(&attentes[h].verrou, 1, memory_order_acquire)) syscall(SYS_sched_yield);
    int libre = -1, i, reste = 1; /* table pleine : réponse prudente */
    for (i = 0; i < 16; i++) {
        if (attentes[h].e[i].n && attentes[h].e[i].adr == a) break;
        if (!attentes[h].e[i].n && libre < 0) libre = i;
    }
    if (i == 16 && delta > 0 && libre >= 0) { i = libre; attentes[h].e[i].adr = a; }
    if (i < 16) reste = attentes[h].e[i].n += delta;
    atomic_store_explicit(&attentes[h].verrou, 0, memory_order_release);
    return reste;
}

/* timeout_ns : délai en nanosecondes (0 = infini). */
static void ulock_wait_ns(struct sc *s, uint64_t timeout_ns)
{
    uint32_t type = A(0) & 0xff;
    uint32_t *addr = PTR(1);
    uint64_t value = A(2);
    if (type == 5 || type == 6) { /* variantes 64 bits : comparer puis attendre sur la moitié basse */
        if (*(volatile uint64_t *)addr != value) { s->rv = 0; return; }
    }
    struct timespec ts = {(time_t)(timeout_ns / 1000000000), (long)(timeout_ns % 1000000000)};
    if (type == UL_UNFAIR_LOCK) attente_compte((uintptr_t)addr, 1);
    long r = syscall(SYS_futex, addr, FUTEX_WAIT_PRIVATE, (uint32_t)value, timeout_ns ? &ts : NULL, 0, 0);
    int e = errno, reste = type == UL_UNFAIR_LOCK ? attente_compte((uintptr_t)addr, -1) : 0;
    errno = e;
    if (r == -1 && errno == ETIMEDOUT) { ulock_result(s, 60); return; }
    if (r == -1 && errno == EINTR) { ulock_result(s, 4); return; }
    /* Pour un verrou équitable, une valeur > 0 signale qu'il peut rester
     * d'autres threads en attente : le prochain déverrouillage les réveillera. */
    s->rv = reste > 0 ? 1 : 0;
}

static void do_ulock_wait(struct sc *s) { ulock_wait_ns(s, A(3) * 1000); }  /* délai en µs */
static void do_ulock_wait2(struct sc *s) { ulock_wait_ns(s, A(3)); }       /* délai en ns */

static void do_ulock_wake(struct sc *s)
{
    int n = (A(0) & 0x100) ? INT_MAX : 1; /* ULF_WAKE_ALL */
    long r = syscall(SYS_futex, PTR(1), FUTEX_WAKE_PRIVATE, n, 0, 0, 0);
    if (r == 0) ulock_result(s, 2); /* ENOENT : personne à réveiller */
}

/* fichier des dossiers personnels, dont ceux de Linux : ses droits sont réels, ceux du système sont émulés */
static bool dans_users(const char *h)
{
    size_t n = strlen(g_root);
    return !strncmp(h, g_root, n) && !strncmp(h + n, "/Users/", 7);
}

/* setattrlist : droits (une application qui enregistre par remplacement les reporte ainsi sur le nouveau fichier) et
 * date de modification ; le reste (date de création, infos du Finder) est accepté sans effet. h nul : descripteur. */
static void regler_attributs(int fd, const char *h, const void *liste, const uint8_t *b, uint64_t taille)
{
    uint32_t commun;
    if (!liste || !b) return;
    memcpy(&commun, (const uint8_t *)liste + 4, 4);
    static const struct { uint32_t bit, n; } champs[] = {{0x100, 4}, {0x200, 16}, {0x400, 16}, {0x800, 16}, {0x1000, 16},
        {0x2000, 16}, {0x4000, 32}, {0x8000, 4}, {0x10000, 4}, {0x20000, 4}};
    if (commun & 0xff) return; /* attributs non réglables : disposition inconnue */
    uint64_t o = 0;
    for (size_t i = 0; i < sizeof champs / sizeof *champs; i++) {
        if (!(commun & champs[i].bit)) continue;
        if (o + champs[i].n > taille) return;
        if (champs[i].bit == 0x20000) {
            uint32_t m;
            memcpy(&m, b + o, 4);
            if (h) chmod(h, m & 07777); else fchmod(fd, m & 07777);
        } else if (champs[i].bit == 0x400) {
            int64_t t[2];
            memcpy(t, b + o, 16);
            struct timespec ts[2] = {{0, UTIME_OMIT}, {t[0], t[1]}};
            if (h) utimensat(AT_FDCWD, h, ts, 0); else futimens(fd, ts);
        }
        o += champs[i].n;
    }
}

/* Copie un fichier (contenu, droits, dates, xattr) sous le nom `dest`. */
static int copy_file(int fd1, const char *from, int fd2, const char *dest)
{
    int in = openat(fd1, from, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (in < 0) return -1;
    struct stat st;
    if (fstat(in, &st) || !S_ISREG(st.st_mode)) { close(in); errno = EXDEV; return -1; }
    int out = openat(fd2, dest, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
    if (out < 0) { int e = errno; close(in); errno = e; return -1; }
    char buf[65536], names[4096];
    ssize_t n;
    bool ok = true;
    while (ok && (n = read(in, buf, sizeof buf)) != 0) {
        if (n < 0) { ok = false; break; }
        for (ssize_t k = 0; ok && k < n;) {
            ssize_t w = write(out, buf + k, (size_t)(n - k));
            if (w <= 0) ok = false;
            else k += w;
        }
    }
    n = flistxattr(in, names, sizeof names);
    for (char *q = names; n > 0 && q < names + n; q += strlen(q) + 1) {
        if (strncmp(q, "user.", 5) || !strncmp(q, "user.overlay.", 13)) continue;
        ssize_t l = fgetxattr(in, q, buf, sizeof buf);
        if (l >= 0) fsetxattr(out, q, buf, (size_t)l, 0);
    }
    struct timespec ts[2] = {st.st_atim, st.st_mtim};
    fchmod(out, st.st_mode & 07777);
    futimens(out, ts);
    int e = ok ? 0 : EIO;
    close(in);
    if (close(out) && !e) e = errno;
    if (e) { unlinkat(fd2, dest, 0); errno = e; return -1; }
    return 0;
}


/* Copie récursive (dossiers, fichiers, liens symboliques) sous le nom `dest`. */
static int copy_tree(int fd1, const char *from, int fd2, const char *dest, int depth)
{
    struct stat st;
    if (fstatat(fd1, from, &st, AT_SYMLINK_NOFOLLOW)) return -1;
    if (S_ISREG(st.st_mode)) return copy_file(fd1, from, fd2, dest);
    if (S_ISLNK(st.st_mode)) {
        char l[PATH_MAX];
        ssize_t n = readlinkat(fd1, from, l, sizeof l - 1);
        if (n < 0) return -1;
        l[n] = 0;
        return symlinkat(l, fd2, dest);
    }
    if (!S_ISDIR(st.st_mode) || depth > 64) { errno = EXDEV; return -1; }
    if (mkdirat(fd2, dest, 0700)) return -1;
    int di = openat(fd1, from, O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
    int dout = openat(fd2, dest, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    DIR *d = di >= 0 ? fdopendir(di) : NULL;
    int r = d && dout >= 0 ? 0 : -1;
    for (struct dirent *e; r == 0 && (e = readdir(d));)
        if (strcmp(e->d_name, ".") && strcmp(e->d_name, "..")) r = copy_tree(dirfd(d), e->d_name, dout, e->d_name, depth + 1);
    int e = errno;
    if (dout >= 0) { fchmod(dout, st.st_mode & 07777); struct timespec ts[2] = {st.st_atim, st.st_mtim}; futimens(dout, ts); close(dout); }
    if (d) closedir(d); else if (di >= 0) close(di);
    errno = e;
    return r;
}

/* Supprime une arborescence (dossier ou non). */
static int remove_tree(int fd, const char *path, int depth)
{
    if (unlinkat(fd, path, 0) == 0 || errno == ENOENT) return 0;
    if ((errno != EISDIR && errno != EPERM) || depth > 64) return -1;
    int di = openat(fd, path, O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
    DIR *d = di >= 0 ? fdopendir(di) : NULL;
    if (!d) { if (di >= 0) close(di); return -1; }
    for (struct dirent *e; (e = readdir(d));)
        if (strcmp(e->d_name, ".") && strcmp(e->d_name, "..")) remove_tree(dirfd(d), e->d_name, depth + 1);
    closedir(d);
    return unlinkat(fd, path, AT_REMOVEDIR);
}

/* Copie (fichier ou dossier) sous un nom provisoire du dossier de destination ; remplit tmp. */
static int copy_aside(int fd1, const char *from, int fd2, const char *to, char *tmp, size_t len)
{
    static unsigned serie;
    snprintf(tmp, len, "%s.openmac-%d-%u", to, getpid(), __atomic_add_fetch(&serie, 1, __ATOMIC_RELAXED));
    if (!copy_tree(fd1, from, fd2, tmp, 0)) return 0;
    int e = errno;
    remove_tree(fd2, tmp, 0);
    errno = e;
    return -1;
}

/* Renommage vu de macOS : un seul volume. Entre deux montages de Linux
 * (dossier personnel, tmpfs), un fichier est copié puis mis en place. */
static int rename_mac(int fd1, const char *from, int fd2, const char *to, unsigned flags)
{
    int r = renameat2(fd1, from, fd2, to, flags);
    if (r == 0 || errno != EXDEV) return r;
    char t1[PATH_MAX + 64], t2[PATH_MAX + 64];
    if (copy_aside(fd1, from, fd2, to, t1, sizeof t1)) return -1;
    if (flags & RENAME_EXCHANGE) {
        if (copy_aside(fd2, to, fd1, from, t2, sizeof t2)) { int e = errno; remove_tree(fd2, t1, 0); errno = e; return -1; }
        if (renameat(fd2, t1, fd2, to)) { int e = errno; remove_tree(fd2, t1, 0); remove_tree(fd1, t2, 0); errno = e; return -1; }
        return renameat(fd1, t2, fd1, from);
    }
    if (renameat2(fd2, t1, fd2, to, flags)) { int e = errno; remove_tree(fd2, t1, 0); errno = e; return -1; }
    return remove_tree(fd1, from, 0);
}

/* Indice de l'argument « chemin » des appels qui en prennent un (-1 sinon). */
static int path_arg(int num)
{
    switch (num) {
    case 5: case 398: case 216: case 441: case 484: case 33: case 58: case 338: case 340: case 341: case 342: case 12: case 136: case 10: case 128: case 345:
    case 220: case 15: case 34: case 57: case 137: case 138: case 191: case 200: case 221: case 226: case 234: case 236:
    case 238: case 240: case 279: case 282:
        return 0;
    case 463: case 464: case 466: case 470: case 473: case 475: case 465: case 467: case 471: case 472: case 488:
        return 1;
    default:
        return -1;
    }
}

void do_getattrlist(struct sc *s, int fd, const char *path);
void do_getattrlistbulk(struct sc *s);

/* getdirentries64(fd, buf, bufsize, *position) : entrées au format Darwin
 * « struct dirent » 64 bits (ino, seekoff, reclen, namlen, type, nom). */
struct linux_dirent64 { uint64_t ino; int64_t off; uint16_t reclen; uint8_t type; char name[]; };

static void do_getdirentries64(struct sc *s)
{
    int fd = (int)A(0);
    uint8_t *out = PTR(1);
    size_t cap = A(2);
    int64_t *posp = PTR(3);
    off_t start = lseek(fd, 0, SEEK_CUR);
    if (posp) *posp = start;
    /* Les entrées Darwin sont plus grandes que celles de Linux : lire au plus
     * la moitié du tampon garantit qu'elles tiennent après conversion. */
    uint8_t tmp[16384];
    size_t want = cap / 2 < sizeof tmp ? cap / 2 : sizeof tmp;
    struct stat dst = {0};
    fstat(fd, &dst);
    long n = syscall(SYS_getdents64, fd, tmp, want);
    if (n < 0) { s->err = errno_to_darwin(errno); return; }
    size_t used = 0;
    for (long off = 0; off < n;) {
        struct linux_dirent64 *d = (void *)(tmp + off);
        if (nom_cache(d->name)) { off += d->reclen; continue; }
        size_t namlen = strlen(d->name);
        size_t reclen = (21 + namlen + 1 + 7) & ~7ul;
        if (used + reclen > cap) { lseek(fd, off ? ((struct linux_dirent64 *)(tmp + off))->off : start, SEEK_SET); break; }
        uint8_t *e = out + used;
        memset(e, 0, reclen);
        uint16_t rl = (uint16_t)reclen, nl = (uint16_t)namlen;
        uint64_t mi = mac_ino2(dst.st_dev, d->ino);
        memcpy(e, &mi, 8);
        memcpy(e + 8, &d->off, 8);
        memcpy(e + 16, &rl, 2);
        memcpy(e + 18, &nl, 2);
        e[20] = d->type; /* DT_* identiques */
        memcpy(e + 21, d->name, namlen + 1);
        used += reclen;
        off += d->reclen;
    }
    s->rv = (int64_t)used;
}

/* struct statfs Darwin (variante 64 bits, 2168 octets). */
#include <sys/statfs.h>
static void statfs_to_darwin(const struct statfs *st, const char *mnton, uint8_t *o)
{
    memset(o, 0, 2168);
    uint32_t bsize = (uint32_t)st->f_bsize;
    int32_t iosize = (int32_t)st->f_bsize;
    uint64_t v[5] = {st->f_blocks, st->f_bfree, st->f_bavail, st->f_files, st->f_ffree};
    memcpy(o, &bsize, 4);
    memcpy(o + 4, &iosize, 4);
    memcpy(o + 8, v, 40);
    int32_t fsid[2] = {VOL_DEV, 0x1a};
    memcpy(o + 48, fsid, 8);
    uint32_t owner = 0, type = 0x1a, flags = 0x00009000 /* MNT_LOCAL, MNT_DOVOLFS (/.vol) */;
    memcpy(o + 56, &owner, 4);
    memcpy(o + 60, &type, 4);
    memcpy(o + 64, &flags, 4);
    strcpy((char *)o + 72, "apfs");
    snprintf((char *)o + 88, 1024, "%s", mnton);
    strcpy((char *)o + 1112, "/dev/disk1s1");
}

/* Fiche d'un processus openmac, lisible par les autres (proc_info sur un
 * autre pid : tccd, launchservicesd, WindowServer…) :
 * /dev/shm/openmac.proc.<pid> = « chemin macOS\nuid euid gid egid ppid\n ». */

void proc_publier(void)
{
    char f[64];
    snprintf(f, sizeof f, "/dev/shm/openmac.proc.%d", getpid());
    FILE *o = fopen(f, "w");
    if (!o) return;
    fprintf(o, "%s\n%u %u %u %u %u\n", g_exe_path, cred_uid(), cred_euid(), cred_gid(), cred_egid(), (unsigned)getppid());
    fclose(o);
}

bool proc_fiche(pid_t pid, struct procfiche *p)
{
    memset(p, 0, sizeof *p);
    p->pid = (uint32_t)pid;
    if (pid == 0 || pid == getpid()) {
        p->pid = (uint32_t)getpid();
        snprintf(p->path, sizeof p->path, "%s", g_exe_path);
        p->uid = cred_uid(); p->euid = cred_euid(); p->gid = cred_gid(); p->egid = cred_egid();
        p->ppid = (uint32_t)getppid();
        return true;
    }
    char f[64];
    snprintf(f, sizeof f, "/dev/shm/openmac.proc.%d", pid);
    FILE *i = fopen(f, "r");
    if (!i) return false;
    bool ok = fgets(p->path, sizeof p->path, i) &&
              fscanf(i, "%u %u %u %u %u", &p->uid, &p->euid, &p->gid, &p->egid, &p->ppid) == 5;
    fclose(i);
    p->path[strcspn(p->path, "\n")] = 0;
    return ok && kill(pid, 0) == 0;
}

/* proc_info(callnum, pid, flavor, arg, buffer, buffersize) pour un processus
 * openmac. Structures : <sys/proc_info.h> public. */
static void do_proc_info(struct sc *s)
{
    int call = (int)A(0), flavor = (int)A(2);
    pid_t pid = (pid_t)A(1);
    uint8_t *buf = PTR(4);
    size_t size = A(5);
    struct procfiche p;
    if (call == 1) { /* proc_listpids(genre = pid, valeur = variante) : programmes d'openmac seulement */
        pid_t v[2048];
        int n = activite_pids(v, 2048), k = 0;
        if (n > 2048) n = 2048;
        if (!buf) { s->rv = (n + 20) * 4; return; }
        for (int i = 0; i < n && (size_t)(k + 1) * 4 <= size; i++) {
            struct procfiche f;
            if (pid != 1 && !proc_fiche(v[i], &f)) continue;
            uint32_t x = (uint32_t)flavor;
            if ((pid == 2 && (uint32_t)getpgid(v[i]) != x) || (pid == 4 && f.euid != x) || (pid == 5 && f.uid != x) || (pid == 6 && f.ppid != x) || pid == 3) continue;
            memcpy(buf + 4 * k++, &v[i], 4);
        }
        s->rv = 4 * k;
        return;
    }
    if (call == 9) { /* proc_pid_rusage(pid, variante, tampon) */
        size_t n = proc_fiche(pid, &p) ? activite_rusage((pid_t)p.pid, flavor, buf) : 0;
        if (!n) s->err = flavor < 0 || flavor > 6 ? 22 : 3;
        return;
    }
    if (call == 2 && !proc_fiche(pid, &p)) { s->err = 3; return; } /* ESRCH */
    if (call != 2 && pid != 0 && pid != getpid()) { s->err = 3; return; }
    const char *base = strrchr(p.path, '/');
    base = base ? base + 1 : p.path;
    if (call == 2 && flavor == 17) { /* PROC_PIDUNIQIDENTIFIERINFO */
        if (size < 56) { s->err = 12; return; }
        memset(buf, 0, 56);
        uint64_t uniq = p.pid, puniq = p.ppid;
        memcpy(buf + 16, &uniq, 8);
        memcpy(buf + 24, &puniq, 8);
        int32_t idversion = 1; /* même valeur que dans le jeton d'audit */
        memcpy(buf + 32, &idversion, 4);
        s->rv = 56;
    } else if (call == 2 && flavor == 13) { /* PROC_PIDT_SHORTBSDINFO */
        if (size < 64) { s->err = 12; return; }
        memset(buf, 0, 64);
        uint32_t v[4] = {p.pid, p.ppid, (uint32_t)getpgid(pid ? pid : 0), 2 /* SRUN */};
        memcpy(buf, v, 16);
        strncpy((char *)buf + 16, base, 15);
        uint32_t ids[7] = {0, p.uid, p.gid, p.uid, p.gid, p.euid, p.egid};
        memcpy(buf + 32, ids, sizeof ids);
        s->rv = 64;
    } else if (call == 2 && flavor == 3) { /* PROC_PIDTBSDINFO : struct proc_bsdinfo */
        if (size < 136) { s->err = 12; return; }
        memset(buf, 0, 136);
        uint32_t v[11] = {0x10 /* PROC_FLAG_LP64 */, 2 /* SRUN */, 0, p.pid, p.ppid, p.euid, p.egid, p.uid, p.gid, p.euid, p.egid};
        memcpy(buf, v, sizeof v);
        strncpy((char *)buf + 48, base, 15);
        strncpy((char *)buf + 64, base, 31);
        uint32_t pgid = (uint32_t)getpgid(pid ? pid : 0);
        memcpy(buf + 100, &pgid, 4);
        activite_bsdinfo((pid_t)p.pid, buf);
        s->rv = 136;
    } else if (call == 2 && flavor == 4) { /* PROC_PIDTASKINFO */
        if (size < 96) { s->err = 12; return; }
        if (activite_taskinfo((pid_t)p.pid, buf)) s->rv = 96; else s->err = 3;
    } else if (call == 2 && flavor == 2) { /* PROC_PIDTASKALLINFO : proc_bsdinfo puis proc_taskinfo */
        if (size < 232) { s->err = 12; return; }
        struct sc t = *s;
        t.a[2] = 3;
        t.rv = t.err = 0;
        do_proc_info(&t);
        if (t.err || !activite_taskinfo((pid_t)p.pid, buf + 136)) s->err = 3; else s->rv = 232;
    } else if (call == 2 && flavor == 18) { /* PROC_PIDT_BSDINFOWITHUNIQID : proc_bsdinfo puis proc_uniqidentifierinfo */
        if (size < 192) { s->err = 12; return; }
        struct sc t = *s;
        t.a[2] = 3;
        do_proc_info(&t);
        t.a[2] = 17;
        t.a[4] += 136;
        t.a[5] = 56;
        if (!t.err) do_proc_info(&t);
        if (t.err) s->err = t.err; else s->rv = 192;
    } else if (call == 2 && flavor == 19) { /* PROC_PIDARCHINFO */
        if (size < 8) { s->err = 12; return; }
        int32_t v[2] = {0x01000007, 3};
        memcpy(buf, v, 8);
        s->rv = 8;
    } else if (call == 2 && flavor == 20) { /* PROC_PIDCOALITIONINFO : chaque programme forme son groupe */
        if (size < 40) { s->err = 12; return; }
        memset(buf, 0, 40);
        uint64_t c[2] = {p.pid, p.pid};
        memcpy(buf, c, 16);
        s->rv = 40;
    } else if (call == 2 && flavor == 11) { /* PROC_PIDPATHINFO */
        size_t n = strlen(p.path) + 1;
        if (size < n) { s->err = 12; return; }
        memcpy(buf, p.path, n);
        s->rv = (int64_t)n;
    } else if (call == 2 && flavor == 30) { /* PROC_PIDPLATFORMINFO */
        if (size < 4) { s->err = 12; return; }
        uint32_t macos = 1;
        memcpy(buf, &macos, 4);
        s->rv = 4;
    } else if (call == 5 && flavor == 2) { /* PROC_SELFSET_THREADNAME (pthread_setname_np) */
        if (size > 63) { s->err = 63; return; } /* ENAMETOOLONG */
        s->rv = 0; /* le nom est gardé par libpthread */
    } else if (call == 8) { /* proc_dirtycontrol : 1 suivre, 2 travail en cours ou non, 3 état, 4 ne plus suivre */
        /* drapeaux d'un démon (memorystatus_dirty_*) : sert à launchd pour arrêter sans perte ; ici, seulement retenus */
        static _Atomic uint32_t suivi; /* 1 suivi, 2 arrêt permis au repos, 4 travail en cours */
        uint32_t arg = (uint32_t)A(3);
        if (flavor == 1) suivi = (suivi & 4) | (arg & 1) | (arg & 2);
        else if (flavor == 2) { if (arg) suivi |= 4; else suivi &= ~4u; }
        else if (flavor == 3) { s->rv = suivi; return; }
        else if (flavor == 4) suivi &= 4;
        else { s->err = 22; return; }
        s->rv = 0;
    } else {
        if (getenv("OPENMAC_PILE_SURF")) log_apple_backtrace("proc_info");
        LOG(1, "proc_info : appel %d variante %d non géré (pid %d)\n", call, flavor, pid);
        s->err = 45; /* ENOTSUP */
    }
}

/* CS_VALID, CS_SIGNED ; CS_PLATFORM_BINARY pour les programmes du système
 * (volume Système, en lecture seule), jamais pour une application ajoutée. */
static uint32_t cs_status(const char *path)
{
    static const char *const sys[] = {"/System/", "/usr/bin/", "/usr/libexec/", "/usr/sbin/", "/bin/", "/sbin/"};
    uint32_t f = 0x20000001;
    for (size_t i = 0; i < sizeof sys / sizeof *sys; i++)
        if (!strncmp(path, sys[i], strlen(sys[i])) && !strstr(path, "/../")) f |= 0x04000000;
    return f;
}

/* OPENMAC_DROITS=nom,… : autorisations (booléennes, vraies) déclarées pour un
 * programme à nous, non signé ; blocs XML et DER comme dans une signature. */
static void droits_declares(void)
{
    const char *l = getenv("OPENMAC_DROITS");
    if (!l || !*l || g_ent_xml || strlen(l) > 1000) return;
    static uint8_t xml[8192], der[2048];
    uint8_t ent[1800];
    size_t n = 0;
    int x = 8 + snprintf((char *)xml + 8, sizeof xml - 8, "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n<plist version=\"1.0\"><dict>");
    while (*l) {
        size_t k = strcspn(l, ",");
        if (k && k < 100 && n + k + 7 <= sizeof ent) {
            x += snprintf((char *)xml + x, sizeof xml - (size_t)x, "<key>%.*s</key><true/>", (int)k, l);
            ent[n++] = 0x30; ent[n++] = (uint8_t)(k + 5);          /* SEQUENCE { */
            ent[n++] = 0x0c; ent[n++] = (uint8_t)k;                /*   UTF8String */
            memcpy(ent + n, l, k); n += k;
            ent[n++] = 1; ent[n++] = 1; ent[n++] = 0xff;           /*   BOOLEAN vrai } */
        }
        l += k + (l[k] == ',');
    }
    x += snprintf((char *)xml + x, sizeof xml - (size_t)x, "</dict></plist>");
    size_t d = 8, tot = n + 7; /* INTEGER 1 (3 octets) puis [16] long sur 2 octets */
    der[d++] = 0x70; der[d++] = 0x82; der[d++] = (uint8_t)(tot >> 8); der[d++] = (uint8_t)tot;
    der[d++] = 2; der[d++] = 1; der[d++] = 1;
    der[d++] = 0xb0; der[d++] = 0x82; der[d++] = (uint8_t)(n >> 8); der[d++] = (uint8_t)n;
    memcpy(der + d, ent, n); d += n;
    uint32_t h[4] = {__builtin_bswap32(0xfade7171u), __builtin_bswap32((uint32_t)x), __builtin_bswap32(0xfade7172u), __builtin_bswap32((uint32_t)d)};
    memcpy(xml, h, 8);
    memcpy(der, h + 2, 8);
    g_ent_xml = xml; g_ent_xml_len = (uint32_t)x;
    g_ent_der = der; g_ent_der_len = (uint32_t)d;
}

/* Éléments de la signature du programme, par opération csops (NULL : absent) */
static const uint8_t *cs_bloc(int op, uint32_t *len)
{
    switch (op) {
    case 5: *len = g_cdhash_len; return g_cdhash;       /* CS_OPS_CDHASH */
    case 7: *len = g_ent_xml_len; return g_ent_xml;     /* CS_OPS_ENTITLEMENTS_BLOB */
    case 11: *len = g_cs_id_len; return g_cs_id;        /* CS_OPS_IDENTITY */
    case 14: *len = g_cs_team_len; return g_cs_team;    /* CS_OPS_TEAMID */
    case 16: *len = g_ent_der_len; return g_ent_der;    /* CS_OPS_DER_ENTITLEMENTS_BLOB */
    }
    return NULL;
}
/* … publiés pour csops des autres processus (WindowServer, tccd, containermanagerd…) */
void ent_publier(void)
{
    static const int ops[] = {5, 7, 11, 14, 16};
    droits_declares();
    for (size_t i = 0; i < sizeof ops / sizeof *ops; i++) {
        char f[64];
        uint32_t len = 0;
        const uint8_t *b = cs_bloc(ops[i], &len);
        snprintf(f, sizeof f, "/dev/shm/openmac.ent%d.%d", ops[i], getpid());
        unlink(f); /* execve : ceux de l'ancien programme */
        int fd = b ? open(f, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600) : -1;
        if (fd < 0) continue;
        if (write(fd, b, len) < 0) {}
        close(fd);
    }
}

static uint8_t *ent_publies(pid_t pid, int op, uint32_t *len)
{
    char f[64];
    struct stat st;
    snprintf(f, sizeof f, "/dev/shm/openmac.ent%d.%d", op, pid);
    int fd = open(f, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return NULL;
    uint8_t *b = NULL;
    if (!fstat(fd, &st) && st.st_size > 0 && (b = malloc((size_t)st.st_size)) && read(fd, b, (size_t)st.st_size) != st.st_size) { free(b); b = NULL; }
    close(fd);
    *len = b ? (uint32_t)st.st_size : 0;
    return b;
}

void bsd_syscall(int num, struct sc *s)
{
    if (creds_syscall(num, s) || proc_syscall(num, s) || net_syscall(num, s)) return;
    char hb[PATH_MAX], hb2[PATH_MAX];
    int pa = path_arg(num);
    if (pa >= 0 && s->a[pa])
        LOG(2, "      chemin : %s\n", (const char *)s->a[pa]);
    switch (num) {
    case 1:
        if (A(0)) log_apple_backtrace("exit");
        syscall(SYS_exit_group, (int)A(0));
        break;
    case 3: case 396: SYS(read((int)A(0), PTR(1), A(2))); break;
    case 4: case 397:
        if (net_sans_sigpipe((int)A(0))) SYS(send((int)A(0), PTR(1), A(2), MSG_NOSIGNAL));
        else SYS(write((int)A(0), PTR(1), A(2)));
        break;
    case 5: case 398:
        if (A(0) < 4096) { s->err = 14; break; } /* EFAULT, comme XNU (TextEdit et Mots de passe le font) */
        if (!strcmp(STR(0), "/dev/fsevents")) { SYS(eventfd(0, 0)); break; } /* jamais lisible : aucun événement */
        SYS(open(path_to_host(STR(0), hb, sizeof hb), oflags_to_linux((int)A(1)), (mode_t)A(2)));
        break;
    case 463: case 464:
        SYS(openat(atfd_to_linux((int)A(0)), path_to_host(STR(1), hb, sizeof hb),
                   oflags_to_linux((int)A(2)), (mode_t)A(3)));
        break;
    case 266: case 267: { /* shm_open(nom, drapeaux, mode) / shm_unlink(nom) : mémoire partagée POSIX,
                           * fichier de /dev/shm (de l'hôte, visible de tous les processus openmac) */
        char shm[300] = "/dev/shm/openmac.";
        size_t o = strlen(shm);
        for (const char *p = STR(0); *p && o < sizeof shm - 1; p++) shm[o++] = *p == '/' ? '_' : *p;
        shm[o] = 0;
        if (num == 266) SYS(open(shm, oflags_to_linux((int)A(1)) | O_CLOEXEC, (mode_t)A(2)));
        else SYS(unlink(shm));
        LOG(1, "%s(%s) -> %ld\n", num == 266 ? "shm_open" : "shm_unlink", STR(0), (long)s->rv);
        break;
    }
    case 60: s->rv = umask((mode_t)A(0) & 0777); break;
    case 6: case 399: net_ferme((int)A(0)); kq_fd_ferme((int)A(0)); SYS(close((int)A(0))); break;
    case 20: s->rv = getpid(); break;
    case 39: s->rv = g_enfant ? getppid() : 1; break; /* lancé par launchd, comme sur un Mac */
    case 33: SYS(access(path_to_host(STR(0), hb, sizeof hb), (int)A(1))); break;
    case 466: SYS(faccessat(atfd_to_linux((int)A(0)), path_to_host(STR(1), hb, sizeof hb), (int)A(2), 0)); break;
    case 41: SYS(dup((int)A(0))); break;
    case 90: if (A(0) != A(1)) { net_ferme((int)A(1)); kq_fd_ferme((int)A(1)); } SYS(dup2((int)A(0), (int)A(1))); break;
    case 42: {
        int fds[2];
        if (pipe(fds)) { s->err = errno_to_darwin(errno); break; }
        s->rv = fds[0]; s->rv2 = fds[1]; s->set_rdx = true;
        break;
    }
    case 53: break; /* sigaltstack */
    case 54: do_ioctl(s); break;
    case 58:
        SYS(readlink(path_to_host(STR(0), hb, sizeof hb), PTR(1), A(2)));
        break;
    case 473:
        SYS(readlinkat(atfd_to_linux((int)A(0)), path_to_host(STR(1), hb, sizeof hb), PTR(2), A(3)));
        break;
    case 73: SYS(munmap(PTR(0), A(1))); break;
    case 74: SYS(mprotect(PTR(0), A(1), (int)A(2) & 7)); break;
    case 75: break; /* madvise : simple conseil */
    case 92: case 406: do_fcntl(s); break;
    case 95: SYS(fsync((int)A(0))); break;
    case 116: { /* gettimeofday(tv, tz, mach_time) : le 3e argument reçoit le
                 * temps Mach du même instant (utilisé par mach_get_times). */
        struct timeval tv;
        struct timespec raw;
        gettimeofday(&tv, NULL);
        clock_gettime(CLOCK_MONOTONIC_RAW, &raw);
        if (A(0)) memcpy(PTR(0), &tv, sizeof tv);
        if (A(2)) *(uint64_t *)PTR(2) = (uint64_t)raw.tv_sec * 1000000000ull + (uint64_t)raw.tv_nsec;
        break;
    }
    case 117: SYS(getrusage((int)A(0) == -1 ? RUSAGE_CHILDREN : RUSAGE_SELF, PTR(1))); break;
    case 120: case 411: SYS(readv((int)A(0), PTR(1), (int)A(2))); break;
    case 121: case 412:
        if (net_sans_sigpipe((int)A(0))) {
            struct msghdr m = {.msg_iov = PTR(1), .msg_iovlen = A(2)};
            SYS(sendmsg((int)A(0), &m, MSG_NOSIGNAL));
        } else SYS(writev((int)A(0), PTR(1), (int)A(2)));
        break;
    case 153: case 414: SYS(pread((int)A(0), PTR(1), A(2), (off_t)A(3))); break;
    case 169: case 170: { /* csops(pid, op, tampon, taille[, jeton]) : processus non
                           * contraint ; entitlements lus dans la signature de
                           * l'exécutable (CS_OPS_ENTITLEMENTS_BLOB 7, _DER 16), copiés
                           * comme csops_copy_token (XNU kern_proc.c) */
        int op = (int)A(1);
        pid_t cp = (pid_t)A(0);
        struct procfiche pf;
        if (!proc_fiche(cp, &pf)) { s->err = ESRCH; break; }
        if (op == 0 && A(2) && A(3) >= 4) { *(uint32_t *)PTR(2) = cs_status(pf.path); break; }
        if (op == 5) {
            uint32_t len = 0;
            uint8_t *lu = NULL;
            const uint8_t *h = cp && cp != getpid() ? (lu = ent_publies(cp, 5, &len)) : cs_bloc(5, &len);
            if (!h || len != 20) s->err = EINVAL;
            else if (A(3) != 20) s->err = EINVAL;
            else memcpy(PTR(2), h, 20);
            free(lu);
            break;
        }
        if (op == 6) { /* CS_OPS_PIDOFFSET : place du code du bon processeur dans le fichier ; sert à vérifier un client (securityd) */
            if (A(3) != 8) { s->err = EINVAL; break; }
            int fd = open(path_to_host(pf.path, hb, sizeof hb), O_RDONLY | O_CLOEXEC);
            uint64_t o = fd >= 0 ? tranche_x86(fd) : (uint64_t)-1;
            if (fd >= 0) close(fd);
            if (o == (uint64_t)-1) s->err = EINVAL; else memcpy(PTR(2), &o, 8);
            break;
        }
        if (op == 7 || op == 11 || op == 14 || op == 16) {
            uint32_t len = 0;
            const uint8_t *blob = cs_bloc(op, &len);
            uint8_t zero[8] = {0}, *lu = NULL;
            if (cp && cp != getpid()) blob = lu = ent_publies(cp, op, &len); /* ceux du processus demandé */
            if (A(3) < 8) { s->err = ERANGE; break; }
            if (!blob && (op == 11 || op == 14)) { s->err = ENOENT; break; }
            if (!blob) { memcpy(PTR(2), zero, 8); break; }
            if (A(3) < len) {
                free(lu);
                uint32_t be = __builtin_bswap32(len);
                memcpy(PTR(2), zero, 8);
                memcpy((uint8_t *)PTR(2) + 4, &be, 4);
                s->err = ERANGE;
                break;
            }
            memcpy(PTR(2), blob, len);
            free(lu);
            break;
        }
        s->err = EINVAL;
        break;
    }
    case 194: { /* getrlimit */
        int r = rlimit_to_linux((int)A(0));
        struct rlimit rl;
        if (r < 0 || getrlimit(r, &rl)) { s->err = EINVAL; break; }
        uint64_t *o = PTR(1);
        o[0] = rl.rlim_cur == RLIM_INFINITY ? INT64_MAX : rl.rlim_cur;
        o[1] = rl.rlim_max == RLIM_INFINITY ? INT64_MAX : rl.rlim_max;
        break;
    }
    case 195: break; /* setrlimit : ignoré */
    case 197: { /* mmap */
        int fl = mmap_flags_to_linux((int)A(3));
        int fd = (fl & MAP_ANONYMOUS) ? -1 : (int)A(4);
        void *r = mmap(PTR(0), A(1), (int)A(2) & 7, fl, fd, (off_t)A(5));
        if (r == MAP_FAILED) s->err = errno_to_darwin(errno);
        else s->rv = (int64_t)r;
        break;
    }
    case 199: SYS(lseek((int)A(0), (off_t)A(1), (int)A(2))); break;
    case 201: SYS(ftruncate((int)A(0), (off_t)A(1))); break;
    case 202: sysctl_mib(s); break;
    case 274: sysctl_byname(s); break;
    case 286: s->err = 3; break; /* gettid (identité par thread) : ESRCH = aucune */
    case 294: /* shared_region_check_np : -1 ou NULL = simple test de présence */
        if (A(0) && A(0) != (uint64_t)-1)
            *(uint64_t *)PTR(0) = g_dsc_base;
        break;
    case 327: s->rv = 0; break; /* issetugid */
    case 338: do_fstatat(s, AT_FDCWD, STR(0), PTR(1), 0); break;
    case 340: do_fstatat(s, AT_FDCWD, STR(0), PTR(1), AT_SYMLINK_NOFOLLOW); break;
    case 341: case 342: /* stat64_extended, lstat64_extended(chemin, stat, ACL, &taille) : pas d'ACL */
        do_fstatat(s, AT_FDCWD, STR(0), PTR(1), num == 342 ? AT_SYMLINK_NOFOLLOW : 0);
        if (!s->err && A(3)) *(uint64_t *)PTR(3) = 0;
        break;
    case 339: case 343: { /* fstat64, fstat64_extended(fd, stat, ACL, &taille) : pas d'ACL */
        if (num == 343 && A(3)) *(uint64_t *)PTR(3) = 0;
        struct stat st;
        if (fstat((int)A(0), &st)) { s->err = errno_to_darwin(errno); break; }
        stat_to_darwin(&st, PTR(1));
        if (S_ISDIR(st.st_mode) || S_ISREG(st.st_mode)) ((struct dstat64 *)PTR(1))->flags = mac_flags((int)A(0), NULL);
        break;
    }
    case 470:
        do_fstatat(s, atfd_to_linux((int)A(0)), STR(1), PTR(2), (A(3) & 0x20) ? AT_SYMLINK_NOFOLLOW : 0);
        break;
    case 372: s->rv = syscall(SYS_gettid); break; /* thread_selfid */
    case 446: break; /* proc_rlimit_control */
    case 336: do_proc_info(s); break;
    case 538: case 539: { /* task_inspect_for_pid / task_read_for_pid(tâche, pid, *port) : même port que task_for_pid */
        uint32_t t = (int)A(1) == getpid() ? PORT_TASK : pont_alive((uint32_t)A(1)) ? ipc_pont_proxy((uint32_t)A(1), PORT_TASK) : 0;
        if (!t) { s->err = 3; break; }
        memcpy(PTR(2), &t, 4);
        break;
    }
    case 453: { /* memorystatus_get_level(*niveau) : mémoire disponible, en pour cent */
        uint32_t n = activite_memoire_libre();
        memcpy(PTR(0), &n, 4);
        break;
    }
    case 545: { /* proc_info_extended_id(appel, pid, variante, drapeaux, ext_id, arg, tampon, taille) */
        struct sc t = *s;
        t.a[0] = s->a[0]; t.a[1] = s->a[1]; t.a[2] = s->a[2];
        t.a[3] = s->a[5]; t.a[4] = s->a[6]; t.a[5] = s->a[7];
        do_proc_info(&t);
        s->rv = t.rv; s->err = t.err;
        break;
    }
    case 486: /* guarded_pwrite_np(fd, garde, tampon, taille, position) */
        SYS(pwrite((int)A(0), PTR(2), A(3), (off_t)A(4))); break;
    case 442: /* guarded_close_np(fd, garde) */
        net_ferme((int)A(0)); kq_fd_ferme((int)A(0));
        SYS(close((int)A(0))); break;
    case 441: /* guarded_open_np(chemin, garde, drapeaux de garde, drapeaux, mode) : garde ignorée */
        SYS(open(path_to_host(STR(0), hb, sizeof hb), oflags_to_linux((int)A(3)), (mode_t)A(4))); break;
    case 484: /* guarded_open_dprotected_np(chemin, garde, drapeaux de garde, drapeaux, classe, dp, mode) */
        SYS(open(path_to_host(STR(0), hb, sizeof hb), oflags_to_linux((int)A(3)), (mode_t)A(6))); break;
    case 216: /* open_dprotected_np(chemin, drapeaux, classe, drapeaux dp, mode) : classe ignorée */
        SYS(open(path_to_host(STR(0), hb, sizeof hb), oflags_to_linux((int)A(1)), (mode_t)A(4))); break;
    case 344: do_getdirentries64(s); break;
    case 203: case 204: /* mlock / munlock : verrouillage tenté, jamais bloquant
                         * (limite RLIMIT_MEMLOCK de Linux : simple optimisation) */
        if (num == 203) { if (mlock(PTR(0), A(1))) LOG(2, "mlock(%#lx, %lu) : %s (ignoré)\n", A(0), A(1), strerror(errno)); }
        else munlock(PTR(0), A(1));
        s->rv = 0;
        break;
    case 324: case 325: s->rv = 0; break; /* mlockall / munlockall : acceptés */
    /* EventLink (eventlink.c) : rendent (compteur << 8) | code, jamais d'erreur BSD */
    case 496: s->rv = (int64_t)eventlink_signal((uint32_t)A(0), A(1)); break;
    case 497: /* wait_until(port, attendu, échéance, horloge, option) */
        s->rv = (int64_t)eventlink_wait_until((uint32_t)A(0), A(1), A(4), A(3), A(2)); break;
    case 498: /* signal_wait_until(port, attendu, nombre, échéance, horloge, option) */
        s->rv = (int64_t)eventlink_signal_wait_until((uint32_t)A(0), A(1), A(2), A(5), A(4), A(3)); break;
    case 461: do_getattrlistbulk(s); break;
    case 220: do_getattrlist(s, -1, path_to_host(STR(0), hb, sizeof hb)); break;
    case 228: do_getattrlist(s, (int)A(0), NULL); break; /* fgetattrlist */
    case 345: case 346: { /* statfs64, fstatfs64 */
        /* un seul volume (« / ») : pas de volumes séparés Preboot, VM, Data…
         * (CarbonCore s'arrête s'il voit deux volumes au même numéro) */
        /* sauf le volume Données (« /System/Volumes/Data ») : c'est ici le même que « / »
         * (CacheDelete s'arrête s'il ne peut pas l'interroger) */
        bool data = num == 345 && !strncmp(STR(0), "/System/Volumes/Data", 20) && (!STR(0)[20] || STR(0)[20] == '/');
        if (num == 345 && !data && !strncmp(STR(0), "/System/Volumes/", 16) && STR(0)[16]) { s->err = 2; break; }
        struct statfs st;
        int r = num == 345 ? statfs(path_to_host(data ? "/" : STR(0), hb, sizeof hb), &st) : fstatfs((int)A(0), &st);
        if (r) { s->err = errno_to_darwin(errno); break; }
        statfs_to_darwin(&st, "/", PTR(1));
        break;
    }
    case 347: { /* getfsstat64(buf, size, flags) : un seul volume, « / » */
        if (!A(0)) { s->rv = 1; break; }
        if (A(1) < 2168) { s->rv = 0; break; }
        struct statfs st;
        statfs("/", &st);
        statfs_to_darwin(&st, "/", PTR(0));
        s->rv = 1;
        break;
    }
    case 366: bsdthread_register(s); break;
    case 360: bsdthread_create(s); break;
    case 361: bsdthread_terminate(s); break;
    case 367: break; /* workq_open */
    case 368: workq_kernreturn(s); break;
    case 478: break; /* bsdthread_ctl (QoS, priorités) : accepté sans effet */
    case 362: do_kqueue(s); break;
    case 363: case 369: case 374: do_kevent(num, s); break;
    case 334: case 423: s->err = semwait_signal(s); break; /* __semwait_signal(_nocancel) */
    case 331: break; /* __disable_threadsignal */
    case 375: do_kevent_id(s); break;
    case 530: do_workloop_ctl(s); break; /* kqueue_workloop_ctl */
    case 483: /* csrctl(op, buf, taille) : protection SIP, configurée comme le
               * Hackintosh de l'utilisateur (csr-active-config 0x0A43, exigé
               * par le pilote NVIDIA NullMoth) */
        if (A(0) == 0) {                         /* CSR_SYSCALL_CHECK(masque) */
            uint32_t mask = A(1) ? *(uint32_t *)A(1) : 0;
            if (mask & ~0xa43u) s->err = 1;      /* EPERM : protection active */
        } else if (A(0) == 1 && A(1)) {          /* CSR_SYSCALL_GET_ACTIVE_CONFIG */
            *(uint32_t *)A(1) = 0xa43;
        } else {
            s->err = 22;
        }
        break;
    case 15: { /* chmod : réel pour les dossiers personnels (un fichier de Linux enregistré par macOS garde ses droits),
                * ignoré ailleurs (droits du système émulés) */
        const char *h = path_to_host(STR(0), hb, sizeof hb);
        if (dans_users(h)) SYS(chmod(h, A(1) & 07777));
        break;
    }
    case 16: break; /* chown : propriétaires émulés */
    case 322: { /* iopolicysys(1 lire / 2 régler, {portée, type, politique}) : mémorisé, sans effet */
        static int proc_pol[32];
        static __thread int th_pol[32];
        int32_t *p = PTR(1);
        if (p[1] < 0 || p[1] >= 32) { s->err = 22; break; }
        int *pol = p[0] == 1 ? th_pol : proc_pol;
        if (A(0) == 1) p[2] = pol[p[1]] ? pol[p[1]] : proc_pol[p[1]];
        else if (A(0) == 2) pol[p[1]] = p[2];
        else s->err = 22;
        break;
    }
    case 499: { /* work_interval_ctl(op, id, arg, len) : intervalles de travail
                 * (indications d'ordonnancement) ; acceptés sans effet. */
        static uint64_t next_wi = 1;
        if (A(0) == 4 && A(2) && A(3) >= 16) { /* CREATE2 : {id, port, flags} */
            uint8_t *p = (uint8_t *)A(2);
            uint64_t id = __atomic_fetch_add(&next_wi, 1, __ATOMIC_RELAXED);
            uint32_t port = ipc_kobject_new(KOBJ_VOUCHER);
            memcpy(p, &id, 8);
            memcpy(p + 8, &port, 4);
        }
        break;
    }
    case 50: break;                     /* setlogin : accepté sans effet */
    case 381: { /* __mac_syscall(politique, appel, arg) : politiques MAC (Sandbox, AMFI...) */
        const char *pol = STR(0);
        if (!strcmp(pol, "Sandbox")) {
            /* Bac à sable accepté sans effet : toute vérification autorise. */
            LOG(2, "__mac_syscall Sandbox %d : accepté\n", (int)A(1));
            uint64_t *sb = PTR(2);
            /* 5 : délivrer un jeton {classe, type, chemin ou nom, options, jeton*} ;
             * 6 : le consommer {jeton, taille, poignée*}. Sans jeton écrit,
             * l'appelant lirait une mémoire non initialisée. */
            if (A(1) == 5 && sb && sb[4])
                snprintf((char *)sb[4], 1024, "6f70656e6d6163;00;00000000;00000000;00000000;%s;%s", sb[0] ? (const char *)sb[0] : "",
                         sb[1] == 0 && sb[2] ? (const char *)sb[2] : "");
            if (A(1) == 6 && sb && sb[2]) *(uint64_t *)sb[2] = 1;
            break;
        }
        if (!strcmp(pol, "AMFI") && A(1) == 90) {
            /* amfi_check_dyld_policy_self(in, &out) : arg = {in, out*}. On
             * autorise tout à dyld (variables DYLD_*, insertion de
             * bibliothèques, interposition), comme un système sans SIP. */
            const uint64_t *arg = (const uint64_t *)A(2);
            LOG(2, "AMFI 90 : arg {%#lx, %#lx}\n", arg[0], arg[1]);
            if (arg[1]) *(uint64_t *)arg[1] = 0xff;
            break;
        }
        if (!strcmp(pol, "AMFI") && A(1) == 102) break; /* contraintes de lancement : respectées (résultat 0 = AICMR_MATCH) */
        if (!strcmp(pol, "Quarantine")) {
            /* quarantaine des fichiers téléchargés : sans objet ici, accepté */
            LOG(2, "__mac_syscall Quarantine %d : accepté\n", (int)A(1));
            break;
        }
        LOG(1, "__mac_syscall %s %d : non géré\n", pol, (int)A(1));
        s->err = 78; /* ENOSYS */
        break;
    }
    case 301: case 302: case 303: case 304: case 305: case 306: case 307: case 308: case 309:
    case 312: case 297: case 298: psynch_syscall(num, s); break; /* psynch (ksyn/) */
    case 0: /* syscall(numéro, ...) indirect : seul kdebug_trace (180) est attendu */
        if (A(0) == 180) break;
        LOG(1, "appel indirect %ld non géré\n", A(0));
        s->err = 78;
        break;
    case 353: *(uint32_t *)PTR(0) = getuid(); break; /* getauid */
    case 357: { /* getaudit_addr(struct auditinfo_addr *, length) : session d'audit
                 * de l'utilisateur (asid 100000, comme le jeton d'audit), avec
                 * accès graphique, terminal et console. */
        if (A(1) < 48) { s->err = 22; break; }
        uint8_t *ai = PTR(0);
        memset(ai, 0, 48);
        uint32_t auid = getuid(), type = 4 /* AU_IPv4 */, asid = 100000;
        uint64_t flags = 0x10 | 0x20 | 0x2000 | 0x4000;
        memcpy(ai, &auid, 4);
        memcpy(ai + 16, &type, 4);
        memcpy(ai + 36, &asid, 4);
        memcpy(ai + 40, &flags, 8);
        break;
    }
    case 427: { /* fsgetpath(buf, size, fsid*, objid) */
        const char *p = fsid_lookup(A(3));
        if (!p) { s->err = 2; break; }
        size_t n = strlen(p) + 1;
        if (n > A(1)) { s->err = 63; break; } /* ENAMETOOLONG */
        memcpy(PTR(0), p, n);
        s->rv = (int64_t)n;
        break;
    }
    case 500: { /* getentropy */
        ssize_t r = getrandom(PTR(0), A(1), 0);
        if (r != (ssize_t)A(1)) s->err = 5;
        break;
    }
    case 515: do_ulock_wait(s); break;
    case 516: do_ulock_wake(s); break;
    case 544: do_ulock_wait2(s); break;
    case 520: case 521: { /* terminate/abort_with_payload */
        const char *why = (const char *)(num == 521 ? A(4) : A(5));
        fprintf(stderr, "[openmac] le processus macOS s'arrête : %s\n", why ? why : "(sans raison)");
        log_apple_backtrace("abort");
        syscall(SYS_exit_group, 134);
        break;
    }
    case 12: SYS(chdir(path_to_host(STR(0), hb, sizeof hb))); break;
    case 13: SYS(fchdir((int)A(0))); break;
    case 65: case 405: { /* msync : MS_SYNC vaut 0x10 chez Apple ; adresse ramenée au début de page, comme XNU */
        uint64_t d = A(0) & 0xfff;
        SYS(msync((void *)(A(0) - d), A(1) + d, (A(2) & 3) | (A(2) & 0x10 ? MS_SYNC : 0)));
        break;
    }
    case 9: SYS(link(path_to_host(STR(0), hb, sizeof hb), path_to_host(STR(1), hb2, sizeof hb2))); break;
    case 485: SYS(write((int)A(0), PTR(2), A(3))); break;                     /* guarded_write_np(fd, garde, …) */
    case 487: SYS(writev((int)A(0), PTR(2), (int)A(3))); break;               /* guarded_writev_np */
    case 494: s->err = 3; break; /* persona : aucun processus n'en a (ESRCH) */
    case 242: s->err = 25; break; /* fsctl : commandes propres à APFS, refusées (ENOTTY) */
    case 348: case 349: { /* __pthread_chdir(chemin), __pthread_fchdir(fd) : dossier courant propre au fil (index de Spotlight).
                          * fd -1 : retour à celui du processus. */
        static __thread int processus = -1; /* dossier du processus, gardé tant que le fil a le sien */
        if (num == 349 && (int)A(0) == -1) {
            if (processus >= 0) { SYS(fchdir(processus)); close(processus); processus = -1; }
            else s->err = EINVAL;
            break;
        }
        if (processus < 0) {
            int p = open(".", O_PATH | O_DIRECTORY | O_CLOEXEC);
            if (syscall(SYS_unshare, 0x200 /* CLONE_FS */)) { if (p >= 0) close(p); s->err = EINVAL; break; }
            processus = p;
        }
        if (num == 348) SYS(chdir(path_to_host(STR(0), hb, sizeof hb)));
        else SYS(fchdir((int)A(0)));
        break;
    }
    case 136: SYS(mkdir(path_to_host(STR(0), hb, sizeof hb), (mode_t)A(1))); break;
    case 475: /* mkdirat(dirfd, chemin, mode) */
        SYS(mkdirat(atfd_to_linux((int)A(0)), path_to_host(STR(1), hb, sizeof hb), (mode_t)A(2))); break;
    case 10: SYS(unlink(path_to_host(STR(0), hb, sizeof hb))); break;
    case 128: SYS(rename_mac(AT_FDCWD, path_to_host(STR(0), hb, sizeof hb), AT_FDCWD, path_to_host(STR(1), hb2, sizeof hb2), 0)); break;
    case 284: { /* access_extended(descripteurs, taille, résultats, uid) : accessx_np */
        const struct { uint32_t nom; int32_t droits, r[2]; } *d = PTR(0);
        const char *nom = NULL;
        size_t n = A(1) / sizeof *d;
        for (size_t i = 0; i < n; i++) {
            if (d[i].nom) {
                if (d[i].nom >= A(1)) { s->err = 22; break; }
                nom = (const char *)PTR(0) + d[i].nom;
                if (d[i].nom / sizeof *d < n) n = d[i].nom / sizeof *d; /* les noms suivent les descripteurs */
            }
            if (!nom) { s->err = 22; break; }
            int f = d[i].droits, m = f & 7; /* R_OK 4, W_OK 2, X_OK 1 ; droits étendus à partir du bit 9 */
            if (f & (1 << 9 | 1 << 14 | 1 << 16 | 1 << 18)) m |= R_OK;
            if (f & (1 << 10 | 1 << 12 | 1 << 13 | 1 << 15 | 1 << 17 | 1 << 19)) m |= W_OK;
            if (f & 1 << 11) m |= X_OK;
            ((int32_t *)PTR(2))[i] = access(path_to_host(nom, hb, sizeof hb), m) ? errno_to_darwin(errno) : 0;
        }
        break;
    }
    case 226: SYS(unlink(path_to_host(STR(0), hb, sizeof hb))); break; /* delete */
    case 137: SYS(rmdir(path_to_host(STR(0), hb, sizeof hb))); break;
    case 57: SYS(symlink(STR(0), path_to_host(STR(1), hb, sizeof hb))); break;
    case 465: /* renameat(fd, de, fd, vers) */
        SYS(rename_mac(atfd_to_linux((int)A(0)), path_to_host(STR(1), hb, sizeof hb), atfd_to_linux((int)A(2)),
                     path_to_host(STR(3), hb2, sizeof hb2), 0)); break;
    case 488: { /* renameatx_np(..., drapeaux) : RENAME_SWAP 2, RENAME_EXCL 4 */
        unsigned f = ((A(4) & 2) ? RENAME_EXCHANGE : 0) | ((A(4) & 4) ? RENAME_NOREPLACE : 0);
        SYS(rename_mac(atfd_to_linux((int)A(0)), path_to_host(STR(1), hb, sizeof hb), atfd_to_linux((int)A(2)),
                      path_to_host(STR(3), hb2, sizeof hb2), f));
        break;
    }
    case 471: /* linkat */
        SYS(linkat(atfd_to_linux((int)A(0)), path_to_host(STR(1), hb, sizeof hb), atfd_to_linux((int)A(2)),
                   path_to_host(STR(3), hb2, sizeof hb2), (A(4) & 0x40) ? AT_SYMLINK_FOLLOW : 0)); break;
    case 472: /* unlinkat(fd, chemin, drapeaux) : AT_REMOVEDIR 0x80 */
        SYS(unlinkat(atfd_to_linux((int)A(0)), path_to_host(STR(1), hb, sizeof hb), (A(2) & 0x80) ? AT_REMOVEDIR : 0)); break;
    case 124: SYS(fchmod((int)A(0), A(1) & 07777)); break;
    case 282: SYS(chmod(path_to_host(STR(0), hb, sizeof hb), A(3) & 07777)); break; /* chmod_extended : sans ACL */
    case 283: SYS(fchmod((int)A(0), A(3) & 07777)); break;
    case 467: SYS(fchmodat(atfd_to_linux((int)A(0)), path_to_host(STR(1), hb, sizeof hb), A(2) & 07777, 0)); break;
    case 34: case 35: { /* chflags, fchflags ; refus ignoré (fichier du système) */
        uint32_t v = (uint32_t)A(1);
        if (num == 34) setxattr(path_to_host(STR(0), hb, sizeof hb), "user.openmac.flags", &v, 4, 0);
        else fsetxattr((int)A(0), "user.openmac.flags", &v, 4, 0);
        break;
    }
    case 123: case 468: break; /* fchown, fchownat : sans effet */
    case 221: { /* setattrlist(chemin, liste, tampon, taille, options) */
        const char *h = path_to_host(STR(0), hb, sizeof hb);
        if (dans_users(h)) regler_attributs(AT_FDCWD, h, PTR(1), PTR(2), A(3));
        break;
    }
    case 229: regler_attributs((int)A(0), NULL, PTR(1), PTR(2), A(3)); break; /* fsetattrlist */
    case 524: { /* setattrlistat(fd, chemin, liste, tampon, taille, options) */
        const char *h = path_to_host(STR(1), hb, sizeof hb);
        if (dans_users(h)) regler_attributs(AT_FDCWD, h, PTR(2), PTR(3), A(4));
        break;
    }
    case 131: SYS(flock((int)A(0), (int)A(1))); break;
    case 187: SYS(fdatasync((int)A(0))); break;
    case 154: case 415: SYS(pwrite((int)A(0), PTR(1), A(2), (off_t)A(3))); break;
    case 200: SYS(truncate(path_to_host(STR(0), hb, sizeof hb), (off_t)A(1))); break;
    case 138: case 139: { /* utimes, futimes : timeval Darwin {i64 s, i32 µs} */
        struct timespec ts[2] = {{0, UTIME_NOW}, {0, UTIME_NOW}};
        const int64_t *tv = PTR(1);
        for (int i = 0; tv && i < 2; i++) { ts[i].tv_sec = tv[2 * i]; ts[i].tv_nsec = (int32_t)tv[2 * i + 1] * 1000L; }
        if (num == 138) SYS(utimensat(AT_FDCWD, path_to_host(STR(0), hb, sizeof hb), ts, 0));
        else SYS(futimens((int)A(0), ts));
        break;
    }
    case 191: case 192: /* pathconf, fpathconf */
        switch ((int)A(1)) {
        case 1: s->rv = 32767; break;             /* LINK_MAX */
        case 4: s->rv = 255; break;               /* NAME_MAX */
        case 5: s->rv = 1024; break;              /* PATH_MAX */
        case 6: s->rv = 512; break;               /* PIPE_BUF */
        case 7: case 8: s->rv = 200112; break;    /* CHOWN_RESTRICTED, NO_TRUNC */
        case 11: case 12: s->rv = 1; break;       /* CASE_SENSITIVE, CASE_PRESERVING */
        case 13: case 14: s->rv = 0; break;       /* EXTENDED_SECURITY_NP, AUTH_OPAQUE_NP */
        case 18: s->rv = 64; break;               /* FILESIZEBITS */
        case 26: s->rv = 17; break;               /* XATTR_SIZE_BITS */
        default: s->err = 22;
        }
        break;
    case 462: case 517: s->err = 45; break; /* clonefile : ENOTSUP, l'appelant copie */
    /* Attributs étendus : gardés dans l'espace « user. » de Linux. */
    case 234: case 235: case 236: case 237: case 238: case 239: {
        char nom[300];
        snprintf(nom, sizeof nom, "user.%s", STR(1));
        const char *h = (num & 1) ? NULL : path_to_host(STR(0), hb, sizeof hb);
        if (num == 234) SYS(getxattr(h, nom, PTR(2), A(3)));
        else if (num == 235) SYS(fgetxattr((int)A(0), nom, PTR(2), A(3)));
        else if (num <= 237) {
            int f = (A(5) & 2) ? XATTR_CREATE : (A(5) & 4) ? XATTR_REPLACE : 0;
            if (num == 236) SYS(setxattr(h, nom, PTR(2), A(3), f));
            else SYS(fsetxattr((int)A(0), nom, PTR(2), A(3), f));
        } else if (num == 238) SYS(removexattr(h, nom));
        else SYS(fremovexattr((int)A(0), nom));
        if (s->err == errno_to_darwin(ENODATA)) s->err = 93; /* ENOATTR */
        break;
    }
    case 240: case 241: { /* listxattr, flistxattr : noms « user. » sans leur préfixe */
        char l[8192];
        ssize_t n = num == 240 ? listxattr(path_to_host(STR(0), hb, sizeof hb), l, sizeof l) : flistxattr((int)A(0), l, sizeof l);
        if (n < 0) { s->err = errno_to_darwin(errno); break; }
        size_t o = 0;
        for (char *q = l; q < l + n; q += strlen(q) + 1) {
            if (strncmp(q, "user.", 5) || !strncmp(q, "user.overlay.", 13) || !strncmp(q, "user.openmac.", 13)) continue;
            size_t k = strlen(q + 5) + 1;
            if (A(1) && o + k > A(2)) { s->err = 34; break; } /* ERANGE */
            if (A(1)) memcpy((char *)PTR(1) + o, q + 5, k);
            o += k;
        }
        if (!s->err) s->rv = (int64_t)o;
        break;
    }
    case 142: { /* gethostuuid : identifiant fixe de cette machine virtuelle */
        static const uint8_t u[16] = {0x4f, 0x70, 0x65, 0x6e, 0x6d, 0x61, 0x43, 0x4f, 0x80, 0x53, 1, 2, 3, 4, 5, 6};
        memcpy(PTR(0), u, 16);
        break;
    }
    default:
        LOG(1, "appel BSD %d non géré (%#lx, %#lx, %#lx)\n", num, A(0), A(1), A(2));
        s->err = 78; /* ENOSYS */
    }
}
