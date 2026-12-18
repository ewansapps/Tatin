/*
 * Traductions entre conventions Darwin et Linux : codes d'erreur, drapeaux
 * open(), descripteurs « AT_FDCWD » et chemins (racine macOS émulée).
 * Valeurs Darwin : en-têtes publics <sys/errno.h> et <sys/fcntl.h>.
 */
#include "common.h"
#include <unistd.h>
#include <time.h>
#include <sys/mman.h>
#include <stdbool.h>
#include <stdatomic.h>
#include <stdio.h>
#include <sys/stat.h>
#include <pthread.h>
#include <errno.h>
#include <dirent.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>

int errno_to_darwin(int e)
{
    if (e >= 1 && e <= 34 && e != EAGAIN)
        return e; /* identiques sur les deux systèmes */
    switch (e) {
    case EAGAIN: return 35;
    case EDEADLK: return 11;
    case ENAMETOOLONG: return 63;
    case ENOLCK: return 77;
    case ENOSYS: return 78;
    case ENOTEMPTY: return 66;
    case ELOOP: return 62;
    case EOPNOTSUPP: return 45; /* ENOTSUP */
    case EINPROGRESS: return 36;
    case EALREADY: return 37;
    case ENOTSOCK: return 38;
    case EDESTADDRREQ: return 39;
    case EMSGSIZE: return 40;
    case EPROTOTYPE: return 41;
    case ENOPROTOOPT: return 42;
    case EPROTONOSUPPORT: return 43;
    case EAFNOSUPPORT: return 47;
    case EADDRINUSE: return 48;
    case EADDRNOTAVAIL: return 49;
    case ENETDOWN: return 50;
    case ENETUNREACH: return 51;
    case ECONNABORTED: return 53;
    case ECONNRESET: return 54;
    case ENOBUFS: return 55;
    case EISCONN: return 56;
    case ENOTCONN: return 57;
    case ETIMEDOUT: return 60;
    case ECONNREFUSED: return 61;
    case EHOSTUNREACH: return 65;
    case EOVERFLOW: return 84;
    case EILSEQ: return 92;
    case ECANCELED: return 89;
    case ENODATA: return 96;
    default: return 5; /* EIO à défaut de mieux */
    }
}

static const struct { int d, l; } oflag_map[] = {
    {0x0004, O_NONBLOCK}, {0x0008, O_APPEND},  {0x0040, O_ASYNC},
    {0x0080, O_SYNC},     {0x0100, O_NOFOLLOW}, {0x0200, O_CREAT},
    {0x0400, O_TRUNC},    {0x0800, O_EXCL},     {0x20000, O_NOCTTY},
    {0x100000, O_DIRECTORY}, {0x400000, O_DSYNC}, {0x1000000, O_CLOEXEC},
};

int oflags_to_linux(int d)
{
    int l = d & 3; /* O_RDONLY / O_WRONLY / O_RDWR identiques */
    for (size_t i = 0; i < sizeof oflag_map / sizeof *oflag_map; i++)
        if (d & oflag_map[i].d) l |= oflag_map[i].l;
    if (d & 0x8000) l &= ~3; /* O_EVTONLY : simple lecture */
    if (d & 0x200000) l |= O_PATH | O_NOFOLLOW; /* O_SYMLINK */
    return l;
}

int oflags_to_darwin(int l)
{
    int d = l & 3;
    for (size_t i = 0; i < sizeof oflag_map / sizeof *oflag_map; i++)
        if ((l & oflag_map[i].l) == oflag_map[i].l) d |= oflag_map[i].d;
    return d;
}

int atfd_to_linux(int dfd)
{
    return dfd == -2 ? AT_FDCWD : dfd; /* AT_FDCWD vaut -2 sur Darwin */
}

/* OPENMAC_CACHER=nom1,nom2 : fichiers ou dossiers invisibles pour ce
 * processus (ex. pilote audio Bluetooth sans service Bluetooth). */
bool nom_cache(const char *name)
{
    const char *l = getenv("OPENMAC_CACHER");
    if (!l || !*l || !name) return false;
    size_t n = strlen(name);
    for (const char *p = l; *p;) {
        size_t k = strcspn(p, ",");
        if (k == n && !strncmp(p, name, n)) return true;
        p += k + (p[k] == ',');
    }
    return false;
}

static bool chemin_cache(const char *mac)
{
    if (!getenv("OPENMAC_CACHER")) return false;
    char comp[256];
    for (const char *p = mac; *p;) {
        while (*p == '/') p++;
        size_t k = strcspn(p, "/");
        if (k && k < sizeof comp) { memcpy(comp, p, k); comp[k] = 0; if (nom_cache(comp)) return true; }
        p += k;
    }
    return false;
}

/* ---- noms accentués ----
 * APFS ne distingue pas « é » d'un seul tenant (Linux) de « e » + accent (ce que donne -fileSystemRepresentation).
 * Quand un chemin non ASCII n'existe pas, on cherche dans chaque dossier un nom équivalent. */
#include "gen/decompositions.h"
#define N_DEC ((int)(sizeof decompositions / sizeof *decompositions))
static const unsigned char *utf8_lire(const unsigned char *p, uint32_t *c)
{
    int n = *p < 0x80 ? 0 : *p >= 0xf0 ? 3 : *p >= 0xe0 ? 2 : *p >= 0xc0 ? 1 : 0;
    *c = n == 3 ? *p & 7 : n == 2 ? *p & 15 : n == 1 ? *p & 31 : *p;
    for (p++; n && (*p & 0xc0) == 0x80; n--, p++) *c = *c << 6 | (*p & 63);
    return p;
}
static size_t decomposer(uint32_t c, uint32_t *o, size_t n)
{
    if (c >= 0xac00 && c < 0xd7a4) { /* hangul */
        uint32_t s = c - 0xac00, v[3] = {0x1100 + s / 588, 0x1161 + s % 588 / 28, 0x11a7 + s % 28};
        for (int i = 0; i < (s % 28 ? 3 : 2); i++) if (n < 512) o[n++] = v[i];
        return n;
    }
    int a = 0, b = N_DEC - 1;
    while (c >= 0xc0 && a <= b) {
        int m = (a + b) / 2;
        if (decompositions[m][0] == c) {
            n = decomposer(decompositions[m][1], o, n);
            if (n < 512) o[n++] = decompositions[m][2];
            return n;
        }
        if (decompositions[m][0] < c) a = m + 1; else b = m - 1;
    }
    if (n < 512) o[n++] = c;
    return n;
}
static size_t nom_decompose(const char *s, uint32_t *o)
{
    size_t n = 0;
    for (const unsigned char *p = (const unsigned char *)s; *p;) { uint32_t c; p = utf8_lire(p, &c); n = decomposer(c, o, n); }
    return n;
}
/* forme d'un seul tenant, celle de Linux, pour un fichier créé dans son dossier */
static void nom_compose(const char *s, char *out, size_t cap)
{
    uint32_t t[512], r[512];
    size_t n = nom_decompose(s, t), k = 0, o = 0;
    for (size_t i = 0; i < n; i++) {
        uint32_t c = t[i];
        if (k && c >= 0x300) {
            if (r[k - 1] >= 0x1100 && r[k - 1] < 0x1113 && c >= 0x1161 && c < 0x1176) { r[k - 1] = 0xac00 + ((r[k - 1] - 0x1100) * 21 + c - 0x1161) * 28; continue; }
            if (r[k - 1] >= 0xac00 && r[k - 1] < 0xd7a4 && !((r[k - 1] - 0xac00) % 28) && c > 0x11a7 && c < 0x11c3) { r[k - 1] += c - 0x11a7; continue; }
            int j = 0;
            while (j < N_DEC && (decompositions[j][1] != r[k - 1] || decompositions[j][2] != c)) j++;
            if (j < N_DEC) { r[k - 1] = decompositions[j][0]; continue; }
        }
        r[k++] = c;
    }
    for (size_t i = 0; i < k && o + 5 < cap; i++) {
        uint32_t c = r[i];
        if (c < 0x80) out[o++] = (char)c;
        else if (c < 0x800) { out[o++] = (char)(0xc0 | c >> 6); out[o++] = (char)(0x80 | (c & 63)); }
        else if (c < 0x10000) { out[o++] = (char)(0xe0 | c >> 12); out[o++] = (char)(0x80 | (c >> 6 & 63)); out[o++] = (char)(0x80 | (c & 63)); }
        else { out[o++] = (char)(0xf0 | c >> 18); out[o++] = (char)(0x80 | (c >> 12 & 63)); out[o++] = (char)(0x80 | (c >> 6 & 63)); out[o++] = (char)(0x80 | (c & 63)); }
    }
    out[o] = 0;
}
static void chemin_equivalent(char *buf, size_t len)
{
    bool ascii = true;
    for (const char *p = buf; *p && ascii; p++) ascii = !(*p & 0x80);
    struct stat st;
    if (ascii || !lstat(buf, &st) || errno != ENOENT) return;
    char r[4096], nom[256 * 4];
    size_t o = 0;
    int garde = errno;
    for (const char *p = buf; *p;) {
        while (*p == '/') p++;
        size_t k = strcspn(p, "/");
        if (!k) break;
        if (k >= sizeof nom || o + k + 2 >= sizeof r) { errno = garde; return; }
        memcpy(nom, p, k);
        nom[k] = 0;
        p += k;
        ascii = true;
        for (size_t i = 0; i < k && ascii; i++) ascii = !(nom[i] & 0x80);
        r[o] = '/';
        memcpy(r + o + 1, nom, k + 1);
        if (!ascii && lstat(r, &st)) { /* ce nom-là n'existe pas tel quel */
            r[o] = 0;
            uint32_t a[512], b[512];
            size_t na = nom_decompose(nom, a);
            char bon[256 * 4] = "";
            DIR *d = opendir(o ? r : "/");
            for (struct dirent *e; d && !*bon && (e = readdir(d));) {
                for (ascii = true, k = 0; e->d_name[k] && ascii; k++) ascii = !(e->d_name[k] & 0x80);
                if (!ascii && nom_decompose(e->d_name, b) == na && !memcmp(a, b, na * sizeof *a)) snprintf(bon, sizeof bon, "%s", e->d_name);
            }
            if (d) closedir(d);
            if (!*bon && strstr(r, "/Users/mac/Linux")) nom_compose(nom, bon, sizeof bon);
            if (!*bon) snprintf(bon, sizeof bon, "%s", nom);
            k = strlen(bon);
            if (o + k + 2 >= sizeof r) { errno = garde; return; }
            r[o] = '/';
            memcpy(r + o + 1, bon, k + 1);
        }
        o += strlen(r + o);
    }
    size_t l = strlen(buf);
    if (l && buf[l - 1] == '/' && o + 2 < sizeof r) { r[o++] = '/'; r[o] = 0; }
    if (o && o < len) memcpy(buf, r, o + 1);
    errno = garde;
}

const char *path_to_host(const char *mac, char *buf, size_t len)
{
    if ((uint64_t)mac < 4096) return ""; /* adresse invalide : l'appel échouera au lieu de nous faire planter */
    if (mac && mac[0] == '/' && chemin_cache(mac)) {
        snprintf(buf, len, "%s/.openmac-cache-absent", g_root);
        return buf;
    }
    if (!mac || mac[0] != '/')
        return mac; /* relatif : résolu par rapport au répertoire courant */
    /* Le processus est enfermé (chroot) dans sa racine : /dev, /tmp et
     * /private/tmp y sont montés, les chemins macOS s'utilisent tels quels. */
    unsigned long vol, ino;
    int n = 0;
    if (!strncmp(mac, "/.vol/", 6) && sscanf(mac, "/.vol/%lu/%lu%n", &vol, &ino, &n) == 2 && n) {
        const char *p = fsid_lookup(ino);
        if (p) { snprintf(buf, len, "%s%s%s", g_root, p[1] ? p : "", mac[n] || p[1] ? mac + n : "/"); return buf; }
    }
    /* préfixes de macOS 26 : /.nofollow/chemin (aucun lien symbolique suivi) et
     * /.resolve/N/chemin (drapeaux de résolution) ; on garde le chemin */
    if (!strncmp(mac, "/.nofollow/", 11)) mac += 10;
    else if (!strncmp(mac, "/.resolve/", 10)) {
        const char *q = mac + 10;
        while (*q >= '0' && *q <= '9') q++;
        if (q > mac + 10 && *q == '/') mac = q;
    }
    /* /dev/ttysNNN de macOS = /dev/pts/N */
    if (!strncmp(mac, "/dev/ttys", 9) && mac[9] >= '0' && mac[9] <= '9') {
        snprintf(buf, len, "%s/dev/pts/%lu", g_root, strtoul(mac + 9, NULL, 10));
        return buf;
    }
    snprintf(buf, len, "%s%s", g_root, mac);
    chemin_equivalent(buf, len);
    static int absents = -1; /* OPENMAC_ABSENTS=motif : note les chemins absents qui le contiennent */
    if (absents < 0) absents = getenv("OPENMAC_ABSENTS") != NULL;
    if (absents && strstr(mac, getenv("OPENMAC_ABSENTS")) && access(buf, F_OK) && errno == ENOENT)
        fprintf(stderr, "[openmac] absent : %s\n", mac);
    return buf;
}

/* Liens symboliques de la racine qui pointent hors d'elle (montages) :
 * chemin hôte réel -> chemin macOS, pour traduire F_GETPATH & co. */
static struct { char host[4096]; const char *mac; } aliases[8]; /* realpath exige PATH_MAX : avec _FORTIFY_SOURCE (Ubuntu), moins = arrêt immédiat */
static int n_aliases;

void path_aliases_init(void)
{
    static const char *const candidates[] = {"/System/Cryptexes/OS",
                                             "/System/Volumes/Preboot/Cryptexes/OS"};
    for (size_t i = 0; i < sizeof candidates / sizeof *candidates && n_aliases < 8; i++) {
        char hb[4096];
        snprintf(hb, sizeof hb, "%s%s", g_root, candidates[i]);
        if (realpath(hb, aliases[n_aliases].host)) aliases[n_aliases++].mac = candidates[i];
    }
}

const char *path_to_mac(const char *host, char *buf, size_t len)
{
    if (!strncmp(host, "/dev/pts/", 9) && host[9] >= '0' && host[9] <= '9') {
        snprintf(buf, len, "/dev/ttys%03lu", strtoul(host + 9, NULL, 10));
        return buf;
    }
    for (int i = 0; i < n_aliases; i++) {
        size_t m = strlen(aliases[i].host);
        if (strncmp(host, aliases[i].host, m) == 0 && (host[m] == '/' || host[m] == 0)) {
            snprintf(buf, len, "%s%s", aliases[i].mac, host + m);
            return buf;
        }
    }
    size_t n = strlen(g_root);
    if (strncmp(host, g_root, n) == 0 && (host[n] == '/' || host[n] == 0))
        snprintf(buf, len, "%s", host[n] ? host + n : "/");
    else
        snprintf(buf, len, "%s", host);
    return buf;
}

/* Petite table des fichiers dont le chargeur a communiqué l'identité
 * (executable_file=, dyld_file=) : dyld les retrouve avec fsgetpath(). */
static struct { uint64_t ino; char path[1024]; } known[16];
static int n_known;

void fsid_register(uint64_t ino, const char *mac_path)
{
    if (n_known < 16) {
        known[n_known].ino = ino;
        snprintf(known[n_known].path, sizeof known[0].path, "%s", mac_path);
        n_known++;
    }
}

/* Fichiers dont l'identité a été donnée par getattrlist : les « file reference
 * URL » (/.vol/volume/numéro) et fsgetpath les retrouvent. La table est commune
 * à tous les processus (le panneau Ouvrir désigne ainsi un fichier à
 * l'application). 4 cases par numéro, la plus ancienne est remplacée. Un
 * chemin n'est rendu que s'il porte encore ce numéro : jamais un autre fichier. */
#define SEEN_N 65536u
struct seen_entry { _Atomic uint32_t seq; uint32_t age; uint64_t ino; char path[1008]; };
static struct seen_entry *seen;
static int seen_fd = -1;

static void seen_init(void)
{
    char n[64];
    snprintf(n, sizeof n, "/dev/shm/openmac.fichiers.%u", getuid());
    seen_fd = open(n, O_RDWR | O_CREAT | O_CLOEXEC | O_NOFOLLOW, 0600);
    size_t len = SEEN_N * sizeof *seen;
    void *m = MAP_FAILED;
    if (seen_fd >= 0 && !ftruncate(seen_fd, (off_t)len)) m = mmap(NULL, len, PROT_READ | PROT_WRITE, MAP_SHARED, seen_fd, 0);
    if (m == MAP_FAILED) m = mmap(NULL, len, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    if (m == MAP_FAILED) DIE("table des fichiers impossible\n");
    if (seen_fd >= 0) close(seen_fd);
    seen = m;
}

static struct seen_entry *seen_set(uint64_t ino)
{
    static pthread_once_t once = PTHREAD_ONCE_INIT;
    pthread_once(&once, seen_init);
    return &seen[((ino * 0x9e3779b97f4a7c15ull) >> 50) * 4];
}

/* Copie cohérente d'une case (compteur impair : écriture en cours). */
static bool seen_read(struct seen_entry *e, uint64_t ino, char *out, size_t cap)
{
    uint32_t q = atomic_load(&e->seq);
    if ((q & 1) || e->ino != ino) return false;
    snprintf(out, cap, "%.*s", (int)sizeof e->path - 1, e->path);
    atomic_thread_fence(memory_order_acquire);
    return atomic_load(&e->seq) == q && out[0] == '/';
}

void fsid_seen(uint64_t ino, const char *mac_path)
{
    static _Atomic uint32_t clock_;
    struct seen_entry *w = seen_set(ino), *pick = w;
    char cur[1024];
    if (strlen(mac_path) >= sizeof w->path) return;
    for (int i = 0; i < 4; i++) {
        if (w[i].ino == ino) {
            if (seen_read(&w[i], ino, cur, sizeof cur) && !strcmp(cur, mac_path)) return;
            pick = &w[i];
            break;
        }
        if (w[i].age < pick->age) pick = &w[i];
    }
    uint32_t q = atomic_load(&pick->seq);
    if ((q & 1) || !atomic_compare_exchange_strong(&pick->seq, &q, q + 1)) return; /* un autre écrit ici */
    pick->ino = ino;
    pick->age = (uint32_t)time(NULL) + (atomic_fetch_add(&clock_, 1) & 1);
    strcpy(pick->path, mac_path);
    atomic_store(&pick->seq, q + 2);
}

const char *fsid_lookup(uint64_t ino)
{
    static __thread char out[1024];
    if (ino == 2) return "/";
    for (int i = 0; i < n_known; i++)
        if (known[i].ino == ino) return known[i].path;
    struct seen_entry *w = seen_set(ino);
    for (int i = 0; i < 4; i++) {
        char h[4096];
        struct stat st;
        if (!seen_read(&w[i], ino, out, sizeof out)) continue;
        snprintf(h, sizeof h, "%s%s", g_root, out);
        if (!lstat(h, &st) && mac_ino(&st) == ino) return out;
    }
    return NULL;
}

/* Numéro de fichier vu de macOS : 2 pour la racine du volume ; sinon le numéro
 * Linux (40 bits) et une marque du système de fichiers, car macOS croit n'avoir
 * qu'un volume alors que deux systèmes Linux peuvent réutiliser un numéro. */
uint64_t mac_ino2(uint64_t dev, uint64_t ino)
{
    static struct stat root;
    if (!root.st_ino) stat("/", &root);
    if (dev == root.st_dev && ino == root.st_ino) return 2;
    uint64_t k = (dev == root.st_dev ? 0 : dev + 1) * 0x10001 + (ino >> 40);
    uint64_t tag = k ? ((k * 0x9e3779b97f4a7c15ull) >> 49) | 1 : 0; /* 15 bits */
    return tag << 40 | (ino & 0xffffffffffull);
}

uint64_t mac_ino(const struct stat *st) { return mac_ino2(st->st_dev, st->st_ino); }
