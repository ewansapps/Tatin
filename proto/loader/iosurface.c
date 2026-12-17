/*
 * IOSurface : surfaces créées par IOSurfaceRootUserClient (sélecteurs dans
 * notes/iosurface-methods.txt).
 *
 * Résultat de création / recherche / verrou (3176 octets), champs observés
 * avec tests/surface.c (résultat rempli d'un motif, valeurs lues par les
 * accesseurs du framework) :
 *   +0  u64 adresse de la projection      +8  u64 page partagée (graine à +0xc)
 *   +16 u64 horodatages indexés (u64 par indice ; nul : IOSurfaceClientGetIndexedTimestamp plante)
 *   +24 u32 identifiant                   +32 u64 taille allouée
 *   +40 u64 largeur                       +48 u64 hauteur
 *   +56 u64 octets par ligne              +64 u64 décalage (adresse de base = +0 + +64)
 *   +72 u32 format de pixel               +88 u32 nombre de plans
 *   +96 u16 octets par élément            +98 u8 largeur, +99 u8 hauteur d'élément
 *   plans (152 octets chacun, à partir de +0x88) : +0 largeur, +8 hauteur, +0x18 décalage depuis +0,
 *   +0x20 octets par ligne, +0x28 taille, +0x30 u16 octets par élément, +0x32 / +0x33 u8 largeur /
 *   hauteur d'élément, +0x34 u8 composantes (tests/surfaceplans.c)
 *
 * Mémoire : fichier /dev/shm/openmac.iosurf.<id> = une page partagée (graine,
 * puis nos métadonnées à +0x100) suivie des pixels ; un autre processus
 * openmac peut donc retrouver la surface par son identifiant.
 */
#include "common.h"
#include "iosurface.h"
#include "ipc.h"
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <dirent.h>
#include <errno.h>
#include <signal.h>
#include <unistd.h>

#define RES_SIZE 3176
#define PAGE 4096u
#define META_OFF 0x100
#define STAMPS_OFF 0x800 /* horodatages indexés (u64), dans la page partagée */
#define BULK_OFF 0x34 /* pièces jointes groupées (132 octets), lues directement par
                       * IOSurfaceGetBulkAttachments dans la page partagée (tests/surfacebulk.c) */
#define BULK_SIZE 132
#define META_MAGIC 0x4653534fu /* 'OSSF' */

#define MAX_PLANES 4
struct plane { uint64_t w, h, bpr, off, size, bpe, ew, eh; };
struct meta { /* dans la page partagée, à META_OFF */
    uint32_t magic, id, fmt, planes;
    uint64_t w, h, bpr, alloc;
    uint16_t bpe;
    uint8_t ew, eh;
    int32_t createur; /* processus qui l'a créée */
    struct plane pl[MAX_PLANES];
};

struct surf {
    uint32_t id;
    uint8_t *page; /* page partagée puis pixels */
    size_t maplen;
    int refs;
    bool creee; /* par ce processus : c'est à lui d'effacer le fichier */
};

static struct surf surfs[4096];
static int n_surfs;
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;

#define OSS_END 0x80000000u
#define OSS_TYPE 0x7f000000u
#define OSS_LEN 0x00ffffffu
#define OSS_DICT 0x01000000u
#define OSS_ARRAY 0x02000000u
#define OSS_SET 0x03000000u
#define OSS_NUMBER 0x04000000u
#define OSS_SYMBOL 0x08000000u
#define OSS_STRING 0x09000000u
#define OSS_DATA 0x0a000000u
#define OSS_BOOLEAN 0x0b000000u
#define OSS_OBJECT 0x0c000000u

/* Parcours d'une valeur sérialisée : chaque objet reçoit un indice dans
 * l'ordre d'apparition (OSS_OBJECT = référence à un objet déjà vu). */
struct oss { const uint32_t *objs[256]; int n; const uint32_t *end; };

static const uint32_t *walk(struct oss *o, const uint32_t *p)
{
    if (!p || p >= o->end) return NULL;
    const uint32_t *self = p;
    uint32_t key = *p++, len = key & OSS_LEN, type = key & OSS_TYPE;
    if (type != OSS_OBJECT && o->n < 256) o->objs[o->n++] = self;
    switch (type) {
    case OSS_DICT: case OSS_ARRAY: case OSS_SET: {
        uint32_t n = type == OSS_DICT ? 2 * len : len;
        for (uint32_t i = 0; i < n && p; i++) p = walk(o, p);
        return p;
    }
    case OSS_NUMBER: return p + 2 <= o->end ? p + 2 : NULL;
    case OSS_SYMBOL: case OSS_STRING: case OSS_DATA: return p + (len + 3) / 4 <= o->end ? p + (len + 3) / 4 : NULL;
    default: return p; /* booléen, référence */
    }
}

/* Dictionnaire sérialisé (OSSerializeBinary) : les objets sont d'abord
 * numérotés, puis on cherche par clé, à tout niveau. */
static const uint32_t *deref(const struct oss *o, const uint32_t *p)
{
    if (p && p < o->end && (*p & OSS_TYPE) == OSS_OBJECT) return (*p & OSS_LEN) < (uint32_t)o->n ? o->objs[*p & OSS_LEN] : NULL;
    return p < o->end ? p : NULL;
}
static const uint32_t *skip(const struct oss *o, const uint32_t *p)
{
    struct oss v = {.n = 256, .end = o->end};
    return walk(&v, p);
}
static const uint32_t *oss_root(struct oss *o, const uint8_t *buf, uint32_t n)
{
    if (n < 8 || buf[0] != 0xd3) return NULL;
    o->n = 0;
    o->end = (const uint32_t *)(buf + (n & ~3u));
    walk(o, (const uint32_t *)(buf + 4));
    return (const uint32_t *)(buf + 4);
}
static const uint32_t *oss_get(const struct oss *o, const uint32_t *d, const char *want)
{
    if (!d || (*d & OSS_TYPE) != OSS_DICT) return NULL;
    const uint32_t *p = d + 1;
    for (uint32_t i = 0; i < (*d & OSS_LEN) && p && p < o->end; i++) {
        const uint32_t *k = deref(o, p), *val = skip(o, p);
        if (!k || !val) return NULL;
        uint32_t kl = *k & OSS_LEN, t = *k & OSS_TYPE;
        if ((t == OSS_SYMBOL || t == OSS_STRING) && strnlen((const char *)(k + 1), kl) == strlen(want) &&
            !memcmp(k + 1, want, strlen(want))) return deref(o, val);
        p = skip(o, val);
    }
    return NULL;
}
static bool oss_num(const struct oss *o, const uint32_t *d, const char *want, uint64_t *v)
{
    const uint32_t *val = oss_get(o, d, want);
    if (!val || (*val & OSS_TYPE) != OSS_NUMBER || val + 3 > o->end) return false;
    memcpy(v, val + 1, 8);
    /* nombre à virgule (CFNumber flottant) : taille annoncée de 63 bits (double) ou 31 bits (float) ;
     * Aperçu (ImageKit) donne ainsi la taille de ses tuiles, 512.0 x 429.0 */
    uint32_t bits = *val & OSS_LEN;
    double f = 0;
    if (bits == 63) memcpy(&f, v, 8);
    else if (bits == 31) { float g; memcpy(&g, v, 4); f = g; }
    else return true;
    *v = f >= 0 && f < 9e15 ? (uint64_t)f : UINT64_MAX;
    return true;
}
static bool prop_num(const uint8_t *buf, uint32_t n, const char *want, uint64_t *v)
{
    struct oss o;
    return oss_num(&o, oss_root(&o, buf, n), want, v);
}

static void shm_path(char *out, size_t cap, uint32_t id)
{
    snprintf(out, cap, "/dev/shm/openmac.iosurf.%u", id);
}

static struct surf *find_locked(uint32_t id)
{
    for (int i = 0; i < n_surfs; i++)
        if (surfs[i].id == id && surfs[i].page) return &surfs[i];
    return NULL;
}

static void fill_result(const struct surf *s, uint8_t *out, uint32_t cap)
{
    const struct meta *m = (const struct meta *)(s->page + META_OFF);
    uint32_t n = cap < RES_SIZE ? cap : RES_SIZE;
    memset(out, 0, n);
    if (n < 100) return;
    uint64_t shared = (uint64_t)(uintptr_t)s->page, addr = shared + PAGE, off = 0;
    memcpy(out + 0, &addr, 8);
    memcpy(out + 8, &shared, 8);
    uint64_t stamps = shared + STAMPS_OFF;
    memcpy(out + 16, &stamps, 8);
    memcpy(out + 24, &m->id, 4);
    memcpy(out + 32, &m->alloc, 8);
    memcpy(out + 40, &m->w, 8);
    memcpy(out + 48, &m->h, 8);
    memcpy(out + 56, &m->bpr, 8);
    memcpy(out + 64, &off, 8);
    memcpy(out + 72, &m->fmt, 4);
    memcpy(out + 88, &m->planes, 4);
    memcpy(out + 96, &m->bpe, 2);
    out[98] = m->ew;
    out[99] = m->eh;
    for (uint32_t i = 0; i < m->planes && i < MAX_PLANES && 0x88 + 152 * (i + 1) <= n; i++) {
        const struct plane *x = &m->pl[i];
        uint8_t *o = out + 0x88 + 152 * i;
        memcpy(o, &x->w, 8);
        memcpy(o + 8, &x->h, 8);
        memcpy(o + 0x18, &x->off, 8);
        memcpy(o + 0x20, &x->bpr, 8);
        memcpy(o + 0x28, &x->size, 8);
        memcpy(o + 0x30, &x->bpe, 2);
        o[0x32] = (uint8_t)x->ew;
        o[0x33] = (uint8_t)x->eh;
        o[0x34] = m->planes == 2 ? (uint8_t)(i + 1) : 1; /* Y puis CbCr */
    }
}

/* projette (ou crée) le fichier d'une surface */
static struct surf *map_locked(uint32_t id, size_t datalen, bool create)
{
    char path[64];
    shm_path(path, sizeof path, id);
    int fd = open(path, O_RDWR | O_CLOEXEC | (create ? O_CREAT | O_EXCL : 0), 0600);
    if (fd < 0) return NULL;
    size_t len;
    if (create) {
        len = PAGE + ((datalen + PAGE - 1) & ~(size_t)(PAGE - 1));
        /* /dev/shm plein : refuser ici, sinon c'est l'écriture des pixels qui tuerait le programme (SIGBUS) */
        struct statvfs v;
        bool plein = !fstatvfs(fd, &v) && v.f_blocks && v.f_bavail * v.f_frsize < len + (64u << 20);
        if (plein) LOG(0, "IOSurface : /dev/shm plein, surface de %zu octets refusée\n", len);
        if (plein || ftruncate(fd, (off_t)len)) { close(fd); unlink(path); return NULL; }
    } else {
        struct stat st;
        if (fstat(fd, &st) || (size_t)st.st_size < PAGE) { close(fd); return NULL; }
        len = (size_t)st.st_size;
    }
    void *p = mmap(NULL, len, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    close(fd);
    if (p == MAP_FAILED) return NULL;
    struct surf *s = NULL;
    for (int i = 0; i < n_surfs && !s; i++)
        if (!surfs[i].page) s = &surfs[i];
    if (!s && n_surfs < (int)(sizeof surfs / sizeof surfs[0])) s = &surfs[n_surfs++];
    if (!s) { munmap(p, len); return NULL; }
    s->id = id;
    s->page = p;
    s->maplen = len;
    s->refs = 1;
    s->creee = create;
    return s;
}

/* Surfaces laissées par un programme arrêté sans les rendre : effacées quand son absence est constatée deux fois
 * de suite (au moins 10 s ; ceux qui les affichent encore gardent leur projection). */
static void balayer_locked(void)
{
    static time_t dernier;
    static uint32_t vus[4096];
    static int n_vus;
    time_t now = time(NULL);
    if (now - dernier < 10) return;
    dernier = now;
    DIR *d = opendir("/dev/shm");
    if (!d) return;
    static uint32_t nv[4096];
    int n = 0;
    for (struct dirent *e; (e = readdir(d));) {
        uint32_t id;
        char path[64];
        struct meta m;
        if (sscanf(e->d_name, "openmac.iosurf.%u", &id) != 1) continue;
        shm_path(path, sizeof path, id);
        int fd = open(path, O_RDONLY | O_CLOEXEC);
        if (fd < 0) continue;
        bool mort = pread(fd, &m, sizeof m, META_OFF) == (ssize_t)sizeof m && m.magic == META_MAGIC && m.createur > 0 &&
                    kill(m.createur, 0) && errno == ESRCH;
        close(fd);
        if (!mort) continue;
        int i = 0;
        while (i < n_vus && vus[i] != id) i++;
        if (i < n_vus) unlink(path);
        else if (n < 4096) nv[n++] = id;
    }
    closedir(d);
    memcpy(vus, nv, sizeof nv[0] * (size_t)n);
    n_vus = n;
}

static int32_t create(const uint8_t *props, uint32_t nprops, uint8_t *out, uint32_t *nout)
{
    uint64_t w = 0, h = 0, bpe = 0, bpr = 0, fmt = 0, alloc = 0, ew = 1, eh = 1;
    prop_num(props, nprops, "IOSurfaceWidth", &w);
    prop_num(props, nprops, "IOSurfaceHeight", &h);
    prop_num(props, nprops, "IOSurfaceBytesPerElement", &bpe);
    prop_num(props, nprops, "IOSurfaceBytesPerRow", &bpr);
    prop_num(props, nprops, "IOSurfacePixelFormat", &fmt);
    prop_num(props, nprops, "IOSurfaceAllocSize", &alloc);
    prop_num(props, nprops, "IOSurfaceElementWidth", &ew);
    prop_num(props, nprops, "IOSurfaceElementHeight", &eh);
    if (!bpe) bpe = 1;
    if (!ew) ew = 1;
    if (!eh) eh = 1;
    if (w > 32768 || h > 32768) return (int32_t)0xe00002c2;
    /* plans (YCbCr : photos HEIC, vidéo) */
    struct plane pl[MAX_PLANES] = {0};
    uint32_t np = 0;
    struct oss o;
    const uint32_t *root = oss_root(&o, props, nprops), *arr = oss_get(&o, root, "IOSurfacePlaneInfo");
    if (arr && (*arr & OSS_TYPE) == OSS_ARRAY) {
        const uint32_t *q = arr + 1;
        uint64_t fin = 0;
        for (; np < (*arr & OSS_LEN) && np < MAX_PLANES && q; np++, q = skip(&o, q)) {
            const uint32_t *d = deref(&o, q);
            struct plane *x = &pl[np];
            x->bpe = x->ew = x->eh = 1;
            x->off = fin;
            oss_num(&o, d, "IOSurfacePlaneWidth", &x->w);
            oss_num(&o, d, "IOSurfacePlaneHeight", &x->h);
            oss_num(&o, d, "IOSurfacePlaneBytesPerElement", &x->bpe);
            oss_num(&o, d, "IOSurfacePlaneElementWidth", &x->ew);
            oss_num(&o, d, "IOSurfacePlaneElementHeight", &x->eh);
            if (!x->ew) x->ew = 1;
            if (!x->eh) x->eh = 1;
            x->bpr = ((x->w + x->ew - 1) / x->ew * x->bpe + 63) & ~63ull;
            oss_num(&o, d, "IOSurfacePlaneBytesPerRow", &x->bpr);
            oss_num(&o, d, "IOSurfacePlaneOffset", &x->off);
            x->size = x->bpr * ((x->h + x->eh - 1) / x->eh);
            oss_num(&o, d, "IOSurfacePlaneSize", &x->size);
            fin = (x->off + x->size + 63) & ~63ull;
            if (alloc < x->off + x->size) alloc = x->off + x->size;
            LOG(1, "IOSurface : plan %u : %lux%lu, %lu o/élément, pas %lu, décalage %lu, taille %lu\n", np, x->w, x->h,
                x->bpe, x->bpr, x->off, x->size);
        }
    }
    if (np) bpr = pl[0].bpr;
    uint64_t minbpr = (w + ew - 1) / ew * bpe;
    if (bpr < minbpr) bpr = (minbpr + 63) & ~63ull; /* alignement des lignes : 64 (get_limits) */
    uint64_t need = bpr * ((h + eh - 1) / eh);
    if (alloc < need) alloc = need;
    if (!alloc) alloc = PAGE;
    alloc = (alloc + PAGE - 1) & ~(uint64_t)(PAGE - 1);

    pthread_mutex_lock(&lock);
    balayer_locked();
    /* identifiant global (fichier créé en exclusivité) : unique entre processus */
    static uint32_t next;
    if (!next) next = ((uint32_t)getpid() & 0xffff) << 8 | 1;
    struct surf *s = NULL;
    for (int tries = 0; tries < 1000 && !s; tries++) s = map_locked(next++, alloc, true);
    if (!s) { pthread_mutex_unlock(&lock); return (int32_t)0xe00002bd; }
    struct meta *m = (struct meta *)(s->page + META_OFF);
    *m = (struct meta){META_MAGIC, s->id, (uint32_t)fmt, np, w, h, bpr, alloc, (uint16_t)bpe, (uint8_t)ew, (uint8_t)eh, getpid(), {{0}}};
    memcpy(m->pl, pl, sizeof pl);
    fill_result(s, out, *nout);
    const char *dg = getenv("OPENMAC_IOSURF_SURCHARGE"); /* observation : « début-fin[:valeur] » */
    if (dg) {
        char *e;
        uint32_t a0 = (uint32_t)strtoul(dg, &e, 0), a1 = *e == '-' ? (uint32_t)strtoul(e + 1, &e, 0) : a0 + 4;
        uint32_t val = *e == ':' ? (uint32_t)strtoul(e + 1, NULL, 0) : 0;
        for (uint32_t k = a0; k + 4 <= *nout && k + 4 <= RES_SIZE && k < a1; k += 4) {
            uint32_t v = *e == ':' ? val : 0x10000u + k;
            memcpy(out + k, &v, 4);
        }
    }
    pthread_mutex_unlock(&lock);
    LOG(1, "IOSurface : surface %u créée, %lux%lu, %lu o/élément, format %#lx, pas %lu, %lu octets\n", s->id,
        (unsigned long)w, (unsigned long)h, (unsigned long)bpe, (unsigned long)fmt, (unsigned long)bpr,
        (unsigned long)alloc);
    *nout = *nout < RES_SIZE ? *nout : RES_SIZE;
    return 0;
}

static int32_t lookup(uint32_t id, uint8_t *out, uint32_t *nout)
{
    pthread_mutex_lock(&lock);
    struct surf *s = find_locked(id);
    if (s) s->refs++;
    else {
        s = map_locked(id, 0, false);
        if (s && ((struct meta *)(s->page + META_OFF))->magic != META_MAGIC) {
            munmap(s->page, s->maplen);
            s->page = NULL;
            s = NULL;
        }
    }
    if (s) fill_result(s, out, *nout);
    pthread_mutex_unlock(&lock);
    LOG(1, "IOSurface : recherche %u -> %s\n", id, s ? "trouvée" : "absente");
    static int piles; /* OPENMAC_PILE_SURF=N : pile des N premières recherches */
    const char *pe = getenv("OPENMAC_PILE_SURF");
    if (pe && __sync_fetch_and_add(&piles, 1) < atoi(pe)) log_apple_backtrace("surface");
    if (!s) return (int32_t)0xe00002f0; /* kIOReturnNotFound */
    *nout = *nout < RES_SIZE ? *nout : RES_SIZE;
    return 0;
}

/* Fichiers des surfaces libérées par leur créateur : supprimés après quelques
 * secondes (un autre processus peut être en train de les ouvrir). */
static struct { uint32_t id; time_t when; } morts[8192];
static unsigned n_morts;
static void vider_morts_locked(uint32_t id)
{
    time_t now = time(NULL);
    unsigned k = 0;
    char path[64];
    for (unsigned i = 0; i < n_morts; i++) {
        if (now - morts[i].when < 5 && n_morts < 8000) { morts[k++] = morts[i]; continue; }
        shm_path(path, sizeof path, morts[i].id);
        unlink(path);
    }
    n_morts = k;
    morts[n_morts].id = id;
    morts[n_morts++].when = now;
}

static int32_t release(uint32_t id)
{
    pthread_mutex_lock(&lock);
    struct surf *s = find_locked(id);
    if (s && --s->refs <= 0) {
        /* la mémoire reste projetée : le framework peut encore la toucher ;
         * le fichier disparaît quand le créateur la libère */
        if (s->creee) vider_morts_locked(id);
        munmap(s->page, s->maplen);
        s->page = NULL;
        LOG(1, "IOSurface : surface %u rendue\n", id);
    } else LOG(1, "IOSurface : surface %u, reste %d références\n", id, s ? s->refs : -1);
    pthread_mutex_unlock(&lock);
    return 0;
}

/* pixels d'une surface (affichage) ; la projection reste en place */
const uint8_t *iosurface_pixels(uint32_t id, uint32_t *w, uint32_t *h, uint32_t *bpr, uint32_t *graine)
{
    pthread_mutex_lock(&lock);
    struct surf *s = find_locked(id);
    const uint8_t *px = NULL;
    if (s) {
        const struct meta *m = (const struct meta *)(s->page + META_OFF);
        *w = (uint32_t)m->w; *h = (uint32_t)m->h; *bpr = (uint32_t)m->bpr;
        *graine = __atomic_load_n((uint32_t *)(s->page + 0xc), __ATOMIC_ACQUIRE);
        if (m->bpr * m->h + PAGE <= s->maplen) px = s->page + PAGE;
    }
    pthread_mutex_unlock(&lock);
    return px;
}

/* l'écran garde une surface tant qu'elle est affichée (sinon elle peut être
 * retirée de la mémoire pendant la copie) */
void iosurface_garde(uint32_t id)
{
    pthread_mutex_lock(&lock);
    struct surf *s = find_locked(id);
    if (s) s->refs++;
    pthread_mutex_unlock(&lock);
}
void iosurface_rend(uint32_t id) { release(id); }

/* Compteurs d'utilisation, dans la page partagée (IOSurfaceIsInUse les lit
 * sans appel : +0x18 général, +0x1c par catégorie ; tests/surfaceusage.c).
 * Les réserves de tampons vidéo ne recyclent que les surfaces libres. */
static void usage(uint32_t id, int d, uint32_t off)
{
    pthread_mutex_lock(&lock);
    struct surf *s = find_locked(id);
    if (s) {
        int32_t *c = (int32_t *)(s->page + off);
        if (__atomic_add_fetch(c, d, __ATOMIC_ACQ_REL) < 0) __atomic_store_n(c, 0, __ATOMIC_RELEASE);
    }
    pthread_mutex_unlock(&lock);
}

int32_t iosurface_method(uint32_t sel, const uint64_t *in, uint32_t nin, const uint8_t *inb, uint32_t ninb,
                         uint8_t *outb, uint32_t *noutb, uint64_t *out, uint32_t *nout, bool *handled)
{
    *handled = true;
    switch (sel) {
    case 0: /* s_create_surface(?, propriétés) */
        return create(inb, ninb, outb, noutb);
    case 1: /* s_release_surface(id) */
        *noutb = 0;
        return nin ? release((uint32_t)in[0]) : (int32_t)0xe00002c2;
    case 4: /* s_lookup_surface(id) */
        return nin ? lookup((uint32_t)in[0], outb, noutb) : (int32_t)0xe00002c2;
    case 2: { /* s_lock_surface({id, options, ?}) -> résultat */
        uint32_t id = 0;
        if (ninb >= 4) memcpy(&id, inb, 4);
        pthread_mutex_lock(&lock);
        struct surf *s = find_locked(id);
        if (s) fill_result(s, outb, *noutb);
        pthread_mutex_unlock(&lock);
        if (!s) return (int32_t)0xe00002c2;
        *noutb = *noutb < RES_SIZE ? *noutb : RES_SIZE;
        return 0;
    }
    case 3: /* s_unlock_surface -> u32 graine */
        if (*noutb >= 4) { memset(outb, 0, 4); *noutb = 4; }
        return 0;
    case 27: case 28: { /* s_set_bulk_attachments({pièces jointes, ?, masque, id}) /
                         * s_get_bulk_attachments(id) : couleur, transfert, mode alpha (droit
                         * ou prémultiplié)… ; gardées dans la page partagée, donc visibles des
                         * autres processus (le serveur d'affichage en déduit s'il faut
                         * prémultiplier une image décodée) */
        uint32_t id = 0;
        if (sel == 27 && ninb >= 156) memcpy(&id, inb + 152, 4);
        if (sel == 28 && nin) id = (uint32_t)in[0];
        pthread_mutex_lock(&lock);
        struct surf *s = find_locked(id);
        if (s && sel == 27) memcpy(s->page + BULK_OFF, inb, BULK_SIZE);
        if (s && sel == 28) {
            uint32_t n = *noutb < 160 ? *noutb : 160;
            memset(outb, 0, n);
            memcpy(outb, s->page + BULK_OFF, n < BULK_SIZE ? n : BULK_SIZE);
            uint64_t v = 0x84;
            if (n >= 144) memcpy(outb + 136, &v, 8);
            if (n >= 156) memcpy(outb + 152, &id, 4);
            *noutb = n;
        }
        pthread_mutex_unlock(&lock);
        *nout = 0;
        if (sel == 27) *noutb = 0;
        return s ? 0 : (int32_t)0xe00002c2;
    }
    case 9: case 11: case 17: case 18: case 22: case 24:
    case 29: case 33: case 46: case 55: case 57: case 5: case 21: case 47: case 45:
        /* réglages acceptés sans effet (valeurs attachées, statistiques, notifications) */
        *noutb = 0;
        *nout = 0;
        return 0;
    case 14: case 15: /* s_inc / s_dec_sfc_use_count_for_category(id, catégorie) */
        *noutb = 0;
        *nout = 0;
        if (nin) usage((uint32_t)in[0], sel == 14 ? 1 : -1, 0x1c);
        return 0;
    case 35: { /* s_create_port_from_surface(id, options) -> port : entrée mémoire nommée d'après le
                * fichier de la surface, que le pont transmet d'un processus à l'autre */
        *noutb = 0;
        if (!nin || *nout < 1) return (int32_t)0xe00002c2;
        pthread_mutex_lock(&lock);
        struct surf *s = find_locked((uint32_t)in[0]);
        uint64_t taille = s ? s->maplen : 0;
        pthread_mutex_unlock(&lock);
        if (!taille) return (int32_t)0xe00002f0;
        char nom[48] = "";
        snprintf(nom, sizeof nom, "openmac.iosurf.%u", (uint32_t)in[0]);
        uint32_t port = ipc_kobject_new(KOBJ_MEMENTRY);
        mig_mem_entry_import(port, nom, taille, 0);
        out[0] = port;
        *nout = 1;
        return 0;
    }
    case 34: { /* s_lookup_surface_from_port(port) -> résultat */
        char nom[48] = "";
        uint64_t t, o;
        uint32_t id = 0;
        if (nin && mig_mem_entry_export((uint32_t)in[0], nom, &t, &o)) sscanf(nom, "openmac.iosurf.%u", &id);
        if (!id) return (int32_t)0xe00002c2;
        return lookup(id, outb, noutb);
    }
    case 40: case 41: /* s_add / s_remove_shared_event_notify_port : accepté ; aucun événement partagé
                        * entre processus n'existe (36 à 39 refusées), donc rien à notifier */
        *noutb = 0;
        *nout = 0;
        return 0;
    case 20: /* s_set_purgeable -> ancien état */
        *noutb = 0;
        if (*nout >= 1) { out[0] = 0; *nout = 1; }
        return 0;
    case 16: case 23: case 25: case 8: /* compteurs / indicateurs : 0 */
        *noutb = 0;
        if (*nout >= 1) { out[0] = 0; *nout = 1; }
        return 0;
    }
    *handled = false;
    return 0;
}

/* Verrou / déverrou rapides : p[0] = identifiant, p[1] = options
 * (kIOSurfaceLockReadOnly = 1), p[2] = adresse de la graine (u32) ou 0.
 * Le déverrou d'un verrou en écriture incrémente la graine (page partagée,
 * +0xc, lue directement par IOSurfaceGetSeed). */
int64_t iosurface_trap(uint32_t index, const uint64_t p[6])
{
    /* 0 / 1 : compteur d'utilisation ; 4 : invalidation ; 5 : libération */
    if (index == 5) return release((uint32_t)p[0]);
    if (index == 4) return 0;
    /* 8 : retrait des valeurs « pont CoreVideo » (p[0] = identifiant, p[1] = u32 en sortie) ;
     * aucune n'est gardée (s_set_value est sans effet) : rien à retirer */
    if (index == 8) { if (p[1] > 0x1000) *(uint32_t *)(uintptr_t)p[1] = 0; return 0; }
    /* 9 : retrait de pièces jointes groupées (p[0] = identifiant, p[1] = masque des champs) ;
     * la correspondance champ / octets n'est connue que pour le masque complet */
    if (index == 9) {
        pthread_mutex_lock(&lock);
        struct surf *s = find_locked((uint32_t)p[0]);
        if (s && (p[1] & 0x3fffff) == 0x3fffff) memset(s->page + BULK_OFF, 0, BULK_SIZE);
        pthread_mutex_unlock(&lock);
        return s ? 0 : 0xe00002c2;
    }
    if (index == 0 || index == 1) { usage((uint32_t)p[0], index == 0 ? 1 : -1, 0x18); return 0; }
    pthread_mutex_lock(&lock);
    struct surf *s = find_locked((uint32_t)p[0]);
    if (!s) {
        pthread_mutex_unlock(&lock);
        LOG(1, "IOSurface : piège %u, surface %#lx inconnue (%#lx, %#lx)\n", index, p[0], p[1], p[2]);
        return 0xe00002c2;
    }
    uint32_t *seed = (uint32_t *)(s->page + 0xc);
    int64_t r = 0;
    if (index == 3 && !(p[1] & 1)) __atomic_add_fetch(seed, 1, __ATOMIC_RELEASE);
    else if (index != 2 && index != 3) r = 0xe00002c7;
    if (!r && p[2] > 0x1000) *(uint32_t *)(uintptr_t)p[2] = __atomic_load_n(seed, __ATOMIC_ACQUIRE);
    pthread_mutex_unlock(&lock);
    LOG(2, "IOSurface : piège %u surface %#lx options %#lx -> graine %u\n", index, p[0], p[1], *seed);
    if (r) { LOG(1, "IOSurface : piège %u non géré (%#lx, %#lx, %#lx)\n", index, p[0], p[1], p[2]); log_apple_backtrace("piège IOSurface"); }
    return r;
}
